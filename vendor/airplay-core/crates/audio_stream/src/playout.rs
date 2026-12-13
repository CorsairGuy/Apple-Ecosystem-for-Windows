//! Буфер пакетов и поток вывода.
//!
//! Пакеты лежат в сжатом виде и декодируются прямо перед выводом: iPhone
//! присылает буферизованный поток на десятки секунд вперёд, и держать его
//! в PCM на слабом устройстве незачем.
//!
//! Подстройка к часам отправителя — как в shairport-sync: если вывод
//! отстаёт или спешит больше чем на полмиллисекунды, в очередной пакет
//! добавляем или из него выбрасываем один кадр. На слух это незаметно, в
//! отличие от ресемплинга не стоит процессору ничего.

use std::collections::BTreeMap;
use std::sync::{Arc, Condvar, Mutex, MutexGuard};
use std::time::{Duration, Instant};

use audio::{CHANNELS, Sink};
use clock::{Anchor, TimeSource, now_ns};
use codec::{Decoder, Format};
use tracing::{debug, info, warn};

/// Сколько кадров пишем за раз, если пакета нет (тишина).
const CHUNK: usize = 352;
/// Порог подстройки: ±0,5 мс при 44,1 кГц.
const NUDGE_FRAMES: i64 = 22;
/// Расхождение, после которого не подстраиваемся, а перепрыгиваем.
const RESYNC_NS: i64 = 100_000_000;
/// Предел очереди пакетов (около полутора минут AAC 44,1 кГц): сессия на
/// паузе или ушедший вперёд отправитель не должны съедать память без предела.
const MAX_BUFFERED_PACKETS: usize = 4096;

#[derive(Debug, Clone)]
pub struct Config {
    /// Устройство вывода: `default`, `null` или имя ALSA.
    pub device: String,
    /// Размер буфера звуковой карты.
    pub output_latency: Duration,
    /// Задержка, с которой играем, если часов отправителя нет (без PTP).
    pub fallback_latency: Duration,
    /// Свой вывод вместо `device`.
    pub sink: Option<audio::SinkFactory>,
    /// Сдвиг момента воспроизведения, нс: меньше нуля — играть раньше
    /// (компенсирует задержку после звуковой карты), больше — позже. Как
    /// `audio_backend_latency_offset_in_seconds` в shairport-sync.
    pub latency_offset_ns: i64,
    /// Тот же сдвиг, когда в сессии есть другие приёмники (мультирум);
    /// `None` — как `latency_offset_ns`.
    pub group_latency_offset_ns: Option<i64>,
}

impl Default for Config {
    fn default() -> Self {
        Self {
            device: "default".into(),
            output_latency: Duration::from_millis(100),
            fallback_latency: Duration::from_millis(250),
            sink: None,
            latency_offset_ns: 0,
            group_latency_offset_ns: None,
        }
    }
}

struct Packet {
    ssrc: u32,
    payload: Vec<u8>,
}

/// Время с учётом переполнения 32-битной RTP-метки.
#[derive(Default)]
struct Unwrap {
    last: Option<(u32, i64)>,
}

impl Unwrap {
    fn extend(&mut self, ts: u32) -> i64 {
        let ext = match self.last {
            None => ts as i64,
            Some((last, ext)) => ext + rtp::ts_diff(ts, last) as i64,
        };
        self.last = Some((ts, ext));
        ext
    }

    fn peek(&self, ts: u32) -> i64 {
        match self.last {
            None => ts as i64,
            Some((last, ext)) => ext + rtp::ts_diff(ts, last) as i64,
        }
    }
}

