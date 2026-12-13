use std::net::SocketAddr;
use std::sync::Arc;
use std::time::Duration;

use reqwest::dns::{Addrs, Name, Resolve, Resolving};
use reqwest::header::LOCATION;

use crate::{
    Error, MAX_PLAYLIST_BYTES, MAX_REDIRECTS, Playlist, Url, is_disallowed_ip, parse_playlist,
    validate_redirect,
};

pub const MAX_SEGMENT_BYTES: usize = 32 * 1024 * 1024;
const MAX_DNS_ADDRESSES: usize = 32;
const MAX_CONCURRENT_FETCHES: usize = 6;
const MAX_MASTER_DEPTH: usize = 8;
const REQUEST_TIMEOUT: Duration = Duration::from_secs(20);
const FETCH_TIMEOUT: Duration = Duration::from_secs(40);

/// Highest-bandwidth variant in `pool`, preferring one with muxed audio.
fn pick_variant<'a>(pool: &[(u64, &'a crate::Variant)]) -> Option<&'a crate::Variant> {
    pool.iter()
        .filter(|(_, variant)| variant.codecs.as_deref().is_some_and(muxed))
        .max_by_key(|(bandwidth, _)| *bandwidth)
        .or_else(|| pool.iter().max_by_key(|(bandwidth, _)| *bandwidth))
        .map(|(_, variant)| *variant)
}

/// Does this CODECS value name both video and audio?
fn muxed(codecs: &str) -> bool {
    let video = ["avc1", "hvc1", "hev1", "vp09", "av01"]
        .iter()
        .any(|codec| codecs.contains(codec));
    let audio = ["mp4a", "ac-3", "ec-3", "opus"]
        .iter()
        .any(|codec| codecs.contains(codec));
    video && audio
}

#[derive(Clone)]
pub struct Fetcher {
    client: reqwest::Client,
    in_flight: Arc<tokio::sync::Semaphore>,
}

impl Fetcher {
    /// Create a client with pinned, non-public DNS results rejected.
    pub fn new() -> Result<Self, Error> {
        let client = reqwest::Client::builder()
            .dns_resolver(Arc::new(PublicResolver))
            .redirect(reqwest::redirect::Policy::none())
            .no_proxy()
            .timeout(REQUEST_TIMEOUT)
            // googlevideo throttles anonymous clients; the iOS media stack
            // identifies itself and sends the YouTube referer.
            .user_agent("AppleCoreMedia/1.0.0.23B85 (iPhone; U; CPU OS 18_1 like Mac OS X; en_us)")
            .default_headers({
                let mut headers = reqwest::header::HeaderMap::new();
                headers.insert(
                    reqwest::header::REFERER,
                    reqwest::header::HeaderValue::from_static("https://www.youtube.com/"),
                );
                headers.insert(
                    reqwest::header::ACCEPT,
                    reqwest::header::HeaderValue::from_static("*/*"),
                );
                headers
            })
            .build()
            .map_err(|_| Error::Fetch)?;
        Ok(Self {
            client,
            in_flight: Arc::new(tokio::sync::Semaphore::new(MAX_CONCURRENT_FETCHES)),
        })
    }

    /// Client for playlists served by this receiver over loopback (FCUP).
    /// The URL is built by us, so the public-DNS guard does not apply; the
    /// client still refuses redirects and uses no proxy.
    pub fn for_local() -> Result<Self, Error> {
        let client = reqwest::Client::builder()
            .redirect(reqwest::redirect::Policy::none())
            .no_proxy()
            .timeout(REQUEST_TIMEOUT)
            .build()
            .map_err(|_| Error::Fetch)?;
        Ok(Self {
            client,
            in_flight: Arc::new(tokio::sync::Semaphore::new(MAX_CONCURRENT_FETCHES)),
        })
    }

    /// Fetch bounded HLS playlist bytes.
    pub async fn fetch_playlist(&self, url: &Url) -> Result<Vec<u8>, Error> {
        self.fetch_limited(url, MAX_PLAYLIST_BYTES)
            .await
            .map(|(_, bytes)| bytes)
    }

