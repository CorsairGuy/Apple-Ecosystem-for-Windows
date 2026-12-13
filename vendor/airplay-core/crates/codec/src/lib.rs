//! Декодеры звука AirPlay: AAC-LC (буферизованный поток AirPlay 2), ALAC и
//! несжатый PCM (realtime-поток и AirPlay 1). Чистый Rust на symphonia. AAC-ELD (звук
//! зеркалирования экрана) и видео H.264/H.265 ([`video`]) — через libavcodec
//! с фичей `ffmpeg`.
//!
//! На выходе всегда интерлив i16: такой формат принимает любая звуковая
//! карта, и на слабом ARM не нужно гонять f32 через весь конвейер.

use symphonia::core::audio::{Channels, Position};
use symphonia::core::codecs::audio::well_known::{CODEC_ID_AAC, CODEC_ID_ALAC};
use symphonia::core::codecs::audio::{AudioCodecParameters, AudioDecoder, AudioDecoderOptions};
use symphonia::core::packet::PacketRef;
use symphonia::core::units::{Duration, Timestamp};

pub mod matrix;

#[cfg(feature = "ffmpeg")]
mod eld;
#[cfg(feature = "ffmpeg")]
mod ff;
#[cfg(feature = "ffmpeg")]
pub mod video;

#[derive(Debug, thiserror::Error)]
pub enum Error {
    #[error("кодек не создан: {0}")]
    Init(String),
    #[error("ошибка декодирования: {0}")]
    Decode(String),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Codec {
    Aac,
    Alac {
        bit_depth: u8,
        frames_per_packet: u32,
    },
    /// AAC-ELD, 480 сэмплов в пакете: звук зеркалирования экрана.
    AacEld,
    /// Несжатый 16-битный PCM, big-endian (`ct=1`): так шлют отправители
    /// без кодера, в том числе наш.
    Pcm {
        frames_per_packet: u32,
    },
}

/// Формат потока. AirPlay 2 сообщает его в SSRC каждого RTP-пакета
/// (значения из shairport-sync) или в поле `audioFormat` SETUP.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Format {
    pub codec: Codec,
    pub sample_rate: u32,
    pub channels: u8,
}

impl Format {
    pub const ALAC_44100: Format = Format {
        codec: Codec::Alac {
            bit_depth: 16,
            frames_per_packet: 352,
        },
        sample_rate: 44100,
        channels: 2,
    };

    pub fn from_ssrc(ssrc: u32) -> Option<Format> {
        let aac = |sample_rate, channels| Format {
            codec: Codec::Aac,
            sample_rate,
            channels,
        };
        Some(match ssrc {
            0x0000_FACE => Self::ALAC_44100,
            0x1500_0000 => Format {
                codec: Codec::Alac {
                    bit_depth: 24,
                    frames_per_packet: 352,
                },
                sample_rate: 48000,
                channels: 2,
            },
            0x1600_0000 => aac(44100, 2),
            0x1700_0000 => aac(48000, 2),
            0x2700_0000 => aac(48000, 6),
            0x2800_0000 => aac(48000, 8),
            _ => return None,
        })
    }

    /// Кадров (сэмплов на канал) в одном пакете.
    pub fn frames_per_packet(&self) -> u32 {
        match self.codec {
            Codec::Aac => 1024,
            Codec::AacEld => 480,
            Codec::Alac {
                frames_per_packet, ..
            }
            | Codec::Pcm { frames_per_packet } => frames_per_packet,
        }
    }
}

pub struct Decoder {
    format: Format,
    inner: Inner,
    scratch: Vec<i16>,
}

enum Inner {
    Symphonia(Box<dyn AudioDecoder>),
    Pcm,
    #[cfg(feature = "ffmpeg")]
    Ffmpeg(eld::Eld),
}

impl Decoder {
    pub fn new(format: Format) -> Result<Self, Error> {
        Self::new_with_config(format, None)
    }