#[derive(Default)]
struct State {
    packets: BTreeMap<i64, Packet>,
    unwrap: Unwrap,
    anchor: Option<Anchor>,
    /// Локальное время якоря, если часов отправителя нет.
    fallback_local_ns: i64,
    /// Якорь поставлен по своим часам ([`Playout::play_from`]).
    local_anchor: bool,
    /// Формат из SETUP (realtime); буферизованный поток сообщает его в SSRC.
    format: Option<Format>,
    /// AudioSpecificConfig отправителя (AAC-ELD): частота и длина кадра из
    /// SETUP, а не постоянные значения.
    aac_config: Option<Vec<u8>>,
    volume_db: f32,
    /// Действующий сдвиг воспроизведения, нс.
    latency_offset_ns: i64,
    /// Сессия с другими приёмниками (мультирум).
    grouped: bool,
    /// Растёт при перемотке и смене якоря: поток вывода начинает заново.
    epoch: u64,
    /// Самая поздняя метка, которую вывод уже прошёл (или выбросил).
    /// Пакет с более ранней меткой опоздал и не должен звучать заново.
    played_through: Option<i64>,
    stopped: bool,
}

pub struct Playout {
    shared: Arc<(Mutex<State>, Condvar)>,
    offsets: (i64, Option<i64>),
    /// Счётчики принятых пакетов: «звука нет» надо отличать от «пакеты не
    /// пришли» без включения отдельной трассы.
    rx: Mutex<Rx>,
}

/// Что пришло по сети за окно в секунду.
struct Rx {
    packets: u64,
    bytes: u64,
    /// Пакеты не длиннее четырёх байт: маркер тишины, а не кадр AAC.
    small: u64,
    said_first: bool,
    since: Instant,
}

impl Default for Rx {
    fn default() -> Self {
        Self {
            packets: 0,
            bytes: 0,
            small: 0,
            said_first: false,
            since: Instant::now(),
        }
    }
}

/// Шестнадцатеричный дамп первых байт пакета.
fn hex(bytes: &[u8]) -> String {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(bytes.len() * 2);
    for byte in bytes {
        out.push(HEX[(byte >> 4) as usize] as char);
        out.push(HEX[(byte & 0x0f) as usize] as char);
    }
    out
}

impl Playout {
    pub fn start(cfg: Config, time: Arc<dyn TimeSource>, format: Option<Format>) -> Playout {
        Self::start_with_config(cfg, time, format, None)
    }

    /// То же, но с AudioSpecificConfig: AAC-ELD получает его из SETUP.
    pub fn start_with_config(
        cfg: Config,
        time: Arc<dyn TimeSource>,
        format: Option<Format>,
        aac_config: Option<Vec<u8>>,
    ) -> Playout {
        let shared = Arc::new((
            Mutex::new(State {
                format,
                aac_config,
                latency_offset_ns: cfg.latency_offset_ns,
                played_through: None,
                ..State::default()
            }),
            Condvar::new(),
        ));
        let thread_shared = shared.clone();
        let offsets = (cfg.latency_offset_ns, cfg.group_latency_offset_ns);
        let spawned = std::thread::Builder::new()
            .name("playout".into())
            .spawn(move || Output::new(cfg, time, thread_shared).run());
        if let Err(e) = spawned {
            warn!("поток вывода не запущен: {e}");
        }
        Playout {
            shared,
            offsets,
            rx: Mutex::new(Rx::default()),
        }
    }

    fn lock(&self) -> MutexGuard<'_, State> {
        self.shared.0.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// Считает принятые пакеты и пишет сводку раз в секунду. Формат и размер
    /// видны здесь раньше, чем у декодера: тишина из-за молчащего телефона
    /// или из-за неудачной расшифровки различаются этой строкой.
    fn count(&self, payload: &[u8]) {
        let Ok(mut rx) = self.rx.lock() else {
            return;
        };
        rx.packets += 1;
        rx.bytes += payload.len() as u64;
        if payload.len() <= 4 {
            rx.small += 1;
        }
        if !rx.said_first {
            rx.said_first = true;
            info!(
                len = payload.len(),
                head = %hex(&payload[..payload.len().min(16)]),
                "звук: первый пакет потока"
            );
        }
        if rx.since.elapsed() >= Duration::from_secs(1) {
            info!(
                packets = rx.packets,
                bytes = rx.bytes,
                small = rx.small,
                "звук: пакеты за секунду"
            );
            rx.packets = 0;
            rx.bytes = 0;
            rx.small = 0;
            rx.since = Instant::now();
        }
    }

