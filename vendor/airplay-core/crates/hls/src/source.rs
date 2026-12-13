use std::io::{self, Read};
use std::time::Duration;

use tokio::sync::mpsc;
use tokio::task::JoinHandle;

use crate::{Error, Fetcher, Playlist, Url};

const SEGMENT_QUEUE: usize = 2;

pub struct VodSource {
    media_url: Url,
    playlist: Playlist,
    duration: Duration,
    start: Duration,
    reader: Option<SegmentReader>,
    producer: Option<JoinHandle<Result<(), Error>>>,
}

impl VodSource {
    pub fn media_url(&self) -> &Url {
        &self.media_url
    }

    pub fn playlist(&self) -> &Playlist {
        &self.playlist
    }

    /// Separate audio rendition named by the master playlist, if any.
    pub fn audio(&self) -> Option<&Url> {
        self.playlist.audio.as_ref()
    }

    /// Full length of the finite playlist: the sum of its `EXTINF` durations.
    /// This is the only duration the receiver can confirm before playback.
    pub fn duration(&self) -> Duration {
        self.duration
    }

    /// Offset of the first delivered segment in the playlist timeline. It is a
    /// segment boundary, never an arbitrary position.
    pub fn start(&self) -> Duration {
        self.start
    }

    /// Take the blocking reader to pass to a demuxer running off the async
    /// runtime. Call `finish` after the reader reaches EOF or is dropped.
    pub fn take_reader(&mut self) -> Option<SegmentReader> {
        self.reader.take()
    }

    /// Wait for all requested segments and surface any download failure.
    pub async fn finish(mut self) -> Result<(), Error> {
        self.reader.take();
        let producer = self.producer.take().ok_or(Error::Fetch)?;
        producer.await.map_err(|_| Error::Fetch)?
    }
}

impl Drop for VodSource {
    fn drop(&mut self) {
        if let Some(producer) = self.producer.take() {
            producer.abort();
        }
    }
}

/// Blocking reader over a bounded queue of asynchronously fetched segments.
/// Read it only from a blocking thread.
pub enum SegmentPart {
    Data(Vec<u8>),
    /// A segment body that is still downloading.
    Stream(mpsc::Receiver<Result<Vec<u8>, Error>>),
}

pub struct SegmentReader {
    receiver: mpsc::Receiver<Result<SegmentPart, Error>>,
    streams: std::collections::VecDeque<mpsc::Receiver<Result<Vec<u8>, Error>>>,
    current: Vec<u8>,
    offset: usize,
    failed: bool,
}

impl SegmentReader {
    fn new(receiver: mpsc::Receiver<Result<SegmentPart, Error>>) -> Self {
        Self {
            receiver,
            streams: std::collections::VecDeque::new(),
            current: Vec::new(),
            offset: 0,
            failed: false,
        }
    }

    fn next_part(&mut self) -> io::Result<bool> {
        loop {
            while let Some(stream) = self.streams.front_mut() {
                match stream.try_recv() {
                    Ok(Ok(bytes)) => {
                        self.current = bytes;
                        self.offset = 0;
                        return Ok(true);
                    }
                    Ok(Err(error)) => {
                        self.failed = true;
                        return Err(io::Error::other(error));
                    }
                    Err(mpsc::error::TryRecvError::Disconnected) => {
                        self.streams.pop_front();
                    }
                    Err(mpsc::error::TryRecvError::Empty) => break,
                }
            }
            if let Some(stream) = self.streams.front_mut() {
                match stream.blocking_recv() {
                    Some(Ok(bytes)) => {
                        self.current = bytes;
                        self.offset = 0;
                        return Ok(true);
                    }
                    Some(Err(error)) => {
                        self.failed = true;
                        return Err(io::Error::other(error));
                    }
                    None => {
                        self.streams.pop_front();
                        continue;
                    }
                }
            }
            match self.receiver.blocking_recv() {
                Some(Ok(SegmentPart::Data(bytes))) => {
                    self.current = bytes;
                    self.offset = 0;
                    return Ok(true);
                }
                Some(Ok(SegmentPart::Stream(stream))) => self.streams.push_back(stream),
                Some(Err(error)) => {
                    self.failed = true;
                    return Err(io::Error::other(error));
                }
                None => return Ok(false),
            }
        }
    }
}