    /// Fetch a playlist and resolve each listed URI against its URL.
    pub async fn playlist(&self, url: &Url) -> Result<Playlist, Error> {
        let (final_url, bytes) = self.fetch_limited(url, MAX_PLAYLIST_BYTES).await?;
        parse_playlist(&final_url, &bytes)
    }

    /// Follow bounded master-playlist nesting and choose a stream at or below
    /// `max_bandwidth`, falling back to the lowest advertised variant.
    pub async fn media_playlist(
        &self,
        url: &Url,
        max_bandwidth: u64,
    ) -> Result<(Url, Playlist), Error> {
        let mut current = url.clone();
        let mut rendition = None;
        for _ in 0..MAX_MASTER_DEPTH {
            let (final_url, bytes) = self.fetch_limited(&current, MAX_PLAYLIST_BYTES).await?;
            let mut playlist = parse_playlist(&final_url, &bytes)?;
            if rendition.is_none() {
                rendition = playlist.audio.clone();
            }
            if playlist.variants.is_empty() {
                if playlist.audio.is_none() {
                    playlist.audio = rendition;
                }
                return Ok((final_url, playlist));
            }
            // Prefer a variant that already carries audio: many services
            // list video-only renditions and put sound in EXT-X-MEDIA.
            let candidates: Vec<(u64, &crate::Variant)> = playlist
                .variants
                .iter()
                .filter_map(|variant| variant.bandwidth.map(|bandwidth| (bandwidth, variant)))
                .collect();
            let fits: Vec<(u64, &crate::Variant)> = candidates
                .iter()
                .copied()
                .filter(|(bandwidth, _)| *bandwidth <= max_bandwidth)
                .collect();
            let variant = pick_variant(&fits)
                .or_else(|| pick_variant(&candidates))
                .or_else(|| candidates.first().map(|(_, variant)| *variant))
                .ok_or(Error::NoVariant)?;
            current = variant.uri.clone();
        }
        Err(Error::Limit)
    }

    /// Fetch one bounded media segment.
    pub async fn fetch_segment(&self, url: &Url) -> Result<Vec<u8>, Error> {
        self.fetch_limited(url, MAX_SEGMENT_BYTES)
            .await
            .map(|(_, bytes)| bytes)
    }

    /// Stream one segment as the HTTP body arrives. The demuxer can start on
    /// the first packets instead of waiting for the whole 5-second segment.
    pub async fn segment_stream(
        &self,
        url: &Url,
    ) -> Result<tokio::sync::mpsc::Receiver<Result<Vec<u8>, Error>>, Error> {
        let permit = self
            .in_flight
            .clone()
            .acquire_owned()
            .await
            .map_err(|_| Error::Fetch)?;
        // Open and validate the response before returning: a 404 must fail
        // `open_vod`, not disappear into a background body task.
        let response = self.segment_response(url).await?;
        let (sender, receiver) = tokio::sync::mpsc::channel(4);
        tokio::spawn(async move {
            let _permit = permit;
            if let Err(error) = stream_body(response, &sender).await {
                let _ = sender.send(Err(error)).await;
            }
        });
        Ok(receiver)
    }

    async fn segment_response(&self, url: &Url) -> Result<reqwest::Response, Error> {
        let mut current = url.clone();
        for redirect_count in 0..=MAX_REDIRECTS {
            let response = self
                .client
                .get(current.as_str())
                .send()
                .await
                .map_err(|_| Error::Fetch)?;
            if response.status().is_redirection() {
                if redirect_count == MAX_REDIRECTS {
                    return Err(Error::UnsafeRedirect);
                }
                let location = response
                    .headers()
                    .get(LOCATION)
                    .and_then(|value| value.to_str().ok())
                    .ok_or(Error::UnsafeRedirect)?
                    .to_owned();
                let next = current.join(&location)?;
                validate_redirect(&current, &next)?;
                current = next;
                continue;
            }
            if !response.status().is_success() {
                return Err(Error::HttpStatus(response.status().as_u16()));
            }
            if response
                .content_length()
                .is_some_and(|length| length > MAX_SEGMENT_BYTES as u64)
            {
                return Err(Error::Limit);
            }
            return Ok(response);
        }
        Err(Error::UnsafeRedirect)
    }