    fn changed(&self) {
        self.shared.1.notify_all();
    }

    /// Пакет после расшифровки: метка, SSRC (формат) и сжатые данные.
    pub fn push(&self, timestamp: u32, ssrc: u32, payload: Vec<u8>) {
        self.count(&payload);
        let mut s = self.lock();
        if s.stopped {
            // Сессия закрыта, а подключение ещё живёт: не копим пакеты в никуда.
            return;
        }
        let ext = s.unwrap.peek(timestamp);
        // Дубль или пакет, который вывод уже прошёл: первый вариант уже
        // прозвучал (или был выброшен), повторять его нельзя.
        if s.packets.contains_key(&ext) || s.played_through.is_some_and(|played| ext <= played) {
            debug!(ext, "пакет уже играл или повторён, отброшен");
            return;
        }
        let ext = s.unwrap.extend(timestamp);
        s.packets.insert(ext, Packet { ssrc, payload });
        if s.packets.len() > MAX_BUFFERED_PACKETS {
            let excess = s.packets.len() - MAX_BUFFERED_PACKETS;
            let stale: Vec<i64> = s.packets.keys().take(excess).copied().collect();
            for ts in stale {
                s.packets.remove(&ts);
            }
            debug!(
                dropped = excess,
                "буфер переполнен, старые пакеты отброшены"
            );
        }
        drop(s);
        self.changed();
    }

    /// SETRATEANCHORTIME или синхропакет realtime-потока. Якорь приходит
    /// и во время игры (раз в секунду в realtime): если он согласуется с
    /// прежним, вывод продолжается без щелчка.
    pub fn set_anchor(&self, anchor: Anchor) {
        let mut s = self.lock();
        let rate = s
            .format
            .or_else(|| {
                s.packets
                    .values()
                    .next()
                    .and_then(|p| Format::from_ssrc(p.ssrc))
            })
            // 0 пришёл бы из испорченного SETUP; дальше делим на это число.
            .map_or(44_100, |f| f.sample_rate.max(1)) as i64;
        let jump = match s.anchor {
            None => true,
            // Переход с собственного якоря на часы отправителя меняет систему
            // отсчёта: продолжать прежний курсор нельзя.
            Some(_) if s.local_anchor => true,
            Some(old) => {
                let frames = rtp::ts_diff(anchor.rtp, old.rtp) as i64;
                let expected = old.network_ns as i64 + frames * 1_000_000_000 / rate;
                old.playing != anchor.playing
                    || old.timeline != anchor.timeline
                    || (anchor.network_ns as i64 - expected).abs() > RESYNC_NS
            }
        };
        if jump {
            if anchor.playing {
                info!(rtp = anchor.rtp, "воспроизведение");
            } else {
                info!("пауза");
            }
            s.epoch += 1;
        }
        s.local_anchor = false;
        s.anchor = Some(anchor);
        s.fallback_local_ns = now_ns() as i64;
        drop(s);
        self.changed();
    }

    /// Realtime-поток без часов отправителя: играем с первого пакета через
    /// `fallback_latency` по своим часам.
    pub fn play_from(&self, rtp: u32) {
        let mut s = self.lock();
        if s.anchor.is_some() {
            return;
        }
        info!(rtp, "воспроизведение по своим часам");
        s.anchor = Some(Anchor {
            rtp,
            network_ns: 0,
            timeline: 0,
            playing: true,
        });
        s.local_anchor = true;
        s.fallback_local_ns = now_ns() as i64;
        s.epoch += 1;
        drop(s);
        self.changed();
    }

