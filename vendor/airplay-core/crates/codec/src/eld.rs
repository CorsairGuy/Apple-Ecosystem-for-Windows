//! AAC-ELD через libavcodec: symphonia его не умеет, а свой декодер ELD —
//! это месяцы работы. Подключается фичей `ffmpeg`.
//!
//! Всё, что нужно для разбора тишины, пишется в лог всегда: конфиг, ушедший в
//! декодер, первый кадр, а раз в секунду — сколько пакетов пришло, сколько
//! кадров дал декодер, сколько ошибок и какой пик. Без этих чисел «тишина»
//! неотличима от «пакеты не пришли» и от «декодер молчит».

use std::time::Instant;

use ffmpeg_next as ff;

use crate::Error;

pub struct Eld {
    dec: ff::decoder::Audio,
    frame: ff::frame::Audio,
    /// Счётчики сводки: окно в одну секунду и итог за всё время.
    stats: Stats,
}

#[derive(Default)]
struct Stats {
    packets: u64,
    bytes: u64,
    silent: u64,
    frames: u64,
    peak: i32,
    errors: u64,
    first_error: Option<String>,
    said_frame: bool,
    since: Option<Instant>,
}

/// AudioSpecificConfig AAC-ELD: объектный тип 39, 44,1 кГц, стерео, кадр
/// 480 сэмплов — то, что шлёт iOS при зеркалировании (как у UxPlay).
/// Используется только если отправитель не прислал `config=` в SDP.
pub const ASC_44100_STEREO_480: [u8; 4] = [0xF8, 0xE8, 0x50, 0x00];

/// Access unit тишины: 4 байта, а не кадр AAC. Телефон шлёт его в паузах;
/// декодировать его нельзя — libavcodec ответит «Invalid data found».
pub const SILENT_AU: [u8; 4] = [0x00, 0x68, 0x34, 0x00];

/// Шестнадцатеричный дамп для лога.
pub fn hex(bytes: &[u8]) -> String {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(bytes.len() * 2);
    for byte in bytes {
        out.push(HEX[(byte >> 4) as usize] as char);
        out.push(HEX[(byte & 0x0f) as usize] as char);
    }
    out
}

impl Eld {
    pub fn new(config: &[u8]) -> Result<Self, Error> {
        let init = |e: ff::Error| Error::Init(format!("libavcodec: {e}"));
        tracing::info!(
            asc = %hex(config),
            asc_len = config.len(),
            "звук: AAC-ELD конфиг декодера"
        );
        crate::ff::init()?;
        let codec = ff::decoder::find(ff::codec::Id::AAC)
            .ok_or_else(|| Error::Init("в libavcodec нет декодера AAC".into()))?;
        let mut ctx = ff::codec::Context::new_with_codec(codec);
        crate::ff::set_extradata(&mut ctx, config)?;
        let dec = ctx
            .decoder()
            .open_as(codec)
            .map_err(init)?
            .audio()
            .map_err(init)?;
        Ok(Self {
            dec,
            frame: ff::frame::Audio::empty(),
            stats: Stats::default(),
        })
    }

    pub fn decode(&mut self, packet: &[u8], out: &mut Vec<i16>) -> Result<usize, Error> {
        let start = out.len();
        let result = self.decode_packet(packet, out);
        match result {
            Ok(frames) => {
                self.stats.frames += frames as u64;
                if let Some(peak) = out[start..].iter().map(|s| *s as i32).map(i32::abs).max() {
                    self.stats.peak = self.stats.peak.max(peak);
                }
            }
            Err(ref error) => {
                self.stats.errors += 1;
                if self.stats.first_error.is_none() {
                    self.stats.first_error = Some(format!("{error}"));
                }
            }
        }
        self.report();
        result
    }

    fn decode_packet(&mut self, packet: &[u8], out: &mut Vec<i16>) -> Result<usize, Error> {
        let err = |e: ff::Error| Error::Decode(e.to_string());
        self.stats.packets += 1;
        self.stats.bytes += packet.len() as u64;
        self.stats.since.get_or_insert_with(Instant::now);
        // Пауза отправителя: это маркер, а не кадр.
        if packet == SILENT_AU {
            self.stats.silent += 1;
            return Ok(0);
        }
        if !self.stats.said_frame {
            self.stats.said_frame = true;
            let head = &packet[..packet.len().min(32)];
            tracing::info!(
                len = packet.len(),
                head = %hex(head),
                "звук: первый кадр, ушедший в декодер"
            );
        }
        self.dec
            .send_packet(&ff::Packet::copy(packet))
            .map_err(err)?;
        let mut frames = 0;
        while self.dec.receive_frame(&mut self.frame).is_ok() {
            if !matches!(self.frame.format(), ff::format::Sample::F32(_)) {
                return Err(Error::Decode(format!(
                    "неожиданный формат сэмплов {:?}",
                    self.frame.format()
                )));
            }
            let n = self.frame.samples();
            let channels = self.frame.channels().max(1) as usize;
            let planar = self.frame.is_planar();
            let left = self.frame.plane::<f32>(0);
            let right = if planar && channels > 1 {
                self.frame.plane::<f32>(1)
            } else {
                left
            };
            let to_i16 = |s: f32| (s.clamp(-1.0, 1.0) * 32767.0) as i16;
            for i in 0..n {
                let (l, r) = if planar {
                    (left[i], right[i])
                } else {
                    (
                        left[i * channels],
                        left[i * channels + (channels > 1) as usize],
                    )
                };
                out.extend_from_slice(&[to_i16(l), to_i16(r)]);
            }
            frames += n;
        }
        Ok(frames)
    }

    /// Раз в секунду — одна строка с числами окна и итогом за всё время.
    fn report(&mut self) {
        let Some(since) = self.stats.since else {
            return;
        };
        if since.elapsed().as_secs() < 1 {
            return;
        }
        let peak = std::mem::take(&mut self.stats.peak);
        let first_error = self.stats.first_error.clone();
        tracing::info!(
            packets = self.stats.packets,
            bytes = self.stats.bytes,
            silent = self.stats.silent,
            frames = self.stats.frames,
            peak,
            errors = self.stats.errors,
            first_error = first_error.as_deref().unwrap_or("нет"),
            "звук: декодер AAC-ELD"
        );
        self.stats.since = Some(Instant::now());
    }

    pub fn reset(&mut self) {
        self.dec.flush();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn opens_eld() {
        let mut d = Eld::new(&ASC_44100_STEREO_480).unwrap();
        let mut out = Vec::new();
        // Мусор — ошибка, а не паника.
        let _ = d.decode(&[0x55; 64], &mut out);
    }

    /// Тот же путь через libavcodec, но на AAC-LC: ELD-кодера в обычном
    /// FFmpeg нет, а преобразование кадров общее.
    #[test]
    fn decodes_lc_through_libavcodec() {
        let mut data: &[u8] = include_bytes!("../tests/data/sine440.adts");
        let mut d = Eld::new(&[0x12, 0x10]).unwrap();
        let mut pcm = Vec::new();
        while data.len() > 7 && data[0] == 0xFF {
            let len = ((data[3] as usize & 3) << 11)
                | ((data[4] as usize) << 3)
                | (data[5] as usize >> 5);
            let header = if data[1] & 1 == 0 { 9 } else { 7 };
            d.decode(&data[header..len], &mut pcm).unwrap();
            data = &data[len..];
        }
        assert!(pcm.len() > 44_100 / 2, "кадров: {}", pcm.len() / 2);
        let peak = pcm.iter().map(|s| s.unsigned_abs()).max().unwrap();
        assert!(peak > 2000, "тихо: {peak}");
    }
}