impl Read for SegmentReader {
    fn read(&mut self, output: &mut [u8]) -> io::Result<usize> {
        if output.is_empty() {
            return Ok(0);
        }
        if self.failed {
            return Err(io::Error::other("HLS segment source failed"));
        }
        loop {
            if self.offset < self.current.len() {
                let count = output.len().min(self.current.len() - self.offset);
                output[..count].copy_from_slice(&self.current[self.offset..self.offset + count]);
                self.offset += count;
                return Ok(count);
            }
            if !self.next_part()? {
                return Ok(0);
            }
        }
    }
}

impl Fetcher {
    /// Fetch a finite media playlist into a bounded blocking byte stream.
    pub async fn open_vod(&self, url: &Url, max_bandwidth: u64) -> Result<VodSource, Error> {
        self.open_vod_at(url, max_bandwidth, Duration::ZERO).await
    }

    /// Open a finite playlist at the segment that contains `position`.
    ///
    /// The playlist's `EXTINF` values are confirmed data, so a start or seek is
    /// mapped to the beginning of the containing segment: the first media byte
    /// served is a segment boundary, not the requested timestamp.
    pub async fn open_vod_at(
        &self,
        url: &Url,
        max_bandwidth: u64,
        position: Duration,
    ) -> Result<VodSource, Error> {
        let (media_url, playlist) = self.media_playlist(url, max_bandwidth).await?;
        if playlist.live {
            return Err(Error::UnsupportedFeature("live playlist refresh"));
        }
        // A discontinuity starts a new timeline; each segment is fed to
        // FFmpeg separately, so VOD with ad joins still plays instead of
        // being refused as a whole.

        let total_ms: u64 = playlist.segments.iter().map(|s| s.duration_ms).sum();
        let (first, start) = segment_at(&playlist, position)?;
        let duration = Duration::from_millis(total_ms);

        tracing::info!(
            start_ms = start.as_millis(),
            total_ms,
            segments = playlist.segments.len() - first,
            "HLS source opened"
        );
        let (sender, receiver) = mpsc::channel::<Result<SegmentPart, Error>>(SEGMENT_QUEUE);
        let fetcher = self.clone();
        let segments = playlist.segments[first..].to_vec();
        let producer = tokio::spawn(async move {
            // One HTTP connection to a googlevideo edge often carries only
            // ~1.5 Mbit/s, while the link itself is much faster. Fetch a few
            // segments at once and release them in playlist order: playback
            // starts on the first segment and the buffer no longer starves.
            const PREFETCH: usize = 4;
            let mut tasks = tokio::task::JoinSet::new();
            let mut ready: std::collections::HashMap<usize, Vec<u8>> =
                std::collections::HashMap::new();
            let mut spawned = 0usize;
            let mut emitted = 0usize;
            if let Some(first) = segments.first() {
                if let Some(init_url) = first.initialization_segment.as_ref() {
                    let init = fetcher.fetch_segment(init_url).await?;
                    if sender.send(Ok(SegmentPart::Data(init))).await.is_err() {
                        return Ok(());
                    }
                }
                // Start the demuxer on the first bytes of the first segment.
                let stream = fetcher.segment_stream(&first.uri).await?;
                let _ = sender.send(Ok(SegmentPart::Stream(stream))).await;
                emitted = 1;
                spawned = 1;
            }
            while emitted < segments.len() {
                while tasks.len() < PREFETCH && spawned < segments.len() {
                    let index = spawned;
                    let segment = segments[index].clone();
                    let fetcher = fetcher.clone();
                    tasks.spawn(async move {
                        let started = std::time::Instant::now();
                        let bytes = fetcher.fetch_segment(&segment.uri).await?;
                        tracing::debug!(
                            bytes = bytes.len(),
                            ms = started.elapsed().as_millis(),
                            "HLS segment"
                        );
                        Ok::<_, Error>((index, bytes))
                    });
                    spawned += 1;
                }
                let Some(joined) = tasks.join_next().await else {
                    break;
                };
                let (index, bytes) = match joined {
                    Ok(Ok(pair)) => pair,
                    Ok(Err(error)) => return Err(error),
                    Err(error) => return Err(Error::Worker(error.to_string())),
                };
                ready.insert(index, bytes);
                while let Some(bytes) = ready.remove(&emitted) {
                    let _ = sender.send(Ok(SegmentPart::Data(bytes))).await;
                    emitted += 1;
                }
            }
            Ok(())
        });

        Ok(VodSource {
            media_url,
            playlist,
            duration,
            start,
            reader: Some(SegmentReader::new(receiver)),
            producer: Some(producer),
        })
    }
}