    /// FLUSHBUFFERED: выбросить пакеты с `from` (если задано) до `until`.
    pub fn flush(&self, from: Option<u32>, until: u32) {
        let mut s = self.lock();
        let until = s.unwrap.peek(until);
        let from = from.map(|f| s.unwrap.peek(f));
        let before = s.packets.len();
        s.packets
            .retain(|&ts, _| ts >= until || from.is_some_and(|f| ts < f));
        debug!(dropped = before - s.packets.len(), "сброс буфера");
        s.epoch += 1;
        drop(s);
        self.changed();
    }

    /// Classic RAOP FLUSH discards packets before the specified RTP boundary.
    /// Keep a watermark so delayed packets from before it cannot be replayed.
    pub fn flush_classic(&self, boundary: u32) {
        if boundary == 0 {
            self.clear();
            return;
        }
        let mut s = self.lock();
        let until = s.unwrap.peek(boundary);
        s.packets.retain(|&ts, _| ts >= until);
        let cutoff = until - 1;
        s.played_through = Some(s.played_through.map_or(cutoff, |old| old.max(cutoff)));
        s.epoch += 1;
        drop(s);
        self.changed();
    }

    /// Classic FLUSH: отправитель объявил весь буфер недействительным
    /// (перемотка, смена трека).
    pub fn clear(&self) {
        let mut s = self.lock();
        let dropped = s.packets.len();
        s.packets.clear();
        s.epoch += 1;
        debug!(dropped, "FLUSH: буфер очищен");
        drop(s);
        self.changed();
    }

    pub fn set_volume(&self, db: f32) {
        self.lock().volume_db = db;
    }

    /// В сессии есть другие приёмники: сдвиг для мультирума.
    pub fn set_grouped(&self, grouped: bool) {
        let (solo, group) = self.offsets;
        let offset = if grouped { group.unwrap_or(solo) } else { solo };
        let mut s = self.lock();
        if s.latency_offset_ns != offset || s.grouped != grouped {
            info!(
                offset_ms = offset / 1_000_000,
                grouped,
                group_offset = group.is_some(),
                "сдвиг воспроизведения"
            );
            s.latency_offset_ns = offset;
            s.grouped = grouped;
        }
    }

    pub fn stop(&self) {
        let mut s = self.lock();
        s.stopped = true;
        s.packets.clear();
        drop(s);
        self.changed();
    }

    pub fn buffered_packets(&self) -> usize {
        self.lock().packets.len()
    }
}

impl Drop for Playout {
    fn drop(&mut self) {
        self.stop();
    }
}

struct Output {
    cfg: Config,
    time: Arc<dyn TimeSource>,
    shared: Arc<(Mutex<State>, Condvar)>,
    sink: Option<Box<dyn Sink>>,
    decoder: Option<(u32, Decoder)>,
    /// Следующий кадр к выводу.
    cursor: Option<i64>,
    epoch: u64,
    pcm: Vec<i16>,
    /// Громкость, уже переданная выводу, и применил ли он её сам.
    applied_volume: Option<(f32, bool)>,
    /// SSRC, для которого формат не определился: чтобы не писать в лог на
    /// каждый пакет и не замирать на нём.
    unknown_ssrc: Option<u32>,
    /// SSRC, для которого декодер уже не открылся.
    decoder_failed: Option<u32>,
    /// Время неудачной попытки открыть вывод: устройство могло появиться
    /// позже (монитор проснулся), и тогда звук надо попробовать снова.
    retry_at: Option<Instant>,
}

impl Output {
    fn new(cfg: Config, time: Arc<dyn TimeSource>, shared: Arc<(Mutex<State>, Condvar)>) -> Self {
        Self {
            cfg,
            time,
            shared,
            sink: None,
            decoder: None,
            cursor: None,
            epoch: 0,
            pcm: Vec::new(),
            applied_volume: None,
            unknown_ssrc: None,
            decoder_failed: None,
            retry_at: None,
        }
    }

