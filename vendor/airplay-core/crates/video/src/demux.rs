use std::thread;
use std::time::{Duration, Instant};

use codec::video::VideoDecoder;
use ffmpeg_next::{Rational, format::context::Input, media::Type};

use crate::{FrameSink, Pacer, VideoOptions};

const MAX_AHEAD_FRAMES: usize = 60;

/// Demuxes and decodes the video stream from an already-open FFmpeg input.
/// Run this on a blocking thread; frames are presented against the stream PTS.
pub fn decode_input(
    input: Input,
    options: &VideoOptions,
    mut sink: Box<dyn FrameSink>,
) -> Result<(), codec::Error> {
    let result = decode_frames(input, options, sink.as_mut());
    sink.end();
    result
}

fn decode_frames(
    mut input: Input,
    options: &VideoOptions,
    sink: &mut dyn FrameSink,
) -> Result<(), codec::Error> {
    let stream = input
        .streams()
        .best(Type::Video)
        .ok_or_else(|| codec::Error::Init("HLS содержит поток без видео".into()))?;
    let stream_index = stream.index();
    let time_base = stream.time_base();
    let rate = stream.avg_frame_rate();
    if rate.numerator() > 0 && rate.denominator() > 0 {
        sink.rate(rate.numerator() as u32, rate.denominator() as u32);
        tracing::info!(
            fps = format!("{}/{}", rate.numerator(), rate.denominator()),
            "HLS video rate"
        );
    }
    let parameters = stream.parameters();
    let mut decoder = VideoDecoder::from_parameters(parameters, options)?;
    let mut pacer = Pacer::new(true);
    let mut first_pts = None;
    let mut start_ns = None;
    let mut shown = 0u64;
    let mut decode_time = Duration::ZERO;
    let mut report_at = Instant::now();

    for (stream, packet) in input.packets() {
        if stream.index() != stream_index {
            continue;
        }
        let Some(data) = packet.data() else {
            continue;
        };
        let pts = to_nanoseconds(packet.pts(), time_base);
        let dts = to_nanoseconds(packet.dts(), time_base);
        let mut frames = Vec::new();
        let decode_started = Instant::now();
        decoder.decode_timed(pts, dts, data, &mut |picture| frames.push(picture))?;
        decode_time += decode_started.elapsed();
        for picture in frames {
            let pts = picture.pts();
            let origin = *first_pts.get_or_insert(pts);
            let start = *start_ns.get_or_insert_with(|| clock::now_ns() as i64);
            let due = start.saturating_add(pts.saturating_sub(origin).max(0));
            pacer.push(due, picture);
            while pacer.len() >= MAX_AHEAD_FRAMES {
                let _ = wait_and_present(&mut pacer, sink);
            }
        }
        shown += present_due(&mut pacer, sink);
        if report_at.elapsed() >= Duration::from_secs(5) {
            let secs = report_at.elapsed().as_secs_f64().max(1e-3);
            tracing::info!(
                fps = format!("{:.1}", shown as f64 / secs),
                decode_ms = format!("{:.1}", decode_time.as_secs_f64() * 1000.0 / shown.max(1) as f64),
                "HLS video"
            );
            shown = 0;
            decode_time = Duration::ZERO;
            report_at = Instant::now();
        }
    }

    let mut frames = Vec::new();
    decoder.flush(&mut |picture| frames.push(picture));
    for picture in frames {
        let pts = picture.pts();
        let origin = *first_pts.get_or_insert(pts);
        let start = *start_ns.get_or_insert_with(|| clock::now_ns() as i64);
        let due = start.saturating_add(pts.saturating_sub(origin).max(0));
        pacer.push(due, picture);
    }
    drain(&mut pacer, sink);
    Ok(())
}

fn to_nanoseconds(timestamp: Option<i64>, time_base: Rational) -> Option<i64> {
    let timestamp = timestamp?;
    let numerator = i128::from(time_base.numerator());
    let denominator = i128::from(time_base.denominator());
    if denominator <= 0 {
        return None;
    }
    i64::try_from(i128::from(timestamp) * numerator * 1_000_000_000 / denominator).ok()
}

fn present_due(pacer: &mut Pacer<crate::Picture>, sink: &mut dyn FrameSink) -> u64 {
    let mut shown = 0;
    while let Some(picture) = pacer.pop_due(clock::now_ns() as i64) {
        sink.show(picture);
        shown += 1;
    }
    shown
}

fn wait_and_present(pacer: &mut Pacer<crate::Picture>, sink: &mut dyn FrameSink) {
    if let Some(due) = pacer.next_due() {
        let wait = due.saturating_sub(clock::now_ns() as i64).max(0) as u64;
        if wait > 0 {
            thread::sleep(Duration::from_nanos(wait));
        }
    }
    present_due(pacer, sink);
}

fn drain(pacer: &mut Pacer<crate::Picture>, sink: &mut dyn FrameSink) {
    while !pacer.is_empty() {
        wait_and_present(pacer, sink);
    }
}