/// The segment that contains `position` and that segment's start offset.
fn segment_at(playlist: &Playlist, position: Duration) -> Result<(usize, Duration), Error> {
    if playlist.segments.is_empty() {
        return Err(Error::Playlist("media playlist has no segments".into()));
    }
    let mut start_ms = 0u64;
    for (index, segment) in playlist.segments.iter().enumerate() {
        let end_ms = start_ms.saturating_add(segment.duration_ms);
        if position.as_millis() < u128::from(end_ms) {
            return Ok((index, Duration::from_millis(start_ms)));
        }
        start_ms = end_ms;
    }
    // Past the end: clamp to the last segment rather than reading past it.
    let index = playlist.segments.len() - 1;
    let start_ms: u64 = playlist.segments[..index]
        .iter()
        .map(|s| s.duration_ms)
        .sum();
    Ok((index, Duration::from_millis(start_ms)))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{Segment, Variant};

    fn playlist(durations: &[u64]) -> Playlist {
        Playlist {
            variants: Vec::<Variant>::new(),
            audio: None,
            media_sequence: 0,
            discontinuity_sequence: 0,
            segments: durations
                .iter()
                .enumerate()
                .map(|(i, ms)| Segment {
                    uri: Url::parse(&format!("https://example.com/{i}.ts")).unwrap(),
                    duration_ms: *ms,
                    initialization_segment: None,
                    discontinuity: false,
                })
                .collect(),
            live: false,
        }
    }

    #[test]
    fn position_maps_to_containing_segment() {
        let p = playlist(&[1000, 1000, 1000]);
        assert_eq!(segment_at(&p, Duration::ZERO).unwrap().0, 0);
        assert_eq!(segment_at(&p, Duration::from_millis(999)).unwrap().0, 0);
        assert_eq!(
            segment_at(&p, Duration::from_millis(1000)).unwrap(),
            (1, Duration::from_millis(1000))
        );
        assert_eq!(
            segment_at(&p, Duration::from_millis(2100)).unwrap(),
            (2, Duration::from_millis(2000))
        );
        assert_eq!(
            segment_at(&p, Duration::from_secs(30)).unwrap(),
            (2, Duration::from_millis(2000))
        );
    }

    #[test]
    fn empty_playlist_is_rejected() {
        assert!(matches!(
            segment_at(&playlist(&[]), Duration::ZERO),
            Err(Error::Playlist(_))
        ));
    }

    // Ниже — загрузка через собственный loopback-сервер; сеть не используется.
    use crate::Fetcher;
    use crate::testserver::Server;
    use std::io::Read;
    use std::time::Duration;

    fn url(server: &Server, path: &str) -> Url {
        Url::parse(&server.url(path)).expect("test URL")
    }

    fn fixture(name: &str) -> Vec<u8> {
        std::fs::read(
            std::path::PathBuf::from(env!("CARGO_MANIFEST_DIR"))
                .join("tests")
                .join("fixtures")
                .join("av")
                .join(name),
        )
        .expect("fixture")
    }

    fn read_all(reader: SegmentReader) -> Vec<u8> {
        let mut reader = reader;
        let mut out = Vec::new();
        reader.read_to_end(&mut out).expect("segment stream");
        out
    }

    /// Плейлист без `ENDLIST` не является завершённым VOD и отвергается.
    #[tokio::test(flavor = "multi_thread")]
    async fn live_playlist_is_refused() {
        let server = Server::start();
        let error = Fetcher::for_tests()
            .open_vod_at(&url(&server, "/av/live.m3u8"), u64::MAX, Duration::ZERO)
            .await
            .err()
            .expect("a live playlist must be refused");
        assert!(matches!(error, Error::UnsupportedFeature(_)), "{error}");
    }

    /// Обрезанный ответ на плейлист — ошибка загрузки, а не пустой список.
    #[tokio::test(flavor = "multi_thread")]
    async fn truncated_playlist_is_a_fetch_error() {
        let server = Server::start();
        server.fail_next("/av/playlist.m3u8");
        let error = Fetcher::for_tests()
            .open_vod(&url(&server, "/av/playlist.m3u8"), u64::MAX)
            .await
            .err()
            .expect("a truncated playlist must fail");
        assert!(matches!(error, Error::Fetch), "{error}");
    }

    /// 404 на сегменте доходит до вызывающего как ошибка загрузки, а не конец.
    #[tokio::test(flavor = "multi_thread")]
    async fn missing_segment_surfaces_the_fetch_error() {
        let server = Server::start();
        let source = Fetcher::for_tests()
            .open_vod(&url(&server, "/av/broken.m3u8"), u64::MAX)
            .await
            .expect("playlist opens");
        assert!(source.finish().await.is_err(), "missing.ts must fail");
        assert_eq!(server.requests("/av/missing.ts"), 1);
    }

    /// Переходы между сегментами: байты идут в порядке плейлиста и без швов.
    #[tokio::test(flavor = "multi_thread")]
    async fn reader_yields_segments_in_playlist_order() {
        let server = Server::start();
        let mut source = Fetcher::for_tests()
            .open_vod(&url(&server, "/av/playlist.m3u8"), u64::MAX)
            .await
            .expect("playlist opens");
        assert_eq!(source.duration(), Duration::from_secs(3));
        let reader = source.take_reader().expect("reader");
        let bytes = tokio::task::spawn_blocking(move || read_all(reader))
            .await
            .expect("reader task");
        source.finish().await.expect("all segments arrive");
        let expected: Vec<u8> = ["seg0.ts", "seg1.ts", "seg2.ts"]
            .iter()
            .flat_map(|name| fixture(name))
            .collect();
        assert_eq!(bytes, expected);
    }

    /// Разрыв таймлайна не мешает отдать все сегменты по порядку.
    #[tokio::test(flavor = "multi_thread")]
    async fn discontinuity_playlist_reads_every_segment() {
        let server = Server::start();
        let mut source = Fetcher::for_tests()
            .open_vod(&url(&server, "/av/discontinuity.m3u8"), u64::MAX)
            .await
            .expect("discontinuity playlist opens");
        let reader = source.take_reader().expect("reader");
        let bytes = tokio::task::spawn_blocking(move || read_all(reader))
            .await
            .expect("reader task");
        source.finish().await.expect("all segments arrive");
        let expected: Vec<u8> = ["seg0.ts", "seg1.ts", "seg2.ts"]
            .iter()
            .flat_map(|name| fixture(name))
            .collect();
        assert_eq!(bytes, expected);
    }

    /// Отмена во время медленной загрузки освобождает производителя: новый
    /// запуск не ждёт зависший сегмент.
    #[tokio::test(flavor = "multi_thread")]
    async fn dropping_a_source_abandons_a_stalled_download() {
        let server = Server::start();
        server.stall_next("/av/seg1.ts", Duration::from_millis(1500));
        let mut source = Fetcher::for_tests()
            .open_vod(&url(&server, "/av/playlist.m3u8"), u64::MAX)
            .await
            .expect("playlist opens");
        let reader = source.take_reader().expect("reader");
        // Дождаться, пока запрос зависшего сегмента действительно стартует:
        // иначе медленным окажется уже следующий запуск.
        let deadline = tokio::time::Instant::now() + Duration::from_secs(5);
        while server.requests("/av/seg1.ts") == 0 {
            assert!(
                tokio::time::Instant::now() < deadline,
                "stalled segment was never requested"
            );
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
        drop(reader);
        drop(source);

        let mut fresh = Fetcher::for_tests()
            .open_vod(&url(&server, "/av/playlist.m3u8"), u64::MAX)
            .await
            .expect("fresh playlist opens");
        let reader = fresh.take_reader().expect("fresh reader");
        let bytes = tokio::time::timeout(
            Duration::from_secs(5),
            tokio::task::spawn_blocking(move || read_all(reader)),
        )
        .await
        .expect("a stalled download was not abandoned")
        .expect("reader task");
        fresh.finish().await.expect("fresh playback completes");
        assert_eq!(
            bytes.len(),
            fixture("seg0.ts").len() + fixture("seg1.ts").len() + fixture("seg2.ts").len()
        );
    }
}