    /// То же, но с AudioSpecificConfig отправителя: AAC-ELD присылает его в
    /// SDP (`a=fmtp:96 … config=<hex>`). Без конфига берётся постоянный
    /// 44,1 кГц/стерео/480 — так шлёт iOS при зеркалировании; конфиг из SDP
    /// важнее, потому что частота и длина кадра бывают другими.
    pub fn new_with_config(format: Format, config: Option<&[u8]>) -> Result<Self, Error> {
        if !matches!(format.channels, 1 | 2 | 6 | 8) {
            return Err(Error::Init(format!(
                "{} каналов: поддерживаются моно, стерео, 5.1 и 7.1",
                format.channels
            )));
        }
        if format.codec == Codec::Aac && format.channels > 2 {
            return Err(Error::Init(
                "многоканальный AAC: symphonia его не декодирует".into(),
            ));
        }
        if let Codec::Pcm { .. } = format.codec {
            return Ok(Self {
                format,
                inner: Inner::Pcm,
                scratch: Vec::new(),
            });
        }
        if format.codec == Codec::AacEld {
            #[cfg(feature = "ffmpeg")]
            {
                let asc = config.unwrap_or(&eld::ASC_44100_STEREO_480);
                return Ok(Self {
                    format,
                    inner: Inner::Ffmpeg(eld::Eld::new(asc)?),
                    scratch: Vec::new(),
                });
            }
            #[cfg(not(feature = "ffmpeg"))]
            return Err(Error::Init(
                "AAC-ELD: соберите с фичей ffmpeg (нужен libavcodec)".into(),
            ));
        }
        let mut params = AudioCodecParameters::new();
        params
            .with_sample_rate(format.sample_rate)
            .with_channels(channels(format.channels));
        match format.codec {
            Codec::Aac => {
                params
                    .for_codec(CODEC_ID_AAC)
                    .with_extra_data(aac_config(format).into());
            }
            Codec::Alac {
                bit_depth,
                frames_per_packet,
            } => {
                params
                    .for_codec(CODEC_ID_ALAC)
                    .with_extra_data(alac_cookie(format, bit_depth, frames_per_packet).into());
            }
            Codec::AacEld | Codec::Pcm { .. } => unreachable!("разобран выше"),
        }
        let inner = symphonia::default::get_codecs()
            .make_audio_decoder(&params, &AudioDecoderOptions::default())
            .map_err(|e| Error::Init(e.to_string()))?;
        Ok(Self {
            format,
            inner: Inner::Symphonia(inner),
            scratch: Vec::new(),
        })
    }

    pub fn format(&self) -> Format {
        self.format
    }

    /// Декодирует пакет и дописывает стерео i16 в `out`. Возвращает число кадров.
    pub fn decode(&mut self, packet: &[u8], out: &mut Vec<i16>) -> Result<usize, Error> {
        let inner = match &mut self.inner {
            Inner::Symphonia(d) => d,
            Inner::Pcm => return Ok(pcm(packet, self.format.channels, out)),
            #[cfg(feature = "ffmpeg")]
            Inner::Ffmpeg(d) => return d.decode(packet, out),
        };
        let packet = PacketRef::new(0, Timestamp::new(0), Duration::new(1), packet);
        let buf = inner
            .decode_ref(&packet)
            .map_err(|e| Error::Decode(e.to_string()))?;
        let channels = buf.spec().channels().count().max(1);
        let frames = buf.frames();
        buf.copy_to_vec_interleaved(&mut self.scratch);
        if channels == 2 {
            out.extend_from_slice(&self.scratch);
        } else {
            for frame in self.scratch.chunks_exact(channels) {
                let (l, r) = downmix(frame);
                out.extend_from_slice(&[l, r]);
            }
        }
        Ok(frames)
    }

    pub fn reset(&mut self) {
        match &mut self.inner {
            Inner::Symphonia(d) => d.reset(),
            Inner::Pcm => {}
            #[cfg(feature = "ffmpeg")]
            Inner::Ffmpeg(d) => d.reset(),
        }
    }
}

/// PCM S16BE в стерео i16; лишние байты в конце пакета отбрасываются.
fn pcm(packet: &[u8], channels: u8, out: &mut Vec<i16>) -> usize {
    let channels = channels.max(1) as usize;
    let mut frames = 0;
    let mut frame = [0i16; 8];
    for raw in packet.chunks_exact(2 * channels) {
        let n = channels.min(frame.len());
        for (i, s) in raw.chunks_exact(2).take(n).enumerate() {
            frame[i] = i16::from_be_bytes([s[0], s[1]]);
        }
        let (l, r) = if channels == 2 {
            (frame[0], frame[1])
        } else {
            downmix(&frame[..n])
        };
        out.extend_from_slice(&[l, r]);
        frames += 1;
    }
    frames
}