    fn run(mut self) {
        loop {
            let shared = self.shared.clone();
            let (lock, cvar) = &*shared;
            let mut s = lock.lock().unwrap_or_else(|e| e.into_inner());
            loop {
                if s.stopped {
                    if let Some(sink) = &mut self.sink {
                        sink.stop();
                    }
                    return;
                }
                let playing = s.anchor.is_some_and(|a| a.playing);
                if playing && !s.packets.is_empty() {
                    break;
                }
                if s.epoch != self.epoch {
                    // Пауза или перемотка: замолкаем сразу, а не после буфера карты.
                    self.epoch = s.epoch;
                    self.cursor = None;
                    if let Some(sink) = &mut self.sink {
                        sink.stop();
                    }
                }
                s = cvar.wait(s).unwrap_or_else(|e| e.into_inner());
            }
            if s.epoch != self.epoch {
                self.epoch = s.epoch;
                self.cursor = None;
                if let Some(sink) = &mut self.sink {
                    sink.stop();
                }
            }
            let Some(chunk) = self.next_chunk(&mut s) else {
                drop(s);
                std::thread::sleep(Duration::from_millis(5));
                continue;
            };
            let gain = self.gain(s.volume_db);
            drop(s);
            let mut samples = chunk;
            audio::apply_gain(&mut samples, gain);
            if let Some(sink) = &mut self.sink
                && let Err(e) = sink.write(&samples)
            {
                warn!("вывод звука: {e}");
                self.sink = None;
                std::thread::sleep(Duration::from_millis(500));
            }
        }
    }

    /// Готовит очередную порцию сэмплов. Вызывается под замком состояния.
    fn next_chunk(&mut self, s: &mut State) -> Option<Vec<i16>> {
        let anchor = s.anchor?;
        let (&first_ts, first) = s.packets.iter().next()?;
        let first_ssrc = first.ssrc;
        let Some(format) = s.format.or_else(|| Format::from_ssrc(first_ssrc)) else {
            // SSRC не несёт формат: такой пакет не сыграть. Раньше поток
            // замирал на нём навсегда, без единой строки в логе.
            if self.unknown_ssrc != Some(first_ssrc) {
                warn!(
                    ssrc = first_ssrc,
                    "неизвестный формат потока, пакет отброшен"
                );
                self.unknown_ssrc = Some(first_ssrc);
            }
            s.packets.remove(&first_ts);
            s.played_through = Some(first_ts);
            return Some(Vec::new());
        };
        self.unknown_ssrc = None;
        let rate = format.sample_rate.max(1);
        self.ensure_sink(rate)?;
        let sink = self.sink.as_mut()?;

        // Когда прозвучит кадр, который мы запишем сейчас.
        let heard_at = now_ns() as i64 + sink.delay_frames() as i64 * 1_000_000_000 / rate as i64;
        let anchor_ext = s.unwrap.peek(anchor.rtp);
        let offset = match s.local_anchor {
            true => None,
            false => self.time.offset(anchor.timeline),
        };
        let anchor_local = match offset {
            Some(offset) => anchor.network_ns as i64 - offset,
            None => s.fallback_local_ns + self.cfg.fallback_latency.as_nanos() as i64,
        } + s.latency_offset_ns;
        let due = anchor_ext + (heard_at - anchor_local) * rate as i64 / 1_000_000_000;

        let cursor = *self.cursor.get_or_insert_with(|| {
            debug!(due, first_ts, "старт вывода");
            due
        });
        let error = cursor - due; // > 0: спешим, < 0: опаздываем
        let error_ns = error * 1_000_000_000 / rate as i64;
        if error_ns.abs() > RESYNC_NS {
            if error > 0 {
                // Рано: допишем тишину до нужного момента.
                let frames = error.min(rate as i64) as usize;
                return Some(vec![0; frames * CHANNELS]);
            }
            debug!(late_ms = -error_ns / 1_000_000, "опоздание, перепрыгиваем");
            self.cursor = Some(due);
            return Some(Vec::new());
        }

        // Старое уже не сыграть. Ноль не должен зациклить курсор.
        let frames_per_packet = format.frames_per_packet().max(1) as i64;
        let cursor = self.cursor.unwrap_or(due);
        while let Some((&ts, _)) = s.packets.iter().next() {
            if ts + frames_per_packet > cursor {
                break;
            }
            s.packets.remove(&ts);
            s.played_through = Some(ts);
        }
        if s.played_through.is_none_or(|played| played < cursor) {
            s.played_through = Some(cursor - 1);
        }

        let mut out = match s.packets.range(..=cursor).next_back() {
            Some((&ts, p)) if ts + frames_per_packet > cursor => {
                let ssrc = p.ssrc;
                let payload = std::mem::take(&mut s.packets.get_mut(&ts)?.payload);
                s.packets.remove(&ts);
                s.played_through = Some(ts);
                let pcm = self.decode(format, ssrc, &payload, s.aac_config.as_deref());
                let skip = ((cursor - ts) as usize * CHANNELS).min(pcm.len());
                pcm[skip..].to_vec()
            }
            _ => {
                // Дыра в потоке: тишина до следующего пакета.
                let gap = s
                    .packets
                    .range(cursor..)
                    .next()
                    .map_or(CHUNK as i64, |(&ts, _)| ts - cursor);
                vec![0; gap.clamp(1, CHUNK as i64) as usize * CHANNELS]
            }
        };
        let frames = (out.len() / CHANNELS) as i64;
        self.cursor = Some(cursor + frames);

        if error > NUDGE_FRAMES && out.len() >= CHANNELS {
            // Спешим: повторяем последний кадр, чтобы потянуть время.
            let last = out[out.len() - CHANNELS..].to_vec();
            out.extend_from_slice(&last);
        } else if error < -NUDGE_FRAMES && out.len() > CHANNELS {
            // Опаздываем: выбрасываем кадр.
            out.truncate(out.len() - CHANNELS);
        }
        Some(out)
    }