    async fn fetch_limited(&self, url: &Url, max_bytes: usize) -> Result<(Url, Vec<u8>), Error> {
        let _permit = self
            .in_flight
            .clone()
            .acquire_owned()
            .await
            .map_err(|_| Error::Fetch)?;
        tokio::time::timeout(FETCH_TIMEOUT, self.fetch_redirects(url, max_bytes))
            .await
            .map_err(|_| Error::Timeout)?
    }

    async fn fetch_redirects(&self, url: &Url, max_bytes: usize) -> Result<(Url, Vec<u8>), Error> {
        let mut current = url.clone();
        for redirect_count in 0..=MAX_REDIRECTS {
            let mut response = self
                .client
                .get(current.as_str())
                .send()
                .await
                .map_err(|_| Error::Fetch)?;
            if response.status().is_redirection() {
                if redirect_count == MAX_REDIRECTS {
                    return Err(Error::UnsafeRedirect);
                }
                let location = response
                    .headers()
                    .get(LOCATION)
                    .and_then(|value| value.to_str().ok())
                    .ok_or(Error::UnsafeRedirect)?
                    .to_owned();
                let next = current.join(&location)?;
                validate_redirect(&current, &next)?;
                current = next;
                continue;
            }
            if !response.status().is_success() {
                return Err(Error::HttpStatus(response.status().as_u16()));
            }
            if response
                .content_length()
                .is_some_and(|length| length > max_bytes as u64)
            {
                return Err(Error::Limit);
            }

            let mut body = Vec::new();
            while let Some(chunk) = response.chunk().await.map_err(|_| Error::Fetch)? {
                if chunk.len() > max_bytes.saturating_sub(body.len()) {
                    return Err(Error::Limit);
                }
                body.extend_from_slice(&chunk);
            }
            return Ok((current, body));
        }
        Err(Error::UnsafeRedirect)
    }
}

async fn stream_body(
    mut response: reqwest::Response,
    sender: &tokio::sync::mpsc::Sender<Result<Vec<u8>, Error>>,
) -> Result<(), Error> {
    let mut total = 0usize;
    while let Some(chunk) = response.chunk().await.map_err(|_| Error::Fetch)? {
        total = total.saturating_add(chunk.len());
        if total > MAX_SEGMENT_BYTES {
            return Err(Error::Limit);
        }
        sender
            .send(Ok(chunk.to_vec()))
            .await
            .map_err(|_| Error::Fetch)?;
    }
    Ok(())
}
struct PublicResolver;

impl Resolve for PublicResolver {
    fn resolve(&self, name: Name) -> Resolving {
        let host = name.as_str().to_owned();
        Box::pin(async move {
            let addresses: Vec<SocketAddr> = tokio::net::lookup_host((host.as_str(), 0))
                .await
                .map_err(|error| Box::new(error) as Box<dyn std::error::Error + Send + Sync>)?
                .collect();
            if addresses.is_empty()
                || addresses.len() > MAX_DNS_ADDRESSES
                || addresses
                    .iter()
                    .any(|address| is_disallowed_ip(address.ip()))
            {
                return Err(Box::new(std::io::Error::other("non-public DNS result"))
                    as Box<dyn std::error::Error + Send + Sync>);
            }
            Ok(Box::new(addresses.into_iter()) as Addrs)
        })
    }
}