/// −3 дБ (0.7071) в Q8: центр и тыловые/боковые каналы.
const MINUS_3DB: i32 = 181;

/// Сведение в стерео по ITU-R BS.775: фронт как есть, центр и surround
/// с −3 дБ, LFE не подмешивается (его не удваиваем в стерео). Порядок
/// каналов — symphonia: FL, FR, FC, LFE, RL, RR[, SL, SR]. Сумма
/// считается в i32 и насыщается, чтобы не было переполнения i16.
fn downmix(frame: &[i16]) -> (i16, i16) {
    let clip = |v: i32| v.clamp(i16::MIN as i32, i16::MAX as i32) as i16;
    match frame {
        [m] => (*m, *m),
        [l, r] => (*l, *r),
        [l, r, c, _lfe, rl, rr] => {
            let l = *l as i32 + *c as i32 * MINUS_3DB / 256 + *rl as i32 * MINUS_3DB / 256;
            let r = *r as i32 + *c as i32 * MINUS_3DB / 256 + *rr as i32 * MINUS_3DB / 256;
            (clip(l), clip(r))
        }
        [l, r, c, _lfe, rl, rr, sl, sr] => {
            let l = *l as i32
                + *c as i32 * MINUS_3DB / 256
                + *rl as i32 * MINUS_3DB / 256
                + *sl as i32 * MINUS_3DB / 256;
            let r = *r as i32
                + *c as i32 * MINUS_3DB / 256
                + *rr as i32 * MINUS_3DB / 256
                + *sr as i32 * MINUS_3DB / 256;
            (clip(l), clip(r))
        }
        _ => (0, 0),
    }
}

fn channels(n: u8) -> Channels {
    let p = match n {
        1 => Position::FRONT_CENTER,
        6 => {
            Position::FRONT_LEFT
                | Position::FRONT_RIGHT
                | Position::FRONT_CENTER
                | Position::LFE1
                | Position::REAR_LEFT
                | Position::REAR_RIGHT
        }
        8 => {
            Position::FRONT_LEFT
                | Position::FRONT_RIGHT
                | Position::FRONT_CENTER
                | Position::LFE1
                | Position::REAR_LEFT
                | Position::REAR_RIGHT
                | Position::SIDE_LEFT
                | Position::SIDE_RIGHT
        }
        _ => Position::FRONT_LEFT | Position::FRONT_RIGHT,
    };
    Channels::Positioned(p)
}

/// AudioSpecificConfig AAC-ELD (ISO 14496-3 §1.6.2.1) из того, что сказал
/// отправитель: объектный тип 39, частота, каналы и длина кадра. Для кадра
/// 480 сэмплов бит `frameLengthFlag` стоит, для 512 — снят.
///
/// Так конфиг совпадает с потоком без подбора: iOS при зеркалировании шлёт
/// в SETUP `sr` и `spf`, и оба значения идут сюда.
pub fn eld_config(sample_rate: u32, channels: u8, frames_per_packet: u32) -> Option<[u8; 4]> {
    let frequency = match sample_rate {
        96_000 => 0,
        88_200 => 1,
        64_000 => 2,
        48_000 => 3,
        44_100 => 4,
        32_000 => 5,
        24_000 => 6,
        22_050 => 7,
        16_000 => 8,
        12_000 => 9,
        11_025 => 10,
        8_000 => 11,
        _ => return None,
    };
    if !matches!(channels, 1 | 2) {
        return None;
    }
    let short_frame = match frames_per_packet {
        480 => 1u32,
        512 => 0,
        _ => return None,
    };
    // Поток бит: 5 (escape) + 6 (AOT 39) + 4 (частота) + 4 (каналы)
    // + 1 (длина кадра) + 1 (core coder) + 1 (расширение) = 22 бита.
    let bits: u32 = (31u32 << 27)
        | (7u32 << 21)
        | ((frequency as u32) << 17)
        | ((channels as u32) << 13)
        | ((short_frame as u32) << 12);
    Some(bits.to_be_bytes())
}