    /// Множитель для сэмплов: единица, если громкость взял на себя вывод.
    fn gain(&mut self, db: f32) -> i32 {
        let hardware = match self.applied_volume {
            Some((applied, hw)) if applied == db => hw,
            _ => {
                let hw = self.sink.as_mut().is_some_and(|s| s.set_volume(db));
                self.applied_volume = Some((db, hw));
                hw
            }
        };
        if hardware { 32768 } else { audio::gain_q15(db) }
    }

    fn ensure_sink(&mut self, rate: u32) -> Option<()> {
        if self.sink.as_ref().is_some_and(|s| s.sample_rate() == rate) {
            let retry = self
                .retry_at
                .is_some_and(|at| at.elapsed() >= Duration::from_secs(5));
            if !retry {
                return Some(());
            }
        }
        self.sink = None;
        let opened = match &self.cfg.sink {
            Some(factory) => factory.open(rate, self.cfg.output_latency),
            None => audio::open(&self.cfg.device, rate, self.cfg.output_latency),
        };
        self.applied_volume = None;
        match opened {
            Ok(sink) => {
                info!(device = %self.cfg.device, rate, "вывод звука открыт");
                self.sink = Some(sink);
                self.retry_at = None;
                Some(())
            }
            Err(e) => {
                warn!(device = %self.cfg.device, "вывод звука: {e}, играю в никуда");
                self.sink = Some(Box::new(audio::Null::new(rate)));
                self.retry_at = Some(Instant::now());
                Some(())
            }
        }
    }