#[cfg(test)]
impl Fetcher {
    /// Client without the non-public DNS resolver, for loopback tests.
    /// Test builds only: the production constructor rejects private addresses.
    pub(crate) fn for_tests() -> Self {
        let client = reqwest::Client::builder()
            .redirect(reqwest::redirect::Policy::none())
            .no_proxy()
            .timeout(Duration::from_secs(10))
            .build()
            .expect("test HTTP client");
        Self {
            client,
            in_flight: Arc::new(tokio::sync::Semaphore::new(4)),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    /// Циклический master playlist ограничен глубиной, а не бесконечной загрузкой.
    #[tokio::test]
    async fn a_cyclic_master_playlist_is_bounded() {
        let master = "#EXTM3U
#EXT-X-STREAM-INF:BANDWIDTH=1000
self.m3u8
";
        let responses = (0..MAX_MASTER_DEPTH)
            .map(|_| {
                format!(
                    "HTTP/1.1 200 OK
Content-Length: {}
Connection: close

{}",
                    master.len(),
                    master
                )
            })
            .collect();
        let (port, server) = serve(responses).await;
        let url = Url::parse(&format!("http://localhost:{port}/self.m3u8")).unwrap();
        let result = tokio::time::timeout(
            std::time::Duration::from_secs(5),
            Fetcher::for_tests().media_playlist(&url, u64::MAX),
        )
        .await
        .expect("глубина должна ограничить цикл");
        assert_eq!(result.unwrap_err(), Error::Limit);
        assert_eq!(
            tokio::time::timeout(std::time::Duration::from_secs(2), server)
                .await
                .unwrap()
                .unwrap(),
            MAX_MASTER_DEPTH,
            "ни одного лишнего запроса"
        );
    }

    /// Сервер медленно отдаёт тело без Content-Length, пока клиент не откажется.
    async fn serve_slow(
        chunks: usize,
        delay: std::time::Duration,
    ) -> (u16, tokio::task::JoinHandle<()>) {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let handle = tokio::spawn(async move {
            let (mut stream, _) = listener.accept().await.unwrap();
            let mut request = [0; 4096];
            let _ = stream.read(&mut request).await;
            let _ = stream
                .write_all(
                    b"HTTP/1.1 200 OK
Connection: close

",
                )
                .await;
            for _ in 0..chunks {
                if stream.write_all(b"#EXTM3U more and more").await.is_err() {
                    break;
                }
                tokio::time::sleep(delay).await;
            }
        });
        (port, handle)
    }

    /// Медленное тело без длины ограничено по памяти, а не ожиданием таймаута.
    #[tokio::test]
    async fn a_slow_body_without_length_is_cut_by_the_byte_limit() {
        let (port, server) = serve_slow(64, std::time::Duration::from_millis(20)).await;
        let url = Url::parse(&format!("http://localhost:{port}/slow.m3u8")).unwrap();
        let started = std::time::Instant::now();
        let result = tokio::time::timeout(
            std::time::Duration::from_secs(5),
            Fetcher::for_tests().fetch_limited(&url, 32),
        )
        .await
        .expect("предел должен сработать раньше таймаута");
        assert_eq!(result.unwrap_err(), Error::Limit);
        assert!(started.elapsed() < std::time::Duration::from_secs(3));
        server.abort();
    }

    /// Обрыв посреди тела — ошибка, а не «пустой плейлист».
    #[tokio::test]
    async fn a_connection_closed_mid_body_is_an_error() {
        let (port, server) = serve(vec![
            "HTTP/1.1 200 OK
Content-Length: 100
Connection: close

#EXTM3U"
                .to_owned(),
        ])
        .await;
        let url = Url::parse(&format!("http://localhost:{port}/cut.m3u8")).unwrap();
        let result = Fetcher::for_tests().fetch_playlist(&url).await;
        assert!(matches!(result, Err(Error::Fetch)), "{result:?}");
        tokio::time::timeout(std::time::Duration::from_secs(2), server)
            .await
            .unwrap()
            .unwrap();
    }

    /// Пустое тело без длины не становится валидным плейлистом.
    #[tokio::test]
    async fn an_empty_body_is_not_a_playlist() {
        let (port, server) = serve(vec![
            "HTTP/1.1 200 OK
Connection: close

"
            .to_owned(),
        ])
        .await;
        let url = Url::parse(&format!("http://localhost:{port}/empty.m3u8")).unwrap();
        let result = Fetcher::for_tests().playlist(&url).await;
        assert!(result.is_err(), "{result:?}");
        tokio::time::timeout(std::time::Duration::from_secs(2), server)
            .await
            .unwrap()
            .unwrap();
    }

    /// Отмена запроса освобождает слот параллельных загрузок. Поведение
    /// сервера после закрытия соединения этот тест отдельно не проверяет.
    #[tokio::test]
    async fn a_cancelled_fetch_releases_its_permit() {
        let (port, server) = serve_slow(200, std::time::Duration::from_millis(10)).await;
        let slots = Arc::new(tokio::sync::Semaphore::new(4));
        let fetcher = Fetcher {
            client: reqwest::Client::builder()
                .redirect(reqwest::redirect::Policy::none())
                .no_proxy()
                .build()
                .unwrap(),
            in_flight: slots.clone(),
        };
        assert_eq!(slots.available_permits(), 4);
        let url = Url::parse(&format!("http://localhost:{port}/cancel.m3u8")).unwrap();
        let task = tokio::spawn(async move { fetcher.fetch_playlist(&url).await });
        tokio::time::sleep(std::time::Duration::from_millis(200)).await;
        assert_eq!(slots.available_permits(), 3, "загрузка занимает слот");
        task.abort();
        assert!(task.await.unwrap_err().is_cancelled());
        assert_eq!(
            slots.available_permits(),
            4,
            "отмена возвращает слот, фоновой задачи не осталось"
        );
        // Серверная задача не является предметом этой проверки.
        server.abort();
    }

    #[tokio::test]
    async fn redirected_playlist_resolves_segments_against_final_url() {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let server = tokio::spawn(async move {
            let body = "#EXTM3U\n#EXTINF:1,\nseg.ts\n#EXT-X-ENDLIST\n";
            for response in [
                "HTTP/1.1 302 Found\r\nLocation: /video/list.m3u8\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".to_owned(),
                format!("HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}", body.len()),
            ] {
                let (mut stream, _) = listener.accept().await.unwrap();
                let mut request = [0; 4096];
                assert!(stream.read(&mut request).await.unwrap() > 0);
                stream.write_all(response.as_bytes()).await.unwrap();
            }
        });
        let fetcher = Fetcher {
            client: reqwest::Client::builder()
                .redirect(reqwest::redirect::Policy::none())
                .no_proxy()
                .build()
                .unwrap(),
            in_flight: Arc::new(tokio::sync::Semaphore::new(1)),
        };
        let url = Url::parse(&format!("http://localhost:{port}/start.m3u8")).unwrap();
        let (final_url, playlist) = fetcher.media_playlist(&url, u64::MAX).await.unwrap();
        assert_eq!(
            final_url.as_str(),
            format!("http://localhost:{port}/video/list.m3u8")
        );
        assert_eq!(
            playlist.segments[0].uri.as_str(),
            format!("http://localhost:{port}/video/seg.ts")
        );
        server.await.unwrap();
    }

    #[cfg(feature = "ffmpeg")]
    #[tokio::test(flavor = "multi_thread")]
    async fn plays_vod_segment_through_ffmpeg() {
        use std::sync::atomic::{AtomicUsize, Ordering};

        struct CountingSink(Arc<AtomicUsize>);
        impl video::FrameSink for CountingSink {
            fn show(&mut self, _: video::Picture) {
                self.0.fetch_add(1, Ordering::Relaxed);
            }
        }

        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let server = tokio::spawn(async move {
            let playlist = b"#EXTM3U\n#EXTINF:0.4,\nsegment.ts\n#EXT-X-ENDLIST\n";
            let segment = include_bytes!("../tests/fixtures/tiny.ts");
            for body in [&playlist[..], &segment[..]] {
                let (mut stream, _) = listener.accept().await.unwrap();
                let mut request = [0; 4096];
                assert!(stream.read(&mut request).await.unwrap() > 0);
                let header = format!(
                    "HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
                    body.len()
                );
                stream.write_all(header.as_bytes()).await.unwrap();
                stream.write_all(body).await.unwrap();
            }
        });
        let fetcher = Fetcher {
            client: reqwest::Client::builder()
                .redirect(reqwest::redirect::Policy::none())
                .no_proxy()
                .build()
                .unwrap(),
            in_flight: Arc::new(tokio::sync::Semaphore::new(1)),
        };
        let url = Url::parse(&format!("http://localhost:{port}/playlist.m3u8")).unwrap();
        let frames = Arc::new(AtomicUsize::new(0));
        fetcher
            .play_vod(
                &url,
                u64::MAX,
                video::VideoOptions::default(),
                Box::new(CountingSink(frames.clone())),
            )
            .await
            .unwrap();
        assert_eq!(frames.load(Ordering::Relaxed), 2);
        server.await.unwrap();
    }

    /// Сервер отвечает заранее заданными HTTP-ответами на последовательные
    /// подключения; последний ответ закрывает соединение.
    async fn serve(responses: Vec<String>) -> (u16, tokio::task::JoinHandle<usize>) {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = listener.local_addr().unwrap().port();
        let handle = tokio::spawn(async move {
            let mut served = 0;
            for response in responses {
                let (mut stream, _) = listener.accept().await.unwrap();
                let mut request = [0; 4096];
                let _ = stream.read(&mut request).await;
                let _ = stream.write_all(response.as_bytes()).await;
                served += 1;
            }
            served
        });
        (port, handle)
    }

    /// Content-Length сверх предела отклоняется по заголовку, без чтения тела.
    #[tokio::test]
    async fn declared_length_above_limit_is_rejected() {
        let (port, server) = serve(vec![
            "HTTP/1.1 200 OK\r\nContent-Length: 17\r\nConnection: close\r\n\r\n".to_owned(),
        ])
        .await;
        let url = Url::parse(&format!("http://localhost:{port}/a.m3u8")).unwrap();
        let result = Fetcher::for_tests().fetch_limited(&url, 16).await;
        assert_eq!(result.unwrap_err(), Error::Limit);
        assert_eq!(
            tokio::time::timeout(std::time::Duration::from_secs(2), server)
                .await
                .unwrap()
                .unwrap(),
            1
        );
    }

    /// Тело без Content-Length тоже ограничено: лишний байт в потоке — отказ.
    #[tokio::test]
    async fn streamed_body_above_limit_is_rejected() {
        let (port, server) = serve(vec![format!(
            "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n{}",
            "x".repeat(17)
        )])
        .await;
        let url = Url::parse(&format!("http://localhost:{port}/a.m3u8")).unwrap();
        let result = Fetcher::for_tests().fetch_limited(&url, 16).await;
        assert_eq!(result.unwrap_err(), Error::Limit);
        tokio::time::timeout(std::time::Duration::from_secs(2), server)
            .await
            .unwrap()
            .unwrap();
    }

    /// Не-2xx не превращается в пустой плейлист.
    #[tokio::test]
    async fn http_error_status_is_reported() {
        let (port, server) = serve(vec![
            "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".to_owned(),
        ])
        .await;
        let url = Url::parse(&format!("http://localhost:{port}/missing.m3u8")).unwrap();
        let result = Fetcher::for_tests().fetch_playlist(&url).await;
        assert_eq!(result.unwrap_err(), Error::HttpStatus(404));
        tokio::time::timeout(std::time::Duration::from_secs(2), server)
            .await
            .unwrap()
            .unwrap();
    }

    /// Цепочка редиректов ограничена MAX_REDIRECTS запросами, а не циклом.
    #[tokio::test]
    async fn redirect_chain_is_bounded() {
        let redirect = "HTTP/1.1 302 Found\r\nLocation: /again.m3u8\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        let responses = (0..=MAX_REDIRECTS).map(|_| redirect.to_owned()).collect();
        let (port, server) = serve(responses).await;
        let url = Url::parse(&format!("http://localhost:{port}/loop.m3u8")).unwrap();
        let result = Fetcher::for_tests().fetch_playlist(&url).await;
        assert_eq!(result.unwrap_err(), Error::UnsafeRedirect);
        assert_eq!(
            tokio::time::timeout(std::time::Duration::from_secs(2), server)
                .await
                .unwrap()
                .unwrap(),
            MAX_REDIRECTS + 1
        );
    }
}