/// AudioSpecificConfig (ISO 14496-3): AAC-LC, индекс частоты, число каналов.
fn aac_config(f: Format) -> Vec<u8> {
    let freq: u16 = match f.sample_rate {
        96000 => 0,
        88200 => 1,
        64000 => 2,
        48000 => 3,
        32000 => 5,
        24000 => 6,
        22050 => 7,
        16000 => 8,
        _ => 4, // 44100
    };
    let ch: u16 = match f.channels {
        8 => 7,
        n => n as u16,
    };
    let v = (2u16 << 11) | (freq << 7) | (ch << 3);
    v.to_be_bytes().to_vec()
}

/// ALACSpecificConfig (24 байта) с параметрами по умолчанию кодера Apple.
fn alac_cookie(f: Format, bit_depth: u8, frames_per_packet: u32) -> Vec<u8> {
    let mut c = Vec::with_capacity(24);
    c.extend_from_slice(&frames_per_packet.to_be_bytes());
    c.extend_from_slice(&[0, bit_depth, 40, 10, 14, f.channels]);
    c.extend_from_slice(&255u16.to_be_bytes());
    c.extend_from_slice(&0u32.to_be_bytes());
    c.extend_from_slice(&0u32.to_be_bytes());
    c.extend_from_slice(&f.sample_rate.to_be_bytes());
    c
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ssrc_formats() {
        assert_eq!(Format::from_ssrc(0x1600_0000).unwrap().codec, Codec::Aac);
        assert_eq!(Format::from_ssrc(0xFACE), Some(Format::ALAC_44100));
        assert_eq!(Format::from_ssrc(0x1234), None);
        assert_eq!(Format::from_ssrc(0x1700_0000).unwrap().sample_rate, 48000);
    }

    #[test]
    fn eld_config_matches_the_known_streams() {
        // 44,1 кГц / стерео / 480 — зеркалирование iOS (UxPlay, реальный захват).
        assert_eq!(
            eld_config(44_100, 2, 480),
            Some([0xF8, 0xE8, 0x50, 0x00])
        );
        // 48 кГц / стерео / 480 — CoreDevice-захват (конфиг после правки бита).
        assert_eq!(
            eld_config(48_000, 2, 480),
            Some([0xF8, 0xE6, 0x50, 0x00])
        );
        // 48 кГц / стерео / 512 — то, что телефон пишет в ASC без правки.
        assert_eq!(
            eld_config(48_000, 2, 512),
            Some([0xF8, 0xE6, 0x40, 0x00])
        );
        assert_eq!(eld_config(44_100, 3, 480), None);
        assert_eq!(eld_config(44_100, 2, 1024), None);
    }

    #[test]
    fn aac_config_bytes() {
        // Эталон: AAC-LC 44,1 кГц стерео = 0x12 0x10.
        assert_eq!(
            aac_config(Format::from_ssrc(0x1600_0000).unwrap()),
            [0x12, 0x10]
        );
        assert_eq!(
            aac_config(Format::from_ssrc(0x1700_0000).unwrap()),
            [0x11, 0x90]
        );
    }

    #[test]
    fn decoders_initialise() {
        for ssrc in [0xFACE, 0x1500_0000, 0x1600_0000, 0x1700_0000] {
            Decoder::new(Format::from_ssrc(ssrc).unwrap()).unwrap();
        }
        // AAC 5.1/7.1 symphonia пока не умеет: такой поток отклоняем при SETUP.
        assert!(Decoder::new(Format::from_ssrc(0x2700_0000).unwrap()).is_err());
    }

    /// Несжатый кадр ALAC: заголовок с флагом «escape» и сырые сэмплы.
    #[test]
    fn alac_uncompressed_frame() {
        let mut d = Decoder::new(Format::ALAC_44100).unwrap();
        let frames = 352;
        let mut bits = BitWriter::default();
        bits.put(1, 3); // два канала (CPE)
        bits.put(0, 4);
        bits.put(0, 12);
        bits.put(0, 1); // размер кадра стандартный
        bits.put(0, 2);
        bits.put(1, 1); // escape: без сжатия
        for i in 0..frames {
            bits.put((i * 10) as u32 & 0xffff, 16);
            bits.put((-(i as i32) * 10) as u32 & 0xffff, 16);
        }
        bits.put(7, 3); // END
        let mut out = Vec::new();
        assert_eq!(d.decode(&bits.finish(), &mut out).unwrap(), frames);
        assert_eq!(out.len(), frames * 2);
        assert_eq!(&out[..4], &[0, 0, 10, -10]);
        assert_eq!(out[2 * 351], 3510);
    }

    #[test]
    fn pcm_big_endian() {
        let mut d = Decoder::new(Format {
            codec: Codec::Pcm {
                frames_per_packet: 2,
            },
            sample_rate: 44100,
            channels: 2,
        })
        .unwrap();
        let mut out = Vec::new();
        let n = d.decode(
            &[0x01, 0x02, 0xff, 0xfe, 0x7f, 0xff, 0x80, 0x00, 0xaa],
            &mut out,
        );
        assert_eq!(n.unwrap(), 2);
        assert_eq!(out, [0x0102, -2, i16::MAX, i16::MIN]);
    }

    #[test]
    fn downmix_keeps_center() {
        assert_eq!(downmix(&[100]), (100, 100));
        assert_eq!(downmix(&[100, -100]), (100, -100));
        assert_eq!(downmix(&[100, -100, 256, 0, 0, 0]), (281, 81));
    }

    /// 5.1: фронт, центр и тыл с −3 дБ, LFE не подмешивается.
    #[test]
    fn downmix_5_1_uses_center_and_rear() {
        assert_eq!(
            downmix(&[1000, -1000, 256, 20000, 256, -256]),
            (1362, -1000)
        );
    }

    /// 7.1: боковые каналы добавляются к своей стороне.
    #[test]
    fn downmix_7_1_adds_sides() {
        assert_eq!(downmix(&[100, 200, 0, 0, 0, 0, 256, -256]), (281, 19));
    }

    #[test]
    fn downmix_saturates_instead_of_wrapping() {
        let max = [
            i16::MAX,
            i16::MAX,
            i16::MAX,
            0,
            i16::MAX,
            i16::MAX,
            i16::MAX,
            i16::MAX,
        ];
        assert_eq!(downmix(&max), (i16::MAX, i16::MAX));
        let min = [
            i16::MIN,
            i16::MIN,
            i16::MIN,
            0,
            i16::MIN,
            i16::MIN,
            i16::MIN,
            i16::MIN,
        ];
        assert_eq!(downmix(&min), (i16::MIN, i16::MIN));
    }

    #[test]
    fn only_mono_stereo_5_1_and_7_1_are_accepted() {
        let format = |channels, codec| Format {
            codec,
            sample_rate: 48_000,
            channels,
        };
        let pcm = Codec::Pcm {
            frames_per_packet: 352,
        };
        for channels in [1, 2, 6, 8] {
            Decoder::new(format(channels, pcm)).unwrap();
        }
        for channels in [3, 4, 5, 7] {
            assert!(Decoder::new(format(channels, pcm)).is_err(), "{channels}");
        }
        // Многоканальный AAC не декодируется symphonia — отклоняем сразу.
        assert!(Decoder::new(format(6, Codec::Aac)).is_err());
    }

    /// PCM 5.1 превращается в стерео с тем же порядком каналов в пакете.
    #[test]
    fn pcm_5_1_downmix() {
        let mut d = Decoder::new(Format {
            codec: Codec::Pcm {
                frames_per_packet: 1,
            },
            sample_rate: 48_000,
            channels: 6,
        })
        .unwrap();
        let mut packet = Vec::new();
        for s in [1000i16, -1000, 256, 20000, 256, -256] {
            packet.extend_from_slice(&s.to_be_bytes());
        }
        let mut out = Vec::new();
        assert_eq!(d.decode(&packet, &mut out).unwrap(), 1);
        assert_eq!(out, [1362, -1000]);
    }

    #[derive(Default)]
    struct BitWriter {
        bytes: Vec<u8>,
        acc: u64,
        n: u32,
    }

    impl BitWriter {
        fn put(&mut self, v: u32, bits: u32) {
            self.acc = (self.acc << bits) | (v as u64 & ((1u64 << bits) - 1));
            self.n += bits;
            while self.n >= 8 {
                self.n -= 8;
                self.bytes.push((self.acc >> self.n) as u8);
            }
        }
        fn finish(mut self) -> Vec<u8> {
            if self.n > 0 {
                let pad = 8 - self.n;
                self.put(0, pad);
            }
            self.bytes
        }
    }
}