    fn decode(
        &mut self,
        format: Format,
        ssrc: u32,
        payload: &[u8],
        aac_config: Option<&[u8]>,
    ) -> Vec<i16> {
        let frames = format.frames_per_packet().max(1) as usize;
        if self.decoder.as_ref().is_none_or(|(s, _)| *s != ssrc) {
            if self.decoder_failed == Some(ssrc) {
                // Декодер для этого потока уже не открылся: не повторяем
                // попытку и не пишем в лог на каждом пакете.
                self.pcm.resize(frames * CHANNELS, 0);
                return std::mem::take(&mut self.pcm);
            }
            self.decoder = match Decoder::new_with_config(format, aac_config) {
                Ok(d) => {
                    info!(?format, "декодер");
                    self.decoder_failed = None;
                    Some((ssrc, d))
                }
                Err(e) => {
                    warn!(?format, "декодер не открыт: {e}");
                    self.decoder_failed = Some(ssrc);
                    None
                }
            };
        }
        self.pcm.clear();
        if let Some((_, d)) = &mut self.decoder
            && let Err(e) = d.decode(payload, &mut self.pcm)
        {
            debug!("{e}");
            self.pcm.clear();
        }
        if self.pcm.is_empty() {
            self.pcm.resize(frames * CHANNELS, 0);
        }
        std::mem::take(&mut self.pcm)
    }
}

#[cfg(test)]
mod s13_tests {
    use super::*;

    fn playout() -> Playout {
        Playout::start(
            Config {
                device: "null".into(),
                ..Default::default()
            },
            Arc::new(clock::NoTime),
            None,
        )
    }

    #[test]
    fn duplicate_packet_keeps_the_first_payload() {
        let p = playout();
        p.push(1000, 0x1600_0000, vec![1, 2, 3]);
        p.push(1000, 0x1600_0000, vec![9, 9, 9]);
        assert_eq!(p.buffered_packets(), 1);
        let s = p.lock();
        let packet = s.packets.values().next().unwrap();
        assert_eq!(packet.payload, [1, 2, 3]);
    }

    #[test]
    fn reordered_packets_are_stored_in_timestamp_order() {
        let p = playout();
        for ts in [3000u32, 1000, 2000] {
            p.push(ts, 0x1600_0000, vec![ts as u8]);
        }
        let s = p.lock();
        let order: Vec<i64> = s.packets.keys().copied().collect();
        assert_eq!(order, [1000, 2000, 3000]);
        drop(s);
        assert_eq!(p.buffered_packets(), 3);
    }

    #[test]
    fn late_packet_after_playhead_is_not_requeued() {
        let p = playout();
        p.lock().played_through = Some(2000);
        p.push(1000, 0x1600_0000, vec![1]);
        p.push(2000, 0x1600_0000, vec![2]);
        assert_eq!(p.buffered_packets(), 0);
        p.push(2001, 0x1600_0000, vec![3]);
        assert_eq!(p.buffered_packets(), 1);
    }

    #[test]
    fn classic_flush_keeps_boundary_and_rejects_delayed_earlier_packets() {
        let p = playout();
        for ts in [1000, 2000, 3000] {
            p.push(ts, 0x1600_0000, vec![1]);
        }
        p.flush_classic(2000);
        p.push(1000, 0x1600_0000, vec![2]);
        let state = p.lock();
        assert_eq!(
            state.packets.keys().copied().collect::<Vec<_>>(),
            vec![2000, 3000]
        );
        assert_eq!(state.played_through, Some(1999));
    }

    #[test]
    fn classic_flush_boundary_unwraps_across_rtp_rollover() {
        let p = playout();
        for ts in [u32::MAX - 10, 5, 20] {
            p.push(ts, 0x1600_0000, vec![1]);
        }
        p.flush_classic(5);
        p.push(u32::MAX - 10, 0x1600_0000, vec![2]);
        let state = p.lock();
        assert_eq!(
            state.packets.keys().copied().collect::<Vec<_>>(),
            vec![u32::MAX as i64 + 6, u32::MAX as i64 + 21]
        );
    }

