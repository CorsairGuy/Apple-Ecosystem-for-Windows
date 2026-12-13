use crate::{Error, Fetcher, SegmentReader, Url};

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub enum ContainerHint {
    #[default]
    Auto,
    MpegTs,
    FragmentedMp4,
}

/// Open the fetched byte stream as a demuxer. Run this from a blocking thread:
/// FFmpeg reads synchronously while the async fetcher supplies segments.
pub fn open_demux(
    reader: SegmentReader,
    hint: ContainerHint,
) -> Result<ffmpeg_next::format::context::Input, Error> {
    ffmpeg_next::init().map_err(|_| Error::Demux)?;
    let io = ffmpeg_next::format::context::stream_io::StreamIo::from_read(reader)
        .map_err(|_| Error::Demux)?;
    let filename = match hint {
        ContainerHint::Auto => None,
        ContainerHint::MpegTs => Some("hls.ts"),
        ContainerHint::FragmentedMp4 => Some("hls.mp4"),
    };
    let mut options = ffmpeg_next::Dictionary::new();
    // FFmpeg otherwise probes up to 5 MB / 5 s before it reports streams.
    // A live AirPlay handoff wants the first frame, not a full analysis.
    options.set("probesize", "64000");
    options.set("analyzeduration", "100000");
    tracing::info!(?hint, "HLS demux opening");
    let input = ffmpeg_next::format::input_from_stream(io, filename, Some(options))
        .map_err(|_| Error::Demux)?;
    tracing::info!("HLS demux opened");
    Ok(input)
}

impl Fetcher {
    /// Fetch, demux, decode, and present a finite HLS VOD stream on a blocking
    /// worker. The caller retains the AirPlay playback lifecycle and controls.
    ///
    /// This is the video-only path kept for callers that have no audio output.
    /// [`Fetcher::playback`] adds audio, pause, seek and an explicit stop.
    pub async fn play_vod(
        &self,
        url: &Url,
        max_bandwidth: u64,
        options: video::VideoOptions,
        sink: Box<dyn video::FrameSink>,
    ) -> Result<(), Error> {
        let mut source = self.open_vod(url, max_bandwidth).await?;
        let reader = source.take_reader().ok_or(Error::Fetch)?;
        let worker = tokio::task::spawn_blocking(move || {
            let input = open_demux(reader, ContainerHint::Auto)?;
            video::decode_input(input, &options, sink)
                .map_err(|error| Error::Decode(error.to_string()))
        });
        match worker.await {
            // The blocking decoder owns the reader, so a panic or abort ends the
            // segment producer through the closed channel.
            Err(error) => Err(Error::Worker(error.to_string())),
            Ok(Ok(())) => source.finish().await,
            // Report the download failure when there was one; otherwise the
            // decoding error is what stopped playback. The reader is already
            // gone, so `finish` returns without waiting for more segments.
            Ok(Err(playback)) => match source.finish().await {
                Err(fetch) => Err(fetch),
                Ok(()) => Err(playback),
            },
        }
    }
}