    #[test]
    fn queue_stays_bounded_when_sender_runs_ahead() {
        let p = playout();
        for ts in 0..(MAX_BUFFERED_PACKETS as u32 + 16) {
            p.push(ts * 1024, 0x1600_0000, vec![1]);
        }
        assert_eq!(p.buffered_packets(), MAX_BUFFERED_PACKETS);
        let s = p.lock();
        let first = *s.packets.keys().next().unwrap();
        assert!(first > 0, "старые пакеты должны быть выброшены");
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use clock::NoTime;
    use codec::Codec;

    fn playout(format: Format) -> Playout {
        Playout::start(
            Config {
                device: "null".into(),
                ..Default::default()
            },
            Arc::new(NoTime),
            Some(format),
        )
    }

    /// Частота 0 из испорченного SETUP раньше делила на ноль при втором
    /// якоре и убивала поток вывода; теперь пересчёт не падает.
    #[test]
    fn zero_sample_rate_does_not_panic_on_repeated_anchors() {
        let playout = playout(Format {
            codec: Codec::Pcm {
                frames_per_packet: 352,
            },
            sample_rate: 0,
            channels: 2,
        });
        for rtp in [0u32, 352, 704] {
            playout.set_anchor(Anchor {
                rtp,
                network_ns: rtp as u64 * 1_000_000,
                timeline: 7,
                playing: true,
            });
        }
        playout.stop();
    }

    /// Ложной смены эпохи нет: джиттер часов и согласованный якорь вывод не
    /// перезапускают, а пауза, скачок шкалы и перемотка — перезапускают.
    #[test]
    fn only_real_discontinuities_start_a_new_epoch() {
        let p = playout(Format {
            codec: Codec::Pcm {
                frames_per_packet: 1024,
            },
            sample_rate: 44_100,
            channels: 2,
        });
        let anchor = |rtp: u32, network_ns: u64, playing: bool| Anchor {
            rtp,
            network_ns,
            timeline: 4,
            playing,
        };
        p.set_anchor(anchor(0, 1_000_000_000, true));
        let start = p.lock().epoch;
        p.set_anchor(anchor(0, 1_020_000_000, true));
        assert_eq!(p.lock().epoch, start, "джиттер сети сменил эпоху");
        p.set_anchor(anchor(44_100, 2_000_000_000, true));
        assert_eq!(p.lock().epoch, start, "согласованный якорь сменил эпоху");
        p.set_anchor(anchor(44_100, 2_000_000_000, false));
        assert_eq!(p.lock().epoch, start + 1, "пауза не сменила эпоху");
        p.set_anchor(anchor(88_200, 5_000_000_000, false));
        assert_eq!(p.lock().epoch, start + 2, "скачок шкалы не сменил эпоху");
        p.flush(None, 88_200);
        assert_eq!(p.lock().epoch, start + 3, "перемотка не сменила эпоху");
        p.stop();
    }

    /// Сдвиг мультирума применяется только в сессии с другими приёмниками.
    #[test]
    fn group_offset_is_applied_only_when_grouped() {
        let cfg = Config {
            latency_offset_ns: 0,
            group_latency_offset_ns: Some(40_000_000),
            ..Config::default()
        };
        let playout = Playout::start(cfg, Arc::new(clock::NoTime), None);
        assert_eq!(playout.lock().latency_offset_ns, 0);
        playout.set_grouped(true);
        assert_eq!(playout.lock().latency_offset_ns, 40_000_000);
        playout.set_grouped(false);
        assert_eq!(playout.lock().latency_offset_ns, 0);
        playout.stop();
    }

    /// Нулевой `frames_per_packet` не должен зацикливать очередь.
    #[test]
    fn zero_frames_per_packet_still_stops() {
        let playout = playout(Format {
            codec: Codec::Pcm {
                frames_per_packet: 0,
            },
            sample_rate: 44_100,
            channels: 2,
        });
        playout.push(0, 0x1600_0000, vec![0; 4096]);
        playout.play_from(0);
        playout.stop();
        assert!(playout.buffered_packets() <= 1);
    }
}
