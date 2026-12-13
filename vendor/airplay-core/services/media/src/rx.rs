//! Медиачасть RTSP-сессии AirPlay 2: FairPlay, SETUP потоков, якорь
//! времени, перемотка, громкость, канал событий.
//!
//! Последовательность — по shairplay-rust и shairport-sync: первый SETUP
//! без `streams` (часы и канал событий), затем SETUP потока, RECORD и
//! SETRATEANCHORTIME, когда пора играть.

pub use audio_stream;
#[cfg(feature = "mirroring")]
pub use mirror;

use std::collections::HashMap;
use std::net::{IpAddr, SocketAddr};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use audio_stream::{Stream, StreamKey};
use clock::{Anchor, TimeSource};
use codec::{Codec, Format};
use crypto::Channel;
use crypto::kdf::ControlKeys;
use fairplay::FairPlay;
use plist::{Dictionary, Value};
use rtsp::{Request, Response};
use timesync::TimeSync;
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::task::JoinHandle;
use tracing::{debug, info, warn};

use crate::control::{self, BPLIST, Command, MrpService, OCTETS, Remote};
use crate::events::{Events, Metadata, NoEvents, Progress};
#[cfg(feature = "hls")]
use crate::hls::{Action, ExternalPlayback, Fcup, HlsOptions};
use crate::raop::Raop;

/// Пришедшее в канал событий сообщение: запрос отправителя или ответ на нашу
/// команду. Обе формы — тот же RTSP, который разбирает управляющее соединение.
enum EventMessage {
    Request(Request),
    Response(Response),
}

/// Сколько байт отправитель может прислать вперёд в буферизованном потоке:
/// 1 МиБ — около 30 с AAC 256 кбит/с.
const AUDIO_BUFFER_SIZE: u64 = 1 << 20;

#[cfg(feature = "mirroring")]
fn video_stream_id(s: &Dictionary, authenticated: bool) -> Result<u64, String> {
    let id = s.get("streamConnectionID").and_then(|v| {
        v.as_unsigned_integer()
            .or(v.as_signed_integer().map(|i| i as u64))
    });
    if authenticated {
        id.ok_or_else(|| "authenticated video requires an integer streamConnectionID".into())
    } else {
        Ok(id.unwrap_or(0))
    }
}

/// Группа сессии отправителя: `gid` в Bonjour, `/info` и карточке.
///
/// Медиачасть только сообщает о начале и конце сессии; кто обновляет
/// объявление и карточку, решает хозяин сессии.
pub trait SessionGroup: Send + Sync {
    fn set_group(&self, owner: u64, group: Option<String>);
}

/// Что известно о сессии отправителя по её `sessionUUID`.
#[derive(Debug, Clone, Copy)]
struct Claimed {
    owner: u64,
    peer: IpAddr,
    /// `isScreenMirroringSession`, если отправитель его прислал.
    screen_mirroring: Option<bool>,
}

/// Чем закончилась заявка соединения на `sessionUUID`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Claim {
    /// UUID был свободен: запись теперь принадлежит этому соединению.
    Owner,
    /// UUID уже занят тем же отправителем: это одна сессия.
    Attached(u64),
    /// UUID занят другим адресом: чужую сессию не переиспользуем.
    Foreign(u64),
}

/// Связь соединений одной сессии отправителя по `sessionUUID`.
///
/// Отправитель вправе открыть потоки отдельным TCP-соединением, и тогда
/// единственный ключ, который у него есть, — `sessionUUID`. Запись живёт
/// столько же, сколько приёмник, а снимает её только создавшее соединение.
#[derive(Default)]
pub struct SessionRegistry {
    inner: Mutex<HashMap<String, Claimed>>,
}

impl SessionRegistry {
    fn claim(&self, uuid: &str, owner: u64, peer: IpAddr, screen_mirroring: Option<bool>) -> Claim {
        let mut inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        match inner.get_mut(uuid) {
            Some(claimed) if claimed.peer == peer => {
                // Назначение объявляет любое соединение сессии; первое
                // присланное значение и остаётся за сессией.
                if claimed.screen_mirroring.is_none() {
                    claimed.screen_mirroring = screen_mirroring;
                }
                Claim::Attached(claimed.owner)
            }
            Some(claimed) => Claim::Foreign(claimed.owner),
            None => {
                inner.insert(
                    uuid.to_owned(),
                    Claimed {
                        owner,
                        peer,
                        screen_mirroring,
                    },
                );
                Claim::Owner
            }
        }
    }

    fn release(&self, uuid: &str, owner: u64) {
        let mut inner = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        if inner
            .get(uuid)
            .is_some_and(|claimed| claimed.owner == owner)
        {
            inner.remove(uuid);
        }
    }

    fn screen_mirroring(&self, uuid: &str) -> Option<bool> {
        self.inner
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .get(uuid)
            .and_then(|claimed| claimed.screen_mirroring)
    }

    /// Сколько сессий связано сейчас.
    pub fn len(&self) -> usize {
        self.inner.lock().unwrap_or_else(|e| e.into_inner()).len()
    }

    /// Нет ли связанных сессий.
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }
}

/// Что медиачасти нужно от сессии: звук, вывод и пульт.
pub struct MediaContext {
    pub player: Arc<Player>,
    /// Куда отдавать видео зеркалирования.
    #[cfg(feature = "mirroring")]
    pub mirror: Option<mirror::VideoSinkFactory>,
    /// URL-cast output; only configured by hosts with a video renderer.
    #[cfg(feature = "hls")]
    pub hls: Option<HlsOptions>,
    /// FCUP playlists shared by every connection of the receiver.
    #[cfg(feature = "hls")]
    pub fcup: Option<Arc<Fcup>>,
    /// Команды отправителю через канал событий.
    pub remote: Remote,
    /// Кто разбирает канал потока 130; `None` — только регистрация.
    pub mrp: Option<MrpService>,
    /// `ID` нашего PTP-участника в ответе SETUP.
    pub pairing_id: String,
    /// Сессия отправителя началась или закончилась.
    pub session_group: Arc<dyn SessionGroup>,
}

/// Что делать, когда звук уже занят другим отправителем.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub enum Ownership {
    /// Новый отправитель останавливает прежний поток (по умолчанию).
    #[default]
    Takeover,
    /// Пока играет один отправитель, второй получает отказ.
    Reject,
}

/// Звук играет один отправитель: по политике [`Player::ownership`] новый
/// поток вытесняет прежний или отклоняется.
pub struct Player {
    pub audio: audio_stream::Config,
    pub time: TimeSync,
    /// Шкала громкости: ползунок iPhone (-30..0 дБ) растягивается на
    /// столько дБ (как `volume_range_db` в shairport-sync).
    pub volume_range_db: f32,
    /// Громкость не применять к звуку, только сообщать в [`Events`]: её
    /// ведёт внешний микшер.
    pub apply_volume: bool,
    /// Политика для второго отправителя; см. [`Ownership`].
    pub ownership: Ownership,
    pub events: Arc<dyn Events>,
    active: Mutex<Option<(u64, Stream)>>,
    /// Громкость AirPlay, как прислал отправитель.
    volume_db: Mutex<f32>,
    next_id: AtomicU64,
    reported_owner: Arc<Mutex<Option<u64>>>,
    /// Сессии отправителя по `sessionUUID`, общие для всех соединений.
    sessions: SessionRegistry,
}

impl Player {
    pub fn new(audio: audio_stream::Config, time: TimeSync) -> Self {
        Self {
            audio,
            time,
            volume_range_db: 30.0,
            apply_volume: true,
            ownership: Ownership::Takeover,
            events: Arc::new(NoEvents),
            active: Mutex::new(None),
            volume_db: Mutex::new(0.0),
            next_id: AtomicU64::new(1),
            reported_owner: Arc::new(Mutex::new(None)),
            sessions: SessionRegistry::default(),
        }
    }

    /// Реестр сессий отправителя: один на весь приёмник.
    fn sessions(&self) -> &SessionRegistry {
        &self.sessions
    }

    /// Громкость AirPlay долей 0.0-1.0: внешний плеер владеет своим
    /// звуковым выходом, поэтому ему передаётся не дБ, а усиление.
    pub fn volume_unit(&self) -> f32 {
        let db = *self.volume_db.lock().unwrap_or_else(|e| e.into_inner());
        if db <= -100.0 {
            0.0
        } else {
            10f32.powf(db.clamp(-30.0, 0.0) / 20.0)
        }
    }

    /// Громкость AirPlay в усиление вывода, дБ.
    fn output_db(&self, airplay_db: f32) -> f32 {
        if !self.apply_volume {
            0.0
        } else if airplay_db <= -100.0 {
            -144.0
        } else {
            airplay_db.clamp(-30.0, 0.0) * self.volume_range_db / 30.0
        }
    }

    fn lock(&self) -> std::sync::MutexGuard<'_, Option<(u64, Stream)>> {
        self.active.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn time_source(&self) -> Arc<dyn TimeSource> {
        Arc::new(self.time.clone())
    }

    /// Может ли этот владелец получить звук при текущей политике.
    fn available(&self, owner: u64) -> bool {
        self.ownership == Ownership::Takeover
            || self.lock().as_ref().is_none_or(|(id, _)| *id == owner)
    }

    /// Ставит поток владельцу. `false` — политика [`Ownership::Reject`]
    /// отказала: поток не занял плеер и освобождён.
    fn replace(&self, owner: u64, mut stream: Stream) -> bool {
        let mut active = self.lock();
        if self.ownership == Ownership::Reject
            && active.as_ref().is_some_and(|(id, _)| *id != owner)
        {
            warn!(owner, "второй отправитель отклонён политикой владения");
            return false;
        }
        stream
            .playout()
            .set_volume(self.output_db(*self.volume_db.lock().unwrap_or_else(|e| e.into_inner())));
        let events = self.events.clone();
        let reported = self.reported_owner.clone();
        {
            let mut current = reported.lock().unwrap_or_else(|e| e.into_inner());
            if current.is_some_and(|id| id != owner) {
                *current = None;
            }
        }
        stream.on_realtime_started(move || {
            if *reported.lock().unwrap_or_else(|e| e.into_inner()) != Some(owner) {
                events.playing(true);
            }
        });
        if let Some((old, _)) = active.replace((owner, stream))
            && old != owner
        {
            info!("новый отправитель, прежний поток остановлен");
        }
        true
    }

    fn with<R>(&self, owner: u64, f: impl FnOnce(&Stream) -> R) -> Option<R> {
        match &*self.lock() {
            Some((id, stream)) if *id == owner => Some(f(stream)),
            _ => None,
        }
    }

    fn release(&self, owner: u64) {
        let mut active = self.lock();
        if active.as_ref().is_some_and(|(id, _)| *id == owner) {
            let realtime = active
                .as_ref()
                .is_some_and(|(_, stream)| stream.kind == audio_stream::StreamKind::Realtime);
            *active = None;
            drop(active);
            if realtime
                && *self
                    .reported_owner
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    != Some(owner)
            {
                self.events.playing(false);
            }
        }
    }

    fn report_state(&self, owner: u64, playing: bool) {
        *self
            .reported_owner
            .lock()
            .unwrap_or_else(|e| e.into_inner()) = Some(owner);
        self.events.playing(playing);
    }

    fn forget_reported_state(&self, owner: u64) {
        let mut reported = self
            .reported_owner
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        if *reported == Some(owner) {
            *reported = None;
            drop(reported);
            self.events.playing(false);
        }
    }

    fn set_volume(&self, owner: u64, db: f32) {
        *self.volume_db.lock().unwrap_or_else(|e| e.into_inner()) = db;
        let out = self.output_db(db);
        self.with(owner, |s| s.playout().set_volume(out));
    }

    #[doc(hidden)]
    pub fn active_packets(&self) -> Option<usize> {
        self.lock()
            .as_ref()
            .map(|(_, s)| s.playout().buffered_packets())
    }
}

pub struct Media {
    player: Arc<Player>,
    id: u64,
    /// Наш адрес в этом соединении: его отдаём как адрес PTP.
    local: IpAddr,
    /// Общий секрет сопряжения, из него — ключи канала событий.
    shared: Option<Vec<u8>>,
    fairplay: FairPlay,
    events: Option<JoinHandle<()>>,
    anchor: Option<Anchor>,
    /// Адрес отправителя: туда шлём запросы времени NTP.
    remote: IpAddr,
    /// Куда отдавать видео; `None` — зеркалирование выключено.
    #[cfg(feature = "mirroring")]
    mirror: Option<mirror::VideoSinkFactory>,
    /// Ключ AES из FairPlay `ekey` и IV `eiv` (зеркалирование).
    #[cfg(feature = "mirroring")]
    aes_key: Option<[u8; 16]>,
    #[cfg(feature = "mirroring")]
    eiv: Option<[u8; 16]>,
    /// Часы отправителя по NTP (зеркалирование или realtime audio).
    ntp: Option<timesync::ntp::NtpClock>,
    /// Общий секрет legacy pair-verify: подмешивается в ключ видео.
    #[cfg(feature = "mirroring")]
    legacy_shared: Option<[u8; 32]>,
    /// Часы NTP, видеопоток и заглушка звука зеркалирования.
    tasks: Vec<JoinHandle<()>>,
    /// Команды отправителю идут через канал событий этого соединения.
    control: Remote,
    /// Соединение только для пульта (`isRemoteControlOnly`): звука в нём
    /// нет, команды через него не шлём.
    rc_only: bool,
    /// Куда пересылать канал MRP (поток 130).
    mrp_service: Option<MrpService>,
    mrp: Option<JoinHandle<()>>,
    /// Сессия отправителя: `gid` в объявлении и карточке.
    group: Arc<dyn SessionGroup>,
    pending_group: Option<String>,
    /// `ID` нашего PTP-участника в ответе SETUP.
    pairing_id: String,
    /// Адреса отправителя из `timingPeerInfo`.
    sender_addrs: Vec<IpAddr>,
    /// В сессии есть другие приёмники (мультирум).
    grouped: bool,
    /// `sessionUUID` из SETUP: связывает соединения одной сессии.
    session_uuid: Option<String>,
    /// Это соединение создало запись `sessionUUID` и снимает её в `Drop`.
    owns_session_uuid: bool,
    /// `isScreenMirroringSession`: назначение объявил отправитель.
    declared_screen_mirroring: Option<bool>,
    /// Назначение, выведенное из типов потоков этого соединения.
    inferred_screen_mirroring: Option<bool>,
    /// Был ли принят видеопоток: в `RECORD` видно, что отправитель начал
    /// играть уже с картиной, а не до неё.
    video_started: bool,
    #[cfg(feature = "hls")]
    hls: Option<HlsOptions>,
    #[cfg(feature = "hls")]
    fcup: Option<Arc<Fcup>>,
    #[cfg(feature = "hls")]
    hls_playback: Option<Arc<hls::Playback>>,
    /// External ffplay/GStreamer playback, when configured.
    #[cfg(feature = "hls")]
    hls_external: Option<ExternalPlayback>,
    /// The FairPlay refusal card. It is not playback: the sender tears the
    /// session down right after the 415, and that teardown must not close the
    /// card, so it lives outside `hls_external` and dismisses itself.
    #[cfg(feature = "hls")]
    hls_notice: Option<ExternalPlayback>,
    /// Playlist and start position waiting for `/rate` in the AirPlay 2 flow.
    #[cfg(feature = "hls")]
    pending_hls: Option<(hls::Url, Duration)>,
    #[cfg(feature = "hls")]
    cast_v2: bool,
    #[cfg(feature = "hls")]
    hls_v2_setup: bool,
    #[cfg(feature = "hls")]
    hls_v2_recorded: bool,
    /// Текущая скорость HLS: 1.0 играет, 0.0 пауза. Идёт в `/playback-info`.
    #[cfg(feature = "hls")]
    hls_rate: f64,
    /// Classic AirPlay 1: формат из ANNOUNCE и UDP-порты SETUP.
    raop: Raop,
    now_playing_duration: Mutex<Option<Duration>>,
}

impl Media {
    pub fn new(ctx: &MediaContext, local: IpAddr, remote: IpAddr) -> Self {
        Self {
            player: ctx.player.clone(),
            id: ctx.player.next_id.fetch_add(1, Ordering::Relaxed),
            local: local.to_canonical(),
            shared: None,
            fairplay: FairPlay::new(),
            events: None,
            anchor: None,
            remote: remote.to_canonical(),
            #[cfg(feature = "mirroring")]
            mirror: ctx.mirror.clone(),
            #[cfg(feature = "mirroring")]
            aes_key: None,
            #[cfg(feature = "mirroring")]
            eiv: None,
            ntp: None,
            #[cfg(feature = "mirroring")]
            legacy_shared: None,
            tasks: Vec::new(),
            control: ctx.remote.clone(),
            rc_only: false,
            mrp_service: ctx.mrp.clone(),
            mrp: None,
            group: ctx.session_group.clone(),
            pending_group: None,
            pairing_id: ctx.pairing_id.clone(),
            sender_addrs: vec![remote.to_canonical()],
            grouped: false,
            session_uuid: None,
            owns_session_uuid: false,
            declared_screen_mirroring: None,
            inferred_screen_mirroring: None,
            video_started: false,
            #[cfg(feature = "hls")]
            hls: ctx.hls.clone(),
            #[cfg(feature = "hls")]
            fcup: ctx.fcup.clone(),
            #[cfg(feature = "hls")]
            hls_playback: None,
            #[cfg(feature = "hls")]
            hls_external: None,
            #[cfg(feature = "hls")]
            hls_notice: None,
            #[cfg(feature = "hls")]
            pending_hls: None,
            #[cfg(feature = "hls")]
            cast_v2: false,
            #[cfg(feature = "hls")]
            hls_v2_setup: false,
            #[cfg(feature = "hls")]
            hls_v2_recorded: false,
            #[cfg(feature = "hls")]
            hls_rate: 0.0,
            raop: Raop::default(),
            now_playing_duration: Mutex::new(None),
        }
    }

    #[cfg(feature = "mirroring")]
    pub fn set_legacy_shared(&mut self, shared: [u8; 32]) {
        self.legacy_shared = Some(shared);
    }

    pub fn set_shared(&mut self, shared: Vec<u8>) {
        // Only the fact that the pairing secret arrived matters here; the value
        // itself is never logged.
        info!("HAP: общий секрет установлен (сопряжение есть)");
        self.shared = Some(shared);
    }

    /// `sessionUUID` сессии, если отправитель его прислал.
    pub fn session_uuid(&self) -> Option<&str> {
        self.session_uuid.as_deref()
    }

    /// Назначение сессии: объявленное `isScreenMirroringSession`, затем
    /// значение с соединения, открывшего сессию, затем вывод из типов
    /// потоков. `None` — отправитель не сказал, а потоков ещё не было.
    pub fn is_screen_mirroring(&self) -> Option<bool> {
        self.declared_screen_mirroring
            .or_else(|| {
                self.session_uuid
                    .as_deref()
                    .and_then(|uuid| self.player.sessions().screen_mirroring(uuid))
            })
            .or(self.inferred_screen_mirroring)
    }

    /// Связывает соединение с сессией по `sessionUUID`.
    ///
    /// Один UUID с того же адреса — это одна сессия: присоединившееся
    /// соединение получает `id` владельца, чтобы звук не считался вторым
    /// отправителем. Чужой адрес с тем же UUID сессию не переиспользует.
    fn bind_session(&mut self, uuid: Option<&str>, declared: Option<bool>) {
        if let Some(declared) = declared {
            self.declared_screen_mirroring = Some(declared);
        }
        if self.session_uuid.is_some() {
            return;
        }
        let Some(uuid) = uuid.filter(|uuid| !uuid.is_empty()) else {
            return;
        };
        // Отправители присылают UUID и в верхнем, и в нижнем регистре.
        let uuid = uuid.to_ascii_uppercase();
        match self
            .player
            .sessions()
            .claim(&uuid, self.id, self.remote, declared)
        {
            Claim::Owner => self.owns_session_uuid = true,
            Claim::Attached(owner) => {
                debug!(session_uuid = %uuid, owner, "SETUP присоединён к сессии");
                self.id = owner;
            }
            Claim::Foreign(owner) => {
                warn!(
                    session_uuid = %uuid,
                    owner,
                    peer = %self.remote,
                    "sessionUUID занят другим отправителем"
                );
                return;
            }
        }
        self.session_uuid = Some(uuid);
    }

    /// Запрос медиачасти; `None` — не наш.
    ///
    /// Every request and the status it was answered with are logged once, in
    /// one line, with the subscriber's timestamp. A session is then readable as
    /// a sequence of what the sender asked for and what it got, which is the
    /// only way to line up a person's actions with `SETUP`, `RECORD` and the
    /// end of the stream instead of inferring the order afterwards.
    pub fn handle(&mut self, req: &Request) -> Option<Response> {
        let answered = self.dispatch(req);
        if let Some(response) = answered.as_ref() {
            info!(
                method = %req.method,
                path = %req.path(),
                cseq = req.headers.get("cseq").unwrap_or(""),
                status = response.status,
                body = req.body.len(),
                reply = response.body.len(),
                "RTSP"
            );
        }
        answered
    }

    fn dispatch(&mut self, req: &Request) -> Option<Response> {
        let ok = || Response::to(req, 200);
        Some(match (req.method.as_str(), req.path()) {
            ("POST", "/fp-setup") => {
                if req.body.len() >= 16 {
                    info!(
                        version = req.body[4],
                        mode = req.body[14],
                        len = req.body.len(),
                        "fp-setup"
                    );
                }
                match self.fairplay.handle(&req.body) {
                    Ok(body) => ok().with_body(OCTETS, body),
                    Err(e) => {
                        warn!("fp-setup: {e}");
                        Response::to(req, 400)
                    }
                }
            }
            ("POST", "/fp-setup2") => {
                // FairPlay Streaming v2 is a refusal, not a fake
                // handshake: 421 tells the client this variant is not
                // handled and it continues with unprotected HLS. 501
                // made the iPhone tear the whole connection down.
                let mut resp = Response::to(req, 421);
                resp.headers
                    .insert("Content-Type", "application/x-apple-binary-plist");
                resp
            }
            ("ANNOUNCE", _) => self.raop.announce(req),
            ("SETUP", _) => {
                crate::wire::state("core", Some(self.id), "idle", "setup", "SETUP");
                #[cfg(feature = "hls")]
                {
                    self.cast_v2 = true;
                    // SETUP уже был: видео-ветка не должна требовать именно
                    // NTP-порт. iPhone 550.10 присылает SETUP с PTP, и старый
                    // гейт `hls_v2_setup` оставался false, отдавая 409 на /play.
                    self.hls_v2_setup = true;
                }
                self.setup(req)
            }
            ("RECORD", _) => {
                // The moment the sender says "play": the picture before this
                // point is a still, and anything that only starts moving later
                // is not the receiver's start-up.
                info!(
                    mirror = self.is_screen_mirroring(),
                    event_port = self.events.is_some(),
                    video = self.video_started,
                    "RECORD"
                );
                crate::wire::state("core", Some(self.id), "setup", "recorded", "RECORD");
                #[cfg(feature = "hls")]
                {
                    self.hls_v2_recorded = true;
                }
                let mut resp = ok();
                resp.headers.insert("Audio-Latency", "0");
                resp
            }
            ("SETRATEANCHORTIME", _) => {
                self.set_anchor(req);
                ok()
            }
            ("FLUSHBUFFERED", _) => {
                self.flush(req);
                ok()
            }
            ("FLUSH", _) => {
                let boundary = req.headers.get("RTP-Info").and_then(classic_flush_boundary);
                self.player.with(self.id, |s| match boundary {
                    Some(timestamp) => s.playout().flush_classic(timestamp),
                    None => s.playout().clear(),
                });
                debug!(?boundary, "FLUSH AirPlay 1");
                ok()
            }
            ("SETPEERS", _) | ("SETPEERSX", _) => {
                let peers = parse_peers(&req.body);
                let grouped = other_receivers(&req.body, &self.sender_addrs) > 0;
                crate::wire::emit(
                    "core",
                    "media.group",
                    Some(self.id),
                    &[
                        ("peers", crate::wire::Val::U64(peers.len() as u64)),
                        ("grouped", crate::wire::Val::Bool(grouped)),
                    ],
                );
                self.grouped = grouped;
                self.player
                    .with(self.id, |s| s.playout().set_grouped(grouped));
                self.player.time.set_session_peers(self.id.into(), peers);
                ok()
            }
            ("SET_PARAMETER", _) => {
                self.set_parameter(req);
                ok()
            }
            ("GET_PARAMETER", _) => {
                let db = *self
                    .player
                    .volume_db
                    .lock()
                    .unwrap_or_else(|e| e.into_inner());
                let body = if String::from_utf8_lossy(&req.body).contains("volume") {
                    format!("volume: {db:.6}\r\n").into_bytes()
                } else {
                    Vec::new()
                };
                ok().with_body("text/parameters", body)
            }
            ("TEARDOWN", _) => {
                #[cfg(feature = "hls")]
                self.stop_hls();
                #[cfg(feature = "hls")]
                if let Some(fcup) = &self.fcup {
                    fcup.stop();
                }
                let streams_only = plist_dict(&req.body).is_some_and(|d| d.contains_key("streams"));
                self.raop.reset();
                self.player.release(self.id);
                if self.anchor.take().is_some_and(|a| a.playing) {
                    self.player.events.playing(false);
                }
                if !streams_only {
                    self.player.time.release_session_peers(self.id.into());
                    self.player.forget_reported_state(self.id);
                    if let Some(events) = self.events.take() {
                        events.abort();
                    }
                    // Как shairport на станции: канал MRP живёт до конца
                    // RTSP-соединения или до нового SETUP с wantsDedicatedSocket,
                    // TEARDOWN его не закрывает.
                    self.stop_tasks();
                    if !self.rc_only {
                        self.group.set_group(self.id, None);
                    }
                }
                info!("TEARDOWN");
                crate::wire::state(
                    "core",
                    Some(self.id),
                    "open",
                    "closed",
                    if streams_only {
                        "TEARDOWN streams"
                    } else {
                        "TEARDOWN"
                    },
                );
                ok()
            }
            ("POST", "/command") => self.sender_command(req),
            #[cfg(feature = "hls")]
            ("POST", "/play") => self.hls_play(req),
            #[cfg(feature = "hls")]
            ("POST", "/action") => self.hls_action(req),
            #[cfg(feature = "hls")]
            ("POST", "/rate") => self.hls_rate(req),
            #[cfg(feature = "hls")]
            ("POST", "/stop") => {
                self.stop_hls();
                #[cfg(feature = "hls")]
                if let Some(fcup) = &self.fcup {
                    fcup.stop();
                }
                ok()
            }
            #[cfg(feature = "hls")]
            ("POST", "/scrub") => self.hls_scrub(req),
            #[cfg(feature = "hls")]
            ("GET", "/scrub") => self.hls_scrub_info(req),
            #[cfg(feature = "hls")]
            ("GET", path) if path.ends_with(".m3u8") => self.hls_playlist(req),
            #[cfg(feature = "hls")]
            ("GET", path) if path.starts_with("/seg/") => self.hls_segment(req),
            #[cfg(feature = "hls")]
            ("GET", "/playback-info") => self.playback_info(req),
            #[cfg(feature = "hls")]
            ("PUT", "/setProperty") => self.set_property(req),
            #[cfg(feature = "hls")]
            ("POST" | "GET", "/getProperty") => self.get_property(req),
            ("POST", "/feedback") | ("POST", "/audioMode") => ok(),
            _ => return None,
        })
    }

    #[cfg(feature = "hls")]
    fn hls_play(&mut self, req: &Request) -> Response {
        let Some(options) = self.hls.clone() else {
            return Response::to(req, 501);
        };
        let (location, start) = match parse_play_request(req) {
            Ok(play) => play,
            Err(status) => {
                debug!(
                    status,
                    content_type = req.headers.get("Content-Type").unwrap_or(""),
                    body_len = req.body.len(),
                    header_location = req.headers.get("Content-Location").is_some(),
                    "HLS /play отклонён"
                );
                return Response::to(req, status);
            }
        };
        let redacted = location.split('?').next().unwrap_or(&location);
        if location.starts_with("skd://") {
            warn!(
                location = redacted,
                "FairPlay DRM (skd://) is not supported"
            );
            return Response::to(req, 501);
        }
        info!(location = redacted, start, "HLS /play Content-Location");
        // YouTube exposes its playlist only through the reverse channel
        // and names it with an opaque scheme; Kinopoisk and browsers send
        // a direct http(s) URL that the player fetches itself.
        if !location.starts_with("http://") && !location.starts_with("https://") {
            return self.hls_fcup_play(req, location, start);
        }
        let scheme = location.split("://").next().unwrap_or("");
        let url = match hls::Url::parse(&location) {
            Ok(url) => url,
            Err(error) => {
                warn!(scheme, "HLS Content-Location: {error}");
                return Response::to(req, 415);
            }
        };
        debug!(scheme, start, "HLS /play");
        // UxPlay starts a video cast in /play; waiting for /rate left video
        // senders that never send it on a connection with no SETUP stuck.
        self.start_hls(req, options, url, Duration::from_secs_f64(start), false)
    }

    /// `POST /rate?value=RATE`: `1.0` starts a pending AirPlay 2 playback or
    /// resumes a paused one, `0.0` pauses. Other rates are not implemented and
    /// are refused instead of being reported as supported.
    /// `POST /play` with a sender-side HLS URL (`mlhls://...`): ask the
    /// reverse channel for the playlists and answer immediately.
    #[cfg(feature = "hls")]
    fn hls_fcup_play(&mut self, req: &Request, location: String, start: f64) -> Response {
        if !location.contains("/master.m3u8") {
            debug!(%location, "HLS /play: sender-side URL is not a master playlist");
            return Response::to(req, 415);
        }
        let Some(fcup) = self.fcup.clone() else {
            return Response::to(req, 501);
        };
        let Some(session_id) = req
            .headers
            .get("X-Apple-Session-ID")
            .map(str::trim)
            .filter(|id| !id.is_empty())
        else {
            warn!("HLS FCUP: /play без X-Apple-Session-ID");
            return Response::to(req, 400);
        };
        self.stop_hls();
        // A new item replaces the refusal card from the previous one.
        self.hls_notice = None;
        if !fcup.begin(&location, start, session_id) {
            return Response::to(req, 400);
        }
        // Open the TV window now, before the exchange: waiting for the
        // sender's playlists left the screen dark for a second or more. The
        // player shows the AirPlay mark and retries until `pump` serves the
        // master (`Action::Start`).
        if let Some(external) = self
            .hls
            .as_ref()
            .and_then(|options| options.external.clone())
        {
            match ExternalPlayback::spawn_waiting(
                external,
                &fcup.master_url(),
                Duration::from_secs_f64(start),
            ) {
                Ok(mut player) => {
                    player.set_volume(self.player.volume_unit());
                    self.hls_external = Some(player);
                }
                Err(error) => warn!("HLS external player: {error}"),
            }
        }
        let redacted = location.split('?').next().unwrap_or(&location);
        info!(
            location = redacted,
            start, "HLS FCUP: запрошен master playlist"
        );
        Response::to(req, 200)
    }

    /// `POST /action`: the sender's answer to an FCUP `POST /event`.
    #[cfg(feature = "hls")]
    fn hls_action(&mut self, req: &Request) -> Response {
        let Some(fcup) = self.fcup.clone() else {
            return Response::to(req, 501);
        };
        match fcup.action(&req.body) {
            Action::Sent | Action::Ignored => Response::to(req, 200),
            Action::Start { url, position } => {
                let Some(options) = self.hls.clone() else {
                    return Response::to(req, 501);
                };
                // The window was opened in `hls_fcup_play` and the player is
                // already retrying for this master; a second process would
                // close and reopen the picture. The refused DRM case still
                // goes through `start_hls` so it can show its notice.
                let drm = self.fcup.as_ref().is_some_and(|fcup| fcup.drm());
                if !drm && self.hls_external.is_some() {
                    debug!(url = %url, position, "HLS external playback (window ready)");
                    self.hls_rate = 1.0;
                    return Response::to(req, 200);
                }
                let url = match hls::Url::parse(&url) {
                    Ok(url) => url,
                    Err(error) => {
                        warn!("HLS FCUP: локальный master: {error}");
                        return Response::to(req, 500);
                    }
                };
                self.start_hls(req, options, url, Duration::from_secs_f64(position), true)
            }
            Action::Refused => {
                // Decided here, not at the end of the exchange: the sender
                // stops as soon as it sees the 415.
                warn!("HLS: FairPlay DRM is not supported; playback refused");
                if let Some(external) = self
                    .hls
                    .as_ref()
                    .and_then(|options| options.external.clone())
                {
                    self.stop_hls();
                    self.show_drm_notice(&external);
                }
                Response::to(req, 415)
            }
            Action::NoReverse => {
                warn!("HLS FCUP: обратный канал не открыт");
                Response::to(req, 503)
            }
            Action::Invalid => Response::to(req, 400),
        }
    }

    /// `GET /master.m3u8` and media playlists for the local HLS reader.
    #[cfg(feature = "hls")]
    fn hls_playlist(&self, req: &Request) -> Response {
        let path = req.path();
        // The master is stored as soon as the sender's answer arrives, while
        // the variant playlists it names are still being fetched over FCUP.
        // Answering before the exchange is complete ends the cast: a master
        // naming not-yet-fetched variants is a fatal "Invalid manifest" for
        // hlsdemux2 (YouTube casts died this way), and a 404 makes the
        // player tear its pipeline down and retry. Wait for the exchange in
        // the request instead of failing it.
        // The wait below polls the FCUP state, but it runs on the session
        // thread that also has to process `POST /action`. Holding that thread
        // for the whole budget starved a slow sender's answer: the player's
        // first request waited 10 s, the answer could not be handled, and the
        // next request waited another 10 s (Kinopoisk). An external player
        // retries a 404 by itself, so it must never block the exchange here.
        if path == "/master.m3u8" && self.hls_external.is_none() {
            // Wait for the FCUP exchange: a master naming a playlist that has
            // not arrived yet is fatal for hlsdemux2. The audio deadline is
            // pumped here as well, so a rendition the sender never answers
            // cannot hold the whole exchange.
            let budget = if path == "/master.m3u8" { 10 } else { 2 };
            let deadline = std::time::Instant::now() + Duration::from_secs(budget);
            while let Some(fcup) = self.fcup.as_ref() {
                fcup.expire_audio();
                // The master waits for the whole exchange; a media playlist
                // only for its own answer, so a race over the audio rendition
                // does not turn into a fatal 404 for the player.
                let waiting = if path == "/master.m3u8" {
                    fcup.pending()
                } else {
                    fcup.awaited(path)
                };
                if !waiting || std::time::Instant::now() >= deadline {
                    break;
                }
                std::thread::sleep(Duration::from_millis(20));
            }
        }
        // The master is served without the playlists that are still missing:
        // whatever is ready plays, and no variant can answer 404.
        let stored = self.fcup.as_ref().and_then(|fcup| {
            if path == "/master.m3u8" {
                fcup.ready_master()
            } else {
                fcup.playlist(path)
            }
        });
        match stored {
            Some(body) => {
                let body = if path == "/master.m3u8" {
                    // A master without any variant is immediately fatal for
                    // hlsdemux2 ("Could not determine type of stream"), while
                    // a 404 makes the waiting player retry and gives a slow
                    // sender time to answer. Never serve an empty master.
                    let text = String::from_utf8_lossy(&body).into_owned();
                    let variants = text.matches("#EXT-X-STREAM-INF:").count();
                    if variants == 0 {
                        tracing::warn!(target: "hls::playlist", path, "master has no variant yet");
                        return Response::to(req, 404);
                    }
                    let _ = std::fs::write(std::env::temp_dir().join("dexp-master.m3u8"), &body);
                    tracing::info!(target: "hls::playlist", path, variants, "master served");
                    body
                } else {
                    self.fcup
                        .as_ref()
                        .map(|fcup| fcup.prepare_playlist(&body))
                        .unwrap_or(body)
                };
                let body = String::from_utf8_lossy(&body)
                    .replace("http://localhost:", "http://127.0.0.1:")
                    .into_bytes();
                if path != "/master.m3u8" {
                    let _ = std::fs::write(std::env::temp_dir().join("dexp-media.m3u8"), &body);
                }
                tracing::info!(target: "hls::playlist", path, len = body.len(), "playlist served");
                Response::to(req, 200).with_body("application/x-mpegURL; charset=utf-8", body)
            }
            None => {
                tracing::warn!(target: "hls::playlist", path, "playlist missing");
                Response::to(req, 404)
            }
        }
    }

    #[cfg(feature = "hls")]
    fn hls_segment(&mut self, req: &Request) -> Response {
        let Some(url) = self.fcup.as_ref().and_then(|fcup| fcup.segment(req.path())) else {
            return Response::to(req, 404);
        };
        let mut response = Response::to(req, 302);
        response.headers.insert("Location", url);
        response
    }

    #[cfg(feature = "hls")]
    fn hls_rate(&mut self, req: &Request) -> Response {
        let rate = req
            .uri
            .split_once('?')
            .map(|(_, query)| query)
            .into_iter()
            .flat_map(|query| query.split('&'))
            .find_map(|item| item.strip_prefix("value="))
            .and_then(|value| value.parse::<f64>().ok());
        let Some(rate) = rate.filter(|rate| rate.is_finite()) else {
            return Response::to(req, 400);
        };
        if rate != 0.0 && rate != 1.0 {
            return Response::to(req, 501);
        }
        if self.fcup.as_ref().is_some_and(|fcup| fcup.pending()) {
            // The playlist exchange is still running: /rate only records
            // the intent, playback starts once all playlists arrived.
            self.hls_rate = rate;
            return Response::to(req, 200);
        }
        if rate == 0.0 {
            if self.pending_hls.is_some() {
                self.hls_rate = 0.0;
                return Response::to(req, 200);
            }
            if let Some(external) = self.hls_external.as_mut() {
                if external.finished() {
                    return Response::to(req, 409);
                }
                debug!("HLS external pause");
                external.pause();
                self.hls_rate = 0.0;
                return Response::to(req, 200);
            }
            let Some(playback) = self.hls_playback.as_ref() else {
                return Response::to(req, 409);
            };
            if playback.finished() {
                return Response::to(req, 409);
            }
            debug!("HLS pause");
            playback.pause();
            self.hls_rate = 0.0;
            return Response::to(req, 200);
        }
        if self.pending_hls.is_some() {
            let Some((url, position)) = self.pending_hls.take() else {
                return Response::to(req, 409);
            };
            let Some(options) = self.hls.clone() else {
                return Response::to(req, 501);
            };
            return self.start_hls(req, options, url, position, false);
        }
        if let Some(external) = self.hls_external.as_mut() {
            if external.finished() {
                return Response::to(req, 409);
            }
            debug!("HLS external resume");
            external.resume();
            self.hls_rate = 1.0;
            return Response::to(req, 200);
        }
        let Some(playback) = self.hls_playback.as_ref() else {
            return Response::to(req, 409);
        };
        if playback.finished() {
            return Response::to(req, 409);
        }
        debug!("HLS resume");
        playback.resume();
        self.hls_rate = 1.0;
        Response::to(req, 200)
    }

    /// `GET /playback-info`: состояние, которое опрашивает отправитель.
    /// Значения берутся из работающего HLS; при его отсутствии `readyToPlay`
    /// остаётся false, а не изображается успех.
    #[cfg(feature = "hls")]
    fn playback_info(&mut self, req: &Request) -> Response {
        // The sender polls this every second while loading: a good place to
        // notice that it never answered the audio playlist and continue
        // with video alone.
        if let Some(fcup) = &self.fcup {
            fcup.expire_audio();
        }
        let (duration, position, rate, ready) = match &self.hls_external {
            Some(external) => (
                external.duration().map(|d| d.as_secs_f64()).unwrap_or(0.0),
                external.position().as_secs_f64(),
                if external.paused() {
                    0.0
                } else {
                    self.hls_rate
                },
                !external.finished(),
            ),
            None => match &self.hls_playback {
                Some(playback) => (
                    playback.duration().map(|d| d.as_secs_f64()).unwrap_or(0.0),
                    playback.position().as_secs_f64(),
                    self.hls_rate,
                    !playback.finished(),
                ),
                None => (
                    0.0,
                    self.pending_hls
                        .as_ref()
                        .map(|(_, position)| position.as_secs_f64())
                        .unwrap_or(0.0),
                    0.0,
                    false,
                ),
            },
        };
        let position = if duration > 0.0 {
            position.min(duration)
        } else {
            position
        };
        debug!(duration, position, rate, ready, "HLS playback-info");
        Response::to(req, 200).with_body(
            "text/x-apple-plist+xml",
            playback_info_xml(duration, position, rate, ready),
        )
    }

    /// `PUT /setProperty?NAME`: UxPlay accepts every property with an empty
    /// 200. A binary plist here made the iPhone close the HLS channel right
    /// after `isInterestedInDateRange`, before `/reverse` and `/play`.
    #[cfg(feature = "hls")]
    fn set_property(&mut self, req: &Request) -> Response {
        let property = req
            .uri
            .split_once('?')
            .map(|(_, query)| query)
            .unwrap_or("");
        debug!(property, "HLS setProperty");
        Response::to(req, 200)
    }

    /// `GET|POST /getProperty?NAME`: журналы воспроизведения. Пустой список —
    /// подтверждённое состояние: записей нет, а не «запрос не поддержан».
    #[cfg(feature = "hls")]
    fn get_property(&mut self, req: &Request) -> Response {
        let mut body = error_plist();
        body.insert("value".into(), Value::Array(Vec::new()));
        Response::to(req, 200).with_body(BPLIST, write_plist(body))
    }

    /// `GET /scrub`: текущая позиция и длительность в `text/parameters`.
    #[cfg(feature = "hls")]
    fn hls_scrub_info(&mut self, req: &Request) -> Response {
        let (duration, position) = match &self.hls_external {
            Some(external) => (
                external.duration().map(|d| d.as_secs_f64()).unwrap_or(0.0),
                external.position().as_secs_f64(),
            ),
            None => match &self.hls_playback {
                Some(playback) => (
                    playback.duration().map(|d| d.as_secs_f64()).unwrap_or(0.0),
                    playback.position().as_secs_f64(),
                ),
                None => (
                    0.0,
                    self.pending_hls
                        .as_ref()
                        .map(|(_, position)| position.as_secs_f64())
                        .unwrap_or(0.0),
                ),
            },
        };
        let position = if duration > 0.0 {
            position.min(duration)
        } else {
            position
        };
        let body = format!("duration: {duration:.6}\nposition: {position:.6}\n");
        Response::to(req, 200).with_body("text/parameters", body.into_bytes())
    }

    /// `POST /scrub?position=SECONDS`: restart at the playlist segment that
    /// contains the position. Segment granularity is the confirmed data; a
    /// frame-accurate seek is not offered.
    #[cfg(feature = "hls")]
    fn hls_scrub(&mut self, req: &Request) -> Response {
        let position = req
            .uri
            .split_once('?')
            .map(|(_, query)| query)
            .into_iter()
            .flat_map(|query| query.split('&'))
            .find_map(|item| item.strip_prefix("position="))
            .and_then(|value| value.parse::<f64>().ok())
            .filter(|value| value.is_finite());
        let Some(position) = position else {
            return Response::to(req, 400);
        };
        if position < 0.0 {
            // The sender probes the receiver's state with a negative position
            // while it synchronises the scrubber; there is nothing to seek to.
            debug!(position, "HLS scrub ignored");
            return Response::to(req, 200);
        }
        if let Some(external) = self.hls_external.as_mut() {
            if external.finished() {
                return Response::to(req, 409);
            }
            if !external.seek(Duration::from_secs_f64(position)) {
                return Response::to(req, 416);
            }
            info!(position, "HLS external scrub");
            return Response::to(req, 200);
        }
        let Some(playback) = self.hls_playback.as_ref() else {
            return Response::to(req, 409);
        };
        if playback.finished() {
            return Response::to(req, 409);
        }
        if !playback.seek(Duration::from_secs_f64(position)) {
            return Response::to(req, 416);
        }
        info!(position, "HLS scrub");
        Response::to(req, 200)
    }

    #[cfg(feature = "hls")]
    fn start_hls(
        &mut self,
        req: &Request,
        options: HlsOptions,
        url: hls::Url,
        position: Duration,
        local: bool,
    ) -> Response {
        self.hls_notice = None;
        if self.fcup.as_ref().is_some_and(|fcup| fcup.drm()) {
            // FairPlay needs Apple's key exchange and a licensed receiver;
            // no local player can decrypt SAMPLE-AES. Refuse the item, and
            // show the reason on the TV instead of leaving a black screen.
            warn!("HLS: FairPlay DRM is not supported; playback refused");
            if let Some(external) = options.external.clone() {
                self.stop_hls();
                self.show_drm_notice(&external);
            }
            return Response::to(req, 415);
        }
        if let Some(external) = options.external.clone() {
            self.stop_hls();
            return match ExternalPlayback::spawn(external, url.as_str(), position) {
                Ok(mut player) => {
                    player.set_volume(self.player.volume_unit());
                    info!(position = %position.as_secs_f64(), local, "HLS external playback");
                    self.hls_external = Some(player);
                    self.hls_rate = 1.0;
                    Response::to(req, 200)
                }
                Err(error) => {
                    warn!("HLS external player: {error}");
                    Response::to(req, 500)
                }
            };
        }
        let fetcher = if local {
            hls::Fetcher::for_local()
        } else {
            hls::Fetcher::new()
        };
        let fetcher = match fetcher {
            Ok(fetcher) => fetcher,
            Err(error) => {
                warn!("HLS client: {error}");
                return Response::to(req, 500);
            }
        };
        self.stop_hls();
        let playback = hls::Playback::spawn(
            fetcher,
            url,
            hls::PlaybackOptions {
                max_bandwidth: options.max_bandwidth,
                video: options.decoder,
                video_sink: options.sink,
                audio: options.audio,
            },
            position,
        );
        info!(position = %position.as_secs_f64(), local, "HLS playback");
        self.hls_playback = Some(Arc::new(playback));
        self.hls_rate = 1.0;
        Response::to(req, 200)
    }

    /// Replaces any previous card first, so two refusals cannot stack windows.
    #[cfg(feature = "hls")]
    fn show_drm_notice(&mut self, external: &crate::hls::ExternalOptions) {
        self.hls_notice = None;
        match ExternalPlayback::spawn(external.clone(), "--notice=drm", Duration::ZERO) {
            Ok(notice) => self.hls_notice = Some(notice),
            Err(error) => warn!("HLS: cannot show the DRM notice: {error}"),
        }
    }

    #[cfg(feature = "hls")]
    fn stop_hls(&mut self) {
        self.pending_hls = None;
        self.hls_rate = 0.0;
        if let Some(mut external) = self.hls_external.take() {
            external.stop();
        }
        if let Some(playback) = self.hls_playback.take() {
            playback.stop();
        }
    }

    fn sender_command(&self, req: &Request) -> Response {
        let ok = || Response::to(req, 200);
        let Some(command) = plist_dict(&req.body) else {
            // `/command` — всегда plist. Пустое тело не наказываем, битое — 400.
            return if req.body.is_empty() {
                ok()
            } else {
                Response::to(req, 400)
            };
        };
        let kind = command.get("type").and_then(Value::as_string).unwrap_or("");
        debug!(kind, "sender command");
        if self.rc_only {
            return ok();
        }
        if kind == "updateMRNowPlayingInfo" {
            let mut previous = self
                .now_playing_duration
                .lock()
                .unwrap_or_else(|e| e.into_inner());
            let Some(now) = parse_now_playing(&command, *previous) else {
                // Конверт `npi-text` обязателен: отправитель, который его не
                // прислал, должен узнать об этом кодом 400, а не считать,
                // что метаданные приняты (music-assistant/airplay-cli, §8).
                debug!("now-playing: конверт npi-text не разобран");
                return Response::to(req, 400);
            };
            if now.replace || now.metadata.duration.is_some() {
                *previous = now.metadata.duration;
            }
            drop(previous);
            debug!(?now.metadata, "now-playing через POST /command");
            let events = &self.player.events;
            if now.metadata != Metadata::default() {
                events.metadata(&now.metadata);
            }
            if let Some(progress) = now.progress {
                events.progress(progress);
            }
            if let Some((mime, data)) = now.artwork {
                events.artwork(&mime, &data);
            }
            return ok();
        }
        if kind == "updateMRPlaybackState" {
            let state = command
                .get("params")
                .and_then(Value::as_dictionary)
                .and_then(|p| uint(p, "mrPlaybackState"));
            match state {
                Some(1) => self.player.report_state(self.id, true),
                Some(2..=4) => self.player.report_state(self.id, false),
                _ => return ok(),
            }
            debug!(?state, "sender playback state");
        }
        ok()
    }

    fn setup(&mut self, req: &Request) -> Response {
        let Some(body) = plist_dict(&req.body) else {
            return self.setup_raop(req);
        };
        // `sessionUUID` бывает и в initial SETUP, и в SETUP потоков: второе
        // соединение той же сессии должно найтись, а не стать вторым
        // отправителем. `isScreenMirroringSession` — явное назначение сессии.
        self.bind_session(
            body.get("sessionUUID").and_then(Value::as_string),
            body.get("isScreenMirroringSession")
                .and_then(Value::as_boolean),
        );
        let reply = match body.get("streams").and_then(Value::as_array) {
            Some(streams) => self.setup_streams(streams),
            None => self.setup_session(&body).map_err(SetupError::Failed),
        };
        match reply {
            Ok(d) => Response::to(req, 200).with_body(BPLIST, write_plist(d)),
            Err(SetupError::Conflict) => {
                warn!("SETUP: звук уже у другого отправителя");
                Response::to(req, 409)
            }
            Err(SetupError::Failed(e)) => {
                warn!("SETUP: {e}");
                Response::to(req, 500)
            }
        }
    }

    /// SETUP classic AirPlay 1: `Transport` без plist, порты занимает
    /// [`Raop`], медиачасть ставит поток в плеер.
    fn setup_raop(&mut self, req: &Request) -> Response {
        if !self.player.available(self.id) {
            return Response::to(req, 409);
        }
        match self.raop.setup(req, self.player.audio.clone(), self.remote) {
            Ok((resp, stream)) => {
                self.anchor = None;
                if self.player.replace(self.id, stream) {
                    resp
                } else {
                    Response::to(req, 409)
                }
            }
            Err(resp) => resp,
        }
    }

    /// Первый SETUP: часы и канал событий.
    fn setup_session(&mut self, body: &Dictionary) -> Result<Dictionary, String> {
        let timing = body
            .get("timingProtocol")
            .and_then(Value::as_string)
            .unwrap_or("None");
        self.rc_only = body
            .get("isRemoteControlOnly")
            .and_then(Value::as_boolean)
            .unwrap_or(false);
        info!(timing, rc_only = self.rc_only, "SETUP сессии");
        let mut d = Dictionary::new();
        #[cfg(feature = "mirroring")]
        if let Some(ekey) = body.get("ekey").and_then(Value::as_data) {
            match <&[u8; 72]>::try_from(ekey).map(|e| self.fairplay.decrypt(e)) {
                Ok(Ok(key)) => self.aes_key = Some(key),
                Ok(Err(e)) => warn!("ekey: {e}"),
                Err(_) => warn!(len = ekey.len(), "ekey неожиданной длины"),
            }
        }
        #[cfg(feature = "mirroring")]
        if let Some(eiv) = body.get("eiv").and_then(Value::as_data) {
            self.eiv = eiv.try_into().ok();
        }
        if timing == "NTP" {
            let requested = uint(body, "timingPort").unwrap_or(0);
            // Порт из сети: `as u16` завернул бы 65536+n в чужой порт.
            match u16::try_from(requested) {
                Ok(port) => match timesync::ntp::start(SocketAddr::new(self.remote, port)) {
                    Ok((local, clock, task)) => {
                        self.tasks.push(task);
                        self.ntp = Some(clock);
                        #[cfg(feature = "hls")]
                        {
                            self.hls_v2_setup = port != 0;
                        }
                        d.insert("timingPort".into(), Value::Integer(local.into()));
                    }
                    Err(e) => warn!("NTP: {e}"),
                },
                Err(_) => warn!(requested, "NTP: timingPort вне диапазона u16"),
            }
        }
        if timing == "PTP" {
            if let Some(group) = body.get("groupUUID").and_then(Value::as_string) {
                self.pending_group = Some(group.to_owned());
                if self.player.available(self.id) {
                    self.group.set_group(self.id, self.pending_group.clone());
                }
            }
            // The RTSP peer remains a timing peer even when timingPeerInfo is absent.
            self.sender_addrs = body
                .get("timingPeerInfo")
                .and_then(Value::as_dictionary)
                .map(addresses)
                .unwrap_or_default();
            if !self.sender_addrs.contains(&self.remote) {
                self.sender_addrs.push(self.remote);
            }
            self.player
                .time
                .set_session_peers(self.id.into(), self.sender_addrs.clone());
            let ip = self.local.to_string();
            let mut peer = Dictionary::new();
            peer.insert("Addresses".into(), Value::Array(vec![ip.clone().into()]));
            peer.insert("ID".into(), ip.into());
            if let Some(reading) = self.player.time.selected_reading() {
                peer.insert(
                    "ClockID".into(),
                    Value::Integer(reading.domain().id().into()),
                );
                peer.insert("ID".into(), self.pairing_id.clone().into());
                peer.insert("DeviceType".into(), Value::Integer(0u64.into()));
                peer.insert("SupportsClockPortMatchingOverride".into(), true.into());
                info!(
                    clock_id = reading.domain().id(),
                    "PTP: selected timeline in SETUP"
                );
            }
            d.insert("timingPeerInfo".into(), peer.into());
        }
        let port = self.start_events().unwrap_or(0);
        d.insert("eventPort".into(), Value::Integer(port.into()));
        // The reply we actually send, minus anything session-specific: whether
        // the sender was offered an event channel at all is what decides if it
        // can be told about the screen, and that has to be visible in the log.
        // `legacy_shared` only exists with the mirroring feature.
        #[cfg(feature = "mirroring")]
        let legacy_shared = self.legacy_shared.is_some();
        #[cfg(not(feature = "mirroring"))]
        let legacy_shared = false;
        info!(
            event_port = port,
            timing = %timing,
            hap_shared = self.shared.is_some(),
            legacy_shared,
            streams = d
                .get("streams")
                .and_then(|v| v.as_array())
                .map(|s| s.len())
                .unwrap_or(0),
            "SETUP: ответ"
        );
        // shairport-sync: фиктивный timingPort 0 только в ветке PTP; у сессии
        // только для пульта (timingProtocol None) в ответе один eventPort.
        if timing == "PTP" && !d.contains_key("timingPort") {
            d.insert("timingPort".into(), Value::Integer(0.into()));
        }
        Ok(d)
    }

    fn stop_tasks(&mut self) {
        for t in self.tasks.drain(..) {
            t.abort();
        }
        self.ntp = None;
    }

    /// Session NTP mapping when selected, otherwise the shared PTP service.
    fn time_source(&self) -> Arc<dyn TimeSource> {
        match &self.ntp {
            Some(clock) => Arc::new(clock.clone()),
            None => Arc::new(self.player.time.clone()),
        }
    }

    /// Тип 110: видеопоток зеркалирования.
    #[cfg(feature = "mirroring")]
    fn setup_video(&mut self, s: &Dictionary, r: &mut Dictionary) -> Result<(), String> {
        let factory = self
            .mirror
            .clone()
            .ok_or("зеркалирование выключено (--mirror)")?;
        let id = video_stream_id(s, self.aes_key.is_none())?;
        let authenticated = if self.aes_key.is_none() {
            let shared = self
                .shared
                .as_deref()
                .ok_or("video requires ekey or HAP session")?;
            Some(crypto::kdf::hkdf_sha512(
                shared,
                format!("DataStream-Salt{id}").as_bytes(),
                b"DataStream-Output-Encryption-Key",
            ))
        } else {
            None
        };
        let listener = audio_stream::bind_tcp().map_err(|e| format!("видеосокет: {e}"))?;
        let port = listener.local_addr().map_err(|e| e.to_string())?.port();
        info!(
            id,
            port,
            cipher = if authenticated.is_some() {
                "hap-chacha20-poly1305"
            } else {
                "aes-128-ctr"
            },
            hap_shared = self.shared.is_some(),
            legacy_shared = self.legacy_shared.is_some(),
            "видеопоток"
        );
        let info = mirror::StreamInfo {
            time: self.time_source(),
        };
        let sink = factory.open(&info);
        if let Some(key) = authenticated {
            self.tasks.push(tokio::spawn(mirror::receive_authenticated(
                listener, key, sink,
            )));
        } else {
            let aes = self.aes_key.ok_or("missing legacy video key")?;
            let session = mirror::session_key(&aes, self.legacy_shared.as_ref());
            let (key, iv) = mirror::stream_key_iv(&session, id);
            self.tasks
                .push(tokio::spawn(mirror::receive(listener, key, iv, sink)));
        }
        r.insert("dataPort".into(), Value::Integer(port.into()));
        self.video_started = true;
        Ok(())
    }

    /// Звук зеркалирования: тип 96 без `shk`, AAC-ELD, AES-128-CBC ключом
    /// сессии и `eiv`, время по NTP. Без декодера AAC-ELD (сборка без фичи
    /// `ffmpeg`) порты всё равно отдаём, иначе отправитель не начнёт видео.
    #[cfg(feature = "mirroring")]
    fn setup_mirror_audio(&mut self, s: &Dictionary, r: &mut Dictionary) -> Result<(), SetupError> {
        let format = Format {
            codec: Codec::AacEld,
            sample_rate: sample_rate(s)?,
            channels: 2,
        };
        if let Err(e) = codec::Decoder::new(format) {
            warn!("звук зеркалирования не играет: {e}");
            return self.drain_mirror_audio(r).map_err(Into::into);
        }
        let aes = self.aes_key.ok_or("нет ключа звука: SETUP без ekey")?;
        let iv = self.eiv.ok_or("нет eiv в SETUP")?;
        let key = mirror::session_key(&aes, self.legacy_shared.as_ref());
        let stream = Stream::realtime(
            self.player.audio.clone(),
            StreamKey::AesCbc { key, iv },
            format,
            self.time_source(),
        )
        .map_err(|e| format!("сокеты звука: {e}"))?;
        info!("звук зеркалирования (AAC-ELD)");
        r.insert("dataPort".into(), Value::Integer(stream.data_port.into()));
        r.insert(
            "controlPort".into(),
            Value::Integer(stream.control_port.into()),
        );
        if !self.player.replace(self.id, stream) {
            return Err(SetupError::Conflict);
        }
        Ok(())
    }

    #[cfg(feature = "mirroring")]
    fn drain_mirror_audio(&mut self, r: &mut Dictionary) -> Result<(), String> {
        for key in ["dataPort", "controlPort"] {
            let socket = std::net::UdpSocket::bind((std::net::Ipv6Addr::UNSPECIFIED, 0))
                .or_else(|_| std::net::UdpSocket::bind((std::net::Ipv4Addr::UNSPECIFIED, 0)))
                .and_then(|s| {
                    s.set_nonblocking(true)?;
                    tokio::net::UdpSocket::from_std(s)
                })
                .map_err(|e| format!("сокет звука: {e}"))?;
            let port = socket.local_addr().map_err(|e| e.to_string())?.port();
            r.insert(key.into(), Value::Integer(port.into()));
            self.tasks.push(tokio::spawn(async move {
                let mut buf = [0u8; 2048];
                while socket.recv(&mut buf).await.is_ok() {}
            }));
        }
        Ok(())
    }

    
/// Канал событий: отправитель подключается сам; мы и отправляем команды, и
/// разбираем то, что он присылает.
    fn start_events(&mut self) -> Option<u16> {
        let Some(shared) = self.shared.clone() else {
            info!("канал событий: общего секрета нет, eventPort=0");
            return None;
        };
        let shared = &shared;
        let listener = match audio_stream::bind_tcp() {
            Ok(l) => l,
            Err(e) => {
                warn!("канал событий: {e}");
                return None;
            }
        };
        let port = listener.local_addr().ok()?.port();
        let mut channel = Channel::new(ControlKeys::accessory_events(shared));
        if let Some(old) = self.events.take() {
            old.abort();
        }
        let control = (!self.rc_only).then(|| self.control.clone());
        let player = self.player.clone();
        let owner = self.id;
        self.events = Some(tokio::spawn(async move {
            let Ok((mut conn, peer)) = listener.accept().await else {
                return;
            };
            info!(%peer, protection = "hap-control-sealed", "канал событий подключён");
            // shairport-sync на станции сам ничего не шлёт в канал событий
            // при подключении: только команды пульта. updateInfo не шлём.
            let mut commands = control.as_ref().map(|c| c.attach(owner));
            let mut cseq = 0u32;
            // The channel is a byte stream: one read may end in the middle of
            // a sealed frame, and one read may carry several messages. `wire`
            // holds the tail that has not been decrypted yet, `plain` the
            // decrypted bytes that do not form a whole message yet. The
            // parsers below keep an incomplete message instead of dropping it,
            // which is what the control connection already relies on.
            let mut wire: Vec<u8> = Vec::new();
            let mut plain: Vec<u8> = Vec::new();
            // Commands we sent and have not seen answered, by CSeq.
            let mut pending: Vec<u32> = Vec::new();
            let mut buf = [0u8; 4096];
            loop {
                tokio::select! {
                    n = conn.read(&mut buf) => {
                        let n = match n {
                            Ok(0) | Err(_) => break,
                            Ok(n) => n,
                        };
                        wire.extend_from_slice(&buf[..n]);
                        if let Err(e) = channel.open(&mut wire, &mut plain) {
                            // A frame that does not open ends the channel: the
                            // read counter can no longer be trusted.
                            warn!(%e, "канал событий: кадр не расшифрован");
                            break;
                        }
                        loop {
                            let message = if plain.starts_with(b"RTSP/") {
                                match rtsp::decode_response(&mut plain) {
                                    Ok(Some(response)) => Some(EventMessage::Response(response)),
                                    Ok(None) => None,
                                    Err(e) => {
                                        warn!(%e, "канал событий: ответ не разобран");
                                        plain.clear();
                                        None
                                    }
                                }
                            } else {
                                match rtsp::decode_request(&mut plain) {
                                    Ok(Some(request)) => Some(EventMessage::Request(request)),
                                    Ok(None) => None,
                                    Err(e) => {
                                        warn!(%e, "канал событий: запрос не разобран");
                                        plain.clear();
                                        None
                                    }
                                }
                            };
                            let Some(message) = message else { break };
                            match message {
                                EventMessage::Response(response) => {
                                    let answered = response
                                        .headers
                                        .get("cseq")
                                        .and_then(|value| value.parse::<u32>().ok());
                                    match answered {
                                        Some(seq) => {
                                            pending.retain(|value| *value != seq);
                                            info!(
                                                cseq = seq,
                                                status = response.status,
                                                reason = %response.reason,
                                                body = response.body.len(),
                                                "канал событий: ответ отправителя"
                                            );
                                        }
                                        None => info!(
                                            status = response.status,
                                            body = response.body.len(),
                                            "канал событий: ответ без CSeq"
                                        ),
                                    }
                                }
                                EventMessage::Request(request) => {
                                    let seq = request
                                        .headers
                                        .get("cseq")
                                        .and_then(|value| value.parse::<u32>().ok());
                                    // Nothing the sender can ask for here has a
                                    // confirmed handler: no captured session
                                    // describes the bodies it would send. The
                                    // answer is the standard RTSP "not
                                    // implemented", not a fabricated 200: a
                                    // made-up body would put the sender in a
                                    // state nobody has described.
                                    info!(
                                        method = %request.method,
                                        path = %request.path(),
                                        cseq = ?seq,
                                        body = request.body.len(),
                                        content_type = request
                                            .headers
                                            .get("content-type")
                                            .unwrap_or(""),
                                        "канал событий: запрос отправителя"
                                    );
                                    // Same protocol version and the same
                                    // CSeq as the request that was just read.
                                    let response = Response::to(&request, 501);
                                    let mut body = Vec::new();
                                    response.encode(&mut body);
                                    let mut sealed = Vec::new();
                                    if channel.seal(&body, &mut sealed).is_err() {
                                        break;
                                    }
                                    if conn.write_all(&sealed).await.is_err() {
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    Some(command) = next_command(&mut commands) => {
                        if let Command::Volume(v) = command {
                            player.set_volume(owner, Command::volume_db(v));
                        }
                        cseq += 1;
                        let req = control::command_request(control::command_body(command), cseq);
                        pending.push(cseq);
                        if pending.len() > 16 {
                            pending.remove(0);
                        }
                        let mut wire_out = Vec::new();
                        if channel.seal(&req, &mut wire_out).is_err() {
                            break;
                        }
                        if conn.write_all(&wire_out).await.is_err() {
                            break;
                        }
                        info!(?command, cseq, "канал событий: команда отправителю");
                    }
                }
            }
            if !pending.is_empty() {
                info!(?pending, "канал событий: без ответа остались");
            }
            if let Some(c) = control {
                c.detach(owner);
            }
            info!("канал событий закрыт");
        }));
        Some(port)
    }

    fn setup_streams(&mut self, streams: &[Value]) -> Result<Dictionary, SetupError> {
        let mut replies = Vec::new();
        let mut kinds = Vec::new();
        info!(count = streams.len(), "SETUP потоков");
        for s in streams {
            let Some(s) = s.as_dictionary() else { continue };
            let kind = uint(s, "type").unwrap_or(0);
            // What the sender declares for this stream. A mirroring sender
            // (this workspace's own sender does the same) sends the type, the
            // connection id and a latency; it opens the data connection to the
            // port in our reply and has no video control channel of its own.
            // Secret material (`shk`, `ekey`) is never logged, only presence.
            info!(
                kind,
                connection_id = ?uint(s, "streamConnectionID"),
                declared_data_port = ?uint(s, "dataPort"),
                declared_control_port = ?uint(s, "controlPort"),
                latency_ms = ?uint(s, "latencyMs"),
                key_material = s.contains_key("shk") || s.contains_key("ekey"),
                keys = ?s.keys().collect::<Vec<_>>(),
                "поток в SETUP"
            );
            kinds.push(kind);
            // Звуковые потоки занимают единственный плеер.
            if matches!(kind, 96 | 103) && !self.player.available(self.id) {
                return Err(SetupError::Conflict);
            }
            let mut r = Dictionary::new();
            r.insert("type".into(), Value::Integer(kind.into()));
            match kind {
                #[cfg(feature = "mirroring")]
                96 if self.mirror.is_some() && !s.contains_key("shk") => {
                    self.setup_mirror_audio(s, &mut r)?;
                }
                #[cfg(feature = "mirroring")]
                110 => self.setup_video(s, &mut r)?,
                #[cfg(not(feature = "mirroring"))]
                110 => return Err("mirroring is disabled in this build".into()),
                96 | 103 => {
                    let key_len = s.get("shk").and_then(Value::as_data).map(|key| key.len());
                    if key_len != Some(32) {
                        tracing::warn!(kind, fields = ?s.keys().collect::<Vec<_>>(), ?key_len, "audio SETUP with absent or invalid stream key");
                    }
                    let shk: [u8; 32] = s
                        .get("shk")
                        .and_then(Value::as_data)
                        .and_then(|k| k.try_into().ok())
                        .ok_or("нет ключа потока shk")?;
                    let stream = if kind == 103 {
                        info!("буферизованный поток (AAC)");
                        Stream::buffered(self.player.audio.clone(), &shk, self.player.time_source())
                    } else {
                        // This renderer schedules the anchor as the DAC deadline;
                        // sink.delay_frames accounts for its output queue. There is
                        // no additional fixed AP2 render interval to subtract at TX.
                        r.insert("latencyMin".into(), Value::Integer(0u64.into()));
                        let format = realtime_format(s)?;
                        info!(?format, "realtime-поток");
                        Stream::realtime(
                            self.player.audio.clone(),
                            StreamKey::ChaCha(shk),
                            format,
                            if self.ntp.is_some() {
                                self.time_source()
                            } else {
                                self.player.time_source()
                            },
                        )
                    }
                    .map_err(|e| format!("сокеты потока: {e}"))?;
                    r.insert("dataPort".into(), Value::Integer(stream.data_port.into()));
                    r.insert(
                        "controlPort".into(),
                        Value::Integer(stream.control_port.into()),
                    );
                    if kind == 103 {
                        r.insert(
                            "audioBufferSize".into(),
                            Value::Integer(AUDIO_BUFFER_SIZE.into()),
                        );
                    }
                    self.anchor = None;
                    stream.playout().set_grouped(self.grouped);
                    if !self.player.replace(self.id, stream) {
                        return Err(SetupError::Conflict);
                    }
                }
                130 => self.setup_remote_control(s, &mut r)?,
                other => {
                    warn!(kind = other, "поток не поддерживается");
                    continue;
                }
            }
            if matches!(kind, 96 | 103)
                && let Some(group) = &self.pending_group
            {
                self.group.set_group(self.id, Some(group.clone()));
            }
            replies.push(Value::Dictionary(r));
        }
        // Тип 110 — видео зеркалирования; остальные типы — звук и пульт.
        if !kinds.is_empty() {
            let video = kinds.contains(&110);
            self.inferred_screen_mirroring = Some(video);
            if let Some(declared) = self.is_screen_mirroring()
                && declared != video
            {
                warn!(
                    declared,
                    video,
                    session_uuid = ?self.session_uuid,
                    "isScreenMirroringSession не совпадает с типами потоков"
                );
            }
        }
        let mut d = Dictionary::new();
        d.insert("streams".into(), Value::Array(replies));
        Ok(d)
    }

    /// Поток 130 (MediaRemote). Без `seed` это логическая регистрация:
    /// отвечаем `streamID`, канала нет. С `seed` и заданной службой MRP
    /// открываем шифрованный канал данных и пересылаем его туда; новый
    /// SETUP заменяет прежний канал.
    fn setup_remote_control(&mut self, s: &Dictionary, r: &mut Dictionary) -> Result<(), String> {
        r.insert("streamID".into(), Value::Integer(1.into()));
        let seed = uint(s, "seed");
        let (Some(seed), Some(service)) = (seed, self.mrp_service.clone()) else {
            debug!(seed = seed.is_some(), "MRP: логическая регистрация");
            return Ok(());
        };
        let shared = self.shared.as_ref().ok_or("канал MRP без сопряжения")?;
        let listener = audio_stream::bind_tcp().map_err(|e| format!("сокет MRP: {e}"))?;
        let port = listener.local_addr().map_err(|e| e.to_string())?.port();
        if let Some(old) = self.mrp.take() {
            old.abort();
        }
        self.mrp = Some(tokio::spawn(control::bridge(
            listener,
            self.remote,
            ControlKeys::accessory_data(shared, seed),
            service,
        )));
        info!(port, "канал MRP");
        r.insert("dataPort".into(), Value::Integer(port.into()));
        Ok(())
    }

    fn set_anchor(&mut self, req: &Request) {
        let Some(d) = plist_dict(&req.body) else {
            return;
        };
        // RTP-метка — 32 бита; большее значение молча завернулось бы.
        if let Some(rtp) = uint(&d, "rtpTime")
            && rtp > u32::MAX as u64
        {
            warn!(rtp, "SETRATEANCHORTIME: rtpTime не влезает в u32");
            return;
        }
        let rate = d
            .get("rate")
            .and_then(|v| {
                v.as_real()
                    .or_else(|| v.as_signed_integer().map(|i| i as f64))
            })
            .unwrap_or(0.0);
        let anchor = match (uint(&d, "rtpTime"), uint(&d, "networkTimeSecs")) {
            (Some(rtp), Some(secs)) => Anchor {
                rtp: rtp as u32,
                network_ns: Anchor::network_time(secs, uint(&d, "networkTimeFrac").unwrap_or(0)),
                timeline: uint(&d, "networkTimeTimelineID").unwrap_or(0),
                playing: rate != 0.0,
            },
            // Пауза приходит без времени: берём прежний якорь.
            _ => match self.anchor {
                Some(a) => Anchor {
                    playing: rate != 0.0,
                    ..a
                },
                None => return,
            },
        };
        debug!(?anchor, rate, "SETRATEANCHORTIME");
        // Якорь — единственное место, где известны и RTP-метка, и сетевое
        // время: по нему в трассе проверяется модель часов (R-08).
        crate::wire::emit(
            "core",
            "timing.anchor",
            Some(self.id),
            &[
                ("rate", crate::wire::Val::F64(rate)),
                ("rtp", crate::wire::Val::U64(anchor.rtp as u64)),
                ("network_ns", crate::wire::Val::U64(anchor.network_ns)),
                ("timeline", crate::wire::Val::U64(anchor.timeline)),
                ("playing", crate::wire::Val::Bool(anchor.playing)),
                (
                    "rtp_from_request",
                    crate::wire::Val::Bool(d.contains_key("rtpTime")),
                ),
            ],
        );
        if self.anchor.is_none_or(|a| a.playing != anchor.playing) {
            self.player.events.playing(anchor.playing);
        }
        self.anchor = Some(anchor);
        self.player
            .with(self.id, |s| s.playout().set_anchor(anchor));
    }

    fn flush(&mut self, req: &Request) {
        let Some(d) = plist_dict(&req.body) else {
            return;
        };
        // Метки — 32 бита, как и rtpTime.
        let Some(until) = uint(&d, "flushUntilTS").filter(|t| *t <= u32::MAX as u64) else {
            return;
        };
        let from = uint(&d, "flushFromTS")
            .filter(|t| *t <= u32::MAX as u64)
            .map(|t| t as u32);
        self.player
            .with(self.id, |s| s.playout().flush(from, until as u32));
    }

    /// Громкость и позиция (`text/parameters`), метаданные (DMAP) и
    /// обложка (картинка).
    fn set_parameter(&mut self, req: &Request) {
        let events = &self.player.events;
        let ct = req.headers.get("Content-Type").unwrap_or("text/parameters");
        if ct.starts_with("application/x-dmap-tagged") {
            let m = Metadata::from_dmap(&req.body);
            debug!(?m, "метаданные");
            events.metadata(&m);
            return;
        }
        if ct.starts_with("image") {
            debug!(ct, len = req.body.len(), "обложка");
            if !req.body.is_empty() {
                events.artwork(ct, &req.body);
            }
            return;
        }
        let text = String::from_utf8_lossy(&req.body);
        for line in text.lines() {
            if let Some(v) = line.strip_prefix("volume:")
                && let Ok(db) = v.trim().parse::<f32>()
            {
                info!(db, "громкость");
                self.player.set_volume(self.id, db);
                #[cfg(feature = "hls")]
                if let Some(external) = self.hls_external.as_mut() {
                    external.set_volume(self.player.volume_unit());
                }
                events.volume(db);
            } else if let Some(p) = line.strip_prefix("progress:").and_then(Progress::parse) {
                events.progress(p);
            }
        }
    }
}

/// Соединение RTSP закрылось — его звук тоже заканчивается.
impl Drop for Media {
    fn drop(&mut self) {
        #[cfg(feature = "hls")]
        self.stop_hls();
        // Присоединённое соединение живёт с `id` владельца `sessionUUID`:
        // снимать часы и gid сессии, которую ведёт другое соединение, оно
        // не вправе.
        let attached = self.session_uuid.is_some() && !self.owns_session_uuid;
        if !attached {
            self.player.time.release_session_peers(self.id.into());
        }
        self.player.release(self.id);
        self.player.forget_reported_state(self.id);
        self.stop_tasks();
        if let Some(events) = self.events.take() {
            events.abort();
        }
        if let Some(mrp) = self.mrp.take() {
            mrp.abort();
        }
        self.control.detach(self.id);
        // Соединение оборвалось без TEARDOWN: сессия отправителя закончилась,
        // иначе gid/card остаются висеть после краткого или долгого разрыва.
        if !self.rc_only && !attached {
            self.group.set_group(self.id, None);
        }
        if self.owns_session_uuid
            && let Some(uuid) = &self.session_uuid
        {
            self.player.sessions().release(uuid, self.id);
        }
    }
}

/// Следующая команда, или вечное ожидание, если команд для этого
/// соединения нет.
async fn next_command(
    rx: &mut Option<tokio::sync::mpsc::UnboundedReceiver<Command>>,
) -> Option<Command> {
    match rx {
        Some(rx) => rx.recv().await,
        None => std::future::pending().await,
    }
}

fn realtime_format(s: &Dictionary) -> Result<Format, String> {
    let advertisement = codec::matrix::Advertisement::from_fields(
        uint(s, "ct"),
        uint(s, "ss"),
        uint(s, "sr"),
        uint(s, "spf"),
    );
    let mut format =
        codec::matrix::format(advertisement).map_err(codec::matrix::Rejection::reason)?;
    let channels = uint(s, "ch").unwrap_or(2);
    if !matches!(channels, 1 | 2 | 6 | 8) || (matches!(format.codec, Codec::Aac) && channels > 2) {
        return Err(format!("неподдерживаемое число каналов ch={channels}"));
    }
    format.channels = channels as u8;
    Ok(format)
}

/// Частота дискретизации из SETUP: ноль или абсурдное значение дали бы
/// деление на ноль в планировщике вывода.
#[cfg(feature = "mirroring")]
fn sample_rate(s: &Dictionary) -> Result<u32, String> {
    let rate = uint(s, "sr").unwrap_or(44_100);
    if !(8_000..=384_000).contains(&rate) {
        return Err(format!("недопустимая частота sr={rate}"));
    }
    Ok(rate as u32)
}

/// Тело RTSP → словарь plist. Разбор идёт через [`rtsp::plist`]: вложенность
/// ограничена, иначе тело из сети снимает стек.
/// Распознанное `updateMRNowPlayingInfo` — метаданные, позиция и обложка.
#[derive(Debug)]
struct NowPlaying {
    replace: bool,
    metadata: Metadata,
    progress: Option<Progress>,
    artwork: Option<(String, Vec<u8>)>,
}

/// `POST /command` с `type=updateMRNowPlayingInfo` (D63). Конверт
/// `{type:"npi-text", mergePolicy, params:{…}}` обязателен, иначе
/// отправитель получает 400; внутри — ключи `kMRMediaRemoteNowPlayingInfo*`
/// без префикса. Источник: music-assistant/airplay-cli, DESIGN.md §8
/// (Apache-2.0); код не копировался — только имена полей и их смысл.
/// `update` can carry only elapsed time, so it may reuse the prior duration.
fn parse_now_playing(
    command: &Dictionary,
    previous_duration: Option<Duration>,
) -> Option<NowPlaying> {
    /// Сколько байт обложки принимаем: отправитель шлёт около 43 КБ, предел
    /// в 5 МиБ — из того же описания и защищает память.
    const MAX_ARTWORK: usize = 5 << 20;
    let envelope = command.get("params").and_then(Value::as_dictionary)?;
    if envelope.get("type").and_then(Value::as_string) != Some("npi-text") {
        return None;
    }
    let replace = match envelope.get("mergePolicy").and_then(Value::as_string)? {
        "replace" => true,
        "update" => false,
        _ => return None,
    };
    let params = envelope.get("params").and_then(Value::as_dictionary)?;
    let text = |key: &str| {
        params
            .get(key)
            .and_then(Value::as_string)
            .filter(|s| !s.is_empty() && s.len() <= 4096)
            .map(str::to_owned)
    };
    let real = |key: &str| {
        params
            .get(key)
            .and_then(Value::as_real)
            .filter(|v| v.is_finite())
    };
    let duration = real("Duration")
        .filter(|s| *s > 0.0)
        .and_then(|s| Duration::try_from_secs_f64(s).ok());
    let metadata = Metadata {
        title: text("Title"),
        artist: text("Artist"),
        album: text("Album"),
        genre: text("Genre"),
        duration,
    };
    let progress = duration
        .or(if replace { None } else { previous_duration })
        .and_then(|duration| {
            let elapsed = real("ElapsedTime").filter(|s| *s >= 0.0)?;
            // Позиция не может быть дальше конца: отправитель считает её сам,
            // а расхождение иначе уедет в карточку.
            let position = elapsed.min(duration.as_secs_f64());
            Some(Progress {
                position: Duration::try_from_secs_f64(position).ok()?,
                duration,
            })
        });
    let artwork = params
        .get("ArtworkData")
        .and_then(Value::as_data)
        .filter(|data| !data.is_empty() && data.len() <= MAX_ARTWORK)
        .map(|data| {
            let mime = text("ArtworkMIMEType").unwrap_or_else(|| "image/jpeg".into());
            (mime, data.to_vec())
        });
    Some(NowPlaying {
        replace,
        metadata,
        progress,
        artwork,
    })
}

fn plist_dict(body: &[u8]) -> Option<Dictionary> {
    if body.is_empty() {
        return None;
    }
    rtsp::plist::parse(body)?.into_dictionary()
}

fn write_plist(d: Dictionary) -> Vec<u8> {
    let mut out = Vec::new();
    Value::Dictionary(d)
        .to_writer_binary(&mut out)
        .expect("запись plist в память не может завершиться ошибкой");
    out
}

fn error_plist() -> Dictionary {
    let mut d = Dictionary::new();
    d.insert("errorCode".into(), Value::Integer(0.into()));
    d
}

fn real_value(value: &Value) -> Option<f64> {
    value
        .as_real()
        .or_else(|| value.as_signed_integer().map(|n| n as f64))
        .or_else(|| value.as_unsigned_integer().map(|n| n as f64))
}

/// `Content-Location` приходит в plist, а современные отправители кладут его
/// и в HTTP-заголовок. `Start-Position-Seconds` — секунды; старый
/// `Start-Position` — доля 0..1, её нельзя перевести в секунды до загрузки
/// плейлиста, поэтому такая доля сейчас даёт старт с нуля.
fn parse_play_request(req: &Request) -> Result<(String, f64), u16> {
    if req.body.len() > 64 * 1024 {
        return Err(400);
    }
    // Некоторые отправители кладут URL только в заголовок и шлют пустое тело.
    if req.body.is_empty() {
        return req
            .headers
            .get("Content-Location")
            .filter(|location| !location.trim().is_empty())
            .map(|location| (location.trim().to_owned(), 0.0))
            .ok_or(400);
    }
    let content_type = req.headers.get("Content-Type").unwrap_or("");
    let fields = if content_type
        .to_ascii_lowercase()
        .contains("apple-binary-plist")
    {
        plist_dict(&req.body).ok_or(400u16)?
    } else if content_type.eq_ignore_ascii_case("text/parameters") {
        text_parameters(&req.body).ok_or(400u16)?
    } else {
        return Err(400);
    };
    let location = fields
        .get("Content-Location")
        .and_then(Value::as_string)
        .or_else(|| req.headers.get("Content-Location"))
        .filter(|location| !location.trim().is_empty())
        .ok_or(400u16)?
        .trim()
        .to_owned();
    let start = fields
        .get("Start-Position-Seconds")
        .and_then(real_value)
        .or_else(|| fields.get("Start-Position").and_then(real_value))
        .unwrap_or(0.0);
    if !start.is_finite() || start < 0.0 {
        return Err(400);
    }
    Ok((location, start))
}

fn text_parameters(body: &[u8]) -> Option<Dictionary> {
    let text = std::str::from_utf8(body).ok()?;
    let mut fields = Dictionary::new();
    for line in text.lines() {
        let Some((key, value)) = line.split_once(':') else {
            continue;
        };
        let key = key.trim();
        let value = value.trim();
        if key == "Content-Location" {
            fields.insert(key.into(), Value::String(value.into()));
        } else if key == "Start-Position" || key == "Start-Position-Seconds" {
            fields.insert(key.into(), Value::Real(value.parse().ok()?));
        }
    }
    Some(fields)
}

fn playback_info_xml(duration: f64, position: f64, rate: f64, ready: bool) -> Vec<u8> {
    let ready = if ready { "<true/>" } else { "<false/>" };
    // The sender builds its progress bar and scrubber from these ranges.
    // Empty arrays made the iPhone show no progress even while video played.
    // A position outside the media (a failed seek in the local demuxer) put
    // the sender's scrubber past the end and its UI stopped updating, so the
    // reported position never leaves the media.
    let duration = duration.max(0.0);
    let position = if duration > 0.0 {
        position.clamp(0.0, duration)
    } else {
        position.max(0.0)
    };
    let loaded = position;
    let seekable = duration;
    let body = format!(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n\
<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n\
<plist version=\"1.0\"><dict>\
<key>duration</key><real>{duration}</real>\
<key>position</key><real>{position}</real>\
<key>rate</key><real>{rate}</real>\
<key>readyToPlay</key>{ready}\
<key>playbackBufferEmpty</key><false/>\
<key>playbackBufferFull</key><false/>\
<key>playbackLikelyToKeepUp</key>{ready}\
<key>loadedTimeRanges</key><array><dict><key>start</key><real>0</real>\
<key>duration</key><real>{loaded}</real></dict></array>\
<key>seekableTimeRanges</key><array><dict><key>start</key><real>0</real>\
<key>duration</key><real>{seekable}</real></dict></array>\
</dict></plist>"
    );
    body.into_bytes()
}

fn uint(d: &Dictionary, key: &str) -> Option<u64> {
    d.get(key).and_then(Value::as_unsigned_integer)
}

/// Адреса из `timingPeerInfo.Addresses` и SETPEERSX. Нестроковые и
/// неразбираемые элементы пропускаются (как и в shairport после 5.5.1),
/// список ограничен и очищен от повторов: он приходит из сети и уходит
/// в службу часов.
const MAX_PEERS: usize = 32;

fn addresses(d: &Dictionary) -> Vec<IpAddr> {
    let mut peers = Vec::new();
    extend_peers(
        &mut peers,
        d.get("Addresses")
            .and_then(Value::as_array)
            .into_iter()
            .flatten()
            .filter_map(|a| a.as_string()?.parse().ok()),
    );
    peers
}

fn extend_peers(peers: &mut Vec<IpAddr>, candidates: impl IntoIterator<Item = IpAddr>) {
    for ip in candidates {
        if peers.len() >= MAX_PEERS {
            return;
        }
        if !ip.is_unspecified() && !peers.contains(&ip) {
            peers.push(ip);
        }
    }
}

/// Сколько в SETPEERS/SETPEERSX приёмников, кроме нас и отправителя.
/// SETPEERS — плоский список адресов, SETPEERSX — участник на словарь.
fn other_receivers(body: &[u8], sender: &[IpAddr]) -> usize {
    let Some(Value::Array(items)) = rtsp::plist::parse(body) else {
        return 0;
    };
    let local: Vec<IpAddr> = if_addrs::get_if_addrs()
        .map(|a| a.into_iter().map(|i| i.ip().to_canonical()).collect())
        .unwrap_or_default();
    let known = |ip: &IpAddr| {
        let ip = ip.to_canonical();
        sender.contains(&ip) || local.contains(&ip) || ip.is_loopback()
    };
    items
        .iter()
        .filter(|item| match item {
            Value::String(s) => s.parse::<IpAddr>().is_ok_and(|ip| !known(&ip)),
            Value::Dictionary(d) => {
                let addrs = addresses(d);
                !addrs.is_empty() && !addrs.iter().any(known)
            }
            _ => false,
        })
        .count()
}

/// SETPEERS — массив адресов, SETPEERSX — массив словарей с `Addresses`.
fn classic_flush_boundary(info: &str) -> Option<u32> {
    info.split(';')
        .find_map(|part| part.trim().strip_prefix("rtptime=")?.trim().parse().ok())
}

fn parse_peers(body: &[u8]) -> Vec<IpAddr> {
    let Some(Value::Array(items)) = rtsp::plist::parse(body) else {
        return Vec::new();
    };
    let mut peers = Vec::new();
    for item in items {
        match item {
            Value::String(s) => extend_peers(&mut peers, s.parse::<IpAddr>().ok()),
            Value::Dictionary(d) => extend_peers(&mut peers, addresses(&d)),
            _ => {}
        }
        if peers.len() >= MAX_PEERS {
            break;
        }
    }
    peers
}

/// Ошибка SETUP: конфликт владения отличается от прочих.
enum SetupError {
    Conflict,
    Failed(String),
}

impl From<String> for SetupError {
    fn from(e: String) -> Self {
        SetupError::Failed(e)
    }
}

impl From<&str> for SetupError {
    fn from(e: &str) -> Self {
        SetupError::Failed(e.to_owned())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn classic_flush_reads_the_rtp_boundary() {
        assert_eq!(classic_flush_boundary("seq=12;rtptime=4048"), Some(4048));
        assert_eq!(
            classic_flush_boundary("seq=1; rtptime=4294967295"),
            Some(u32::MAX)
        );
        assert_eq!(classic_flush_boundary("seq=1"), None);
        assert_eq!(classic_flush_boundary("rtptime=4294967296"), None);
        assert_eq!(classic_flush_boundary("rtptime=-1"), None);
    }

    #[test]
    fn now_playing_command_maps_to_the_existing_events() {
        let mut inner = Dictionary::new();
        inner.insert("Title".into(), Value::String("Song".into()));
        inner.insert("Artist".into(), Value::String("Artist".into()));
        inner.insert("Album".into(), Value::String("Album".into()));
        inner.insert("Duration".into(), Value::Real(210.5));
        inner.insert("ElapsedTime".into(), Value::Real(12.0));
        inner.insert("ArtworkMIMEType".into(), Value::String("image/jpeg".into()));
        inner.insert("ArtworkData".into(), Value::Data(vec![0xff, 0xd8, 0xff]));
        let mut envelope = Dictionary::new();
        envelope.insert("type".into(), Value::String("npi-text".into()));
        envelope.insert("mergePolicy".into(), Value::String("replace".into()));
        envelope.insert("params".into(), Value::Dictionary(inner));
        let mut command = Dictionary::new();
        command.insert(
            "type".into(),
            Value::String("updateMRNowPlayingInfo".into()),
        );
        command.insert("params".into(), Value::Dictionary(envelope));
        let now = parse_now_playing(&command, None).unwrap();
        assert_eq!(now.metadata.title.as_deref(), Some("Song"));
        assert_eq!(now.metadata.artist.as_deref(), Some("Artist"));
        assert_eq!(
            now.metadata.duration,
            Some(std::time::Duration::from_secs_f64(210.5))
        );
        let progress = now.progress.unwrap();
        assert_eq!(progress.position, std::time::Duration::from_secs(12));
        assert_eq!(progress.duration, std::time::Duration::from_secs_f64(210.5));
        let (mime, data) = now.artwork.unwrap();
        assert_eq!(mime, "image/jpeg");
        assert_eq!(data, vec![0xff, 0xd8, 0xff]);
    }

    #[test]
    fn now_playing_needs_the_npi_envelope_and_keeps_metadata_without_duration() {
        let mut inner = Dictionary::new();
        inner.insert("Title".into(), Value::String("Song".into()));
        let mut bare = Dictionary::new();
        bare.insert("params".into(), Value::Dictionary(inner));
        assert!(parse_now_playing(&bare, None).is_none());
        let mut inner = Dictionary::new();
        inner.insert("Title".into(), Value::String("Song".into()));
        let mut envelope = Dictionary::new();
        envelope.insert("type".into(), Value::String("npi-text".into()));
        envelope.insert("mergePolicy".into(), Value::String("replace".into()));
        envelope.insert("params".into(), Value::Dictionary(inner));
        let mut command = Dictionary::new();
        command.insert("params".into(), Value::Dictionary(envelope));
        let now = parse_now_playing(&command, None).unwrap();
        assert_eq!(now.metadata.title.as_deref(), Some("Song"));
        assert!(now.progress.is_none());
        assert!(now.artwork.is_none());
    }

    #[test]
    fn now_playing_update_preserves_duration_and_rejects_invalid_envelopes() {
        let mut params = Dictionary::new();
        params.insert("ElapsedTime".into(), Value::Real(12.0));
        params.insert("Duration".into(), Value::Real(1.0e100));
        let mut envelope = Dictionary::new();
        envelope.insert("type".into(), Value::String("npi-text".into()));
        envelope.insert("params".into(), Value::Dictionary(params));
        let mut command = Dictionary::new();
        command.insert("params".into(), Value::Dictionary(envelope.clone()));
        assert!(parse_now_playing(&command, None).is_none());
        envelope.insert("mergePolicy".into(), Value::String("update".into()));
        command.insert("params".into(), Value::Dictionary(envelope));
        let now = parse_now_playing(&command, Some(Duration::from_secs(100))).unwrap();
        assert_eq!(now.progress.unwrap().position, Duration::from_secs(12));
        assert!(now.metadata.duration.is_none());
    }

    #[cfg(feature = "mirroring")]
    #[test]
    fn authenticated_video_requires_integer_id() {
        let mut descriptor = Dictionary::new();
        assert!(video_stream_id(&descriptor, true).is_err());
        assert_eq!(video_stream_id(&descriptor, false).unwrap(), 0);
        descriptor.insert("streamConnectionID".into(), "invalid".into());
        assert!(video_stream_id(&descriptor, true).is_err());
        descriptor.insert("streamConnectionID".into(), Value::Integer(7u64.into()));
        assert_eq!(video_stream_id(&descriptor, true).unwrap(), 7);
    }

    fn plist(v: Value) -> Vec<u8> {
        let mut out = Vec::new();
        v.to_writer_binary(&mut out).unwrap();
        out
    }

    #[test]
    fn addresses_are_bounded_and_cleaned() {
        let mut items: Vec<Value> = vec![
            Value::Integer(1.into()),
            Value::Dictionary(Dictionary::new()),
            "not-an-ip".into(),
            "0.0.0.0".into(),
            "::".into(),
            "192.168.1.10".into(),
            "192.168.1.10".into(),
        ];
        items.extend((0..1000).map(|i| format!("10.1.{}.{}", i / 256, i % 256).into()));
        let mut d = Dictionary::new();
        d.insert("Addresses".into(), Value::Array(items));
        let peers = addresses(&d);
        assert_eq!(peers.len(), MAX_PEERS);
        assert_eq!(peers[0], "192.168.1.10".parse::<IpAddr>().unwrap());
        assert!(!peers.iter().any(|ip| ip.is_unspecified()));

        // `Addresses` не массив — пустой список, без паники.
        for value in [
            Value::String("192.168.1.10".into()),
            Value::Integer(1.into()),
            Value::Data(vec![1, 2, 3]),
        ] {
            let mut d = Dictionary::new();
            d.insert("Addresses".into(), value);
            assert!(addresses(&d).is_empty());
        }
        assert!(addresses(&Dictionary::new()).is_empty());
    }

    #[test]
    fn peers_from_setpeers_are_bounded() {
        let mut flat: Vec<Value> = vec!["192.168.1.10".into()];
        flat.extend((0..100).map(|i| format!("10.2.0.{i}").into()));
        let peers = parse_peers(&plist(Value::Array(flat)));
        assert_eq!(peers.len(), MAX_PEERS);
        assert_eq!(peers[0], "192.168.1.10".parse::<IpAddr>().unwrap());
        assert!(parse_peers(b"garbage").is_empty());
    }

    #[test]
    fn realtime_format_rejects_impossible_parameters() {
        fn descriptor(fields: &[(&str, u64)]) -> Dictionary {
            let mut d = Dictionary::new();
            for (key, value) in fields {
                d.insert((*key).into(), Value::Integer((*value).into()));
            }
            d
        }
        for (sr, spf, ss, ct) in [
            (0u64, 352u64, 16u64, 1u64),
            (4_294_967_296, 352, 16, 1),
            (44_100, 0, 16, 1),
            (44_100, 10_000, 16, 1),
            (44_100, 352, 17, 1),
            (44_100, 352, 272, 2),
            (44_100, 352, 16, 8),
        ] {
            let d = descriptor(&[("sr", sr), ("spf", spf), ("ss", ss), ("ct", ct)]);
            assert!(
                realtime_format(&d).is_err(),
                "sr={sr} spf={spf} ss={ss} ct={ct}"
            );
        }
        let pcm = descriptor(&[("sr", 44_100), ("spf", 352), ("ss", 16), ("ct", 1)]);
        let format = realtime_format(&pcm).unwrap();
        assert_eq!(format.sample_rate, 44_100);
        assert_eq!(
            format.codec,
            Codec::Pcm {
                frames_per_packet: 352
            }
        );
        let alac = descriptor(&[("sr", 48_000), ("spf", 352), ("ss", 24), ("ct", 2)]);
        assert_eq!(
            realtime_format(&alac).unwrap().codec,
            Codec::Alac {
                bit_depth: 24,
                frames_per_packet: 352
            }
        );
    }

    #[test]
    fn other_receivers_exclude_sender_and_self() {
        let sender: Vec<IpAddr> =
            vec!["192.168.1.10".parse().unwrap(), "fd00::10".parse().unwrap()];
        let flat = |a: &[&str]| plist(Value::Array(a.iter().map(|s| (*s).into()).collect()));
        assert_eq!(
            other_receivers(&flat(&["192.168.1.10", "fd00::10", "127.0.0.1"]), &sender),
            0
        );
        assert_eq!(
            other_receivers(&flat(&["192.168.1.10", "192.168.1.20"]), &sender),
            1
        );

        let peer = |a: &[&str]| {
            let mut d = Dictionary::new();
            d.insert(
                "Addresses".into(),
                Value::Array(a.iter().map(|s| (*s).into()).collect()),
            );
            Value::Dictionary(d)
        };
        let x = plist(Value::Array(vec![
            peer(&["192.168.1.10", "fe80::1"]),
            peer(&["192.168.1.30"]),
        ]));
        assert_eq!(other_receivers(&x, &sender), 1);
        assert_eq!(other_receivers(b"garbage", &sender), 0);
    }

    #[test]
    fn realtime_channels_come_from_setup() {
        let mut d = Dictionary::new();
        d.insert("ct".into(), Value::Integer(1.into()));
        d.insert("sr".into(), Value::Integer(48_000.into()));
        d.insert("spf".into(), Value::Integer(352.into()));
        d.insert("ch".into(), Value::Integer(6.into()));
        assert_eq!(realtime_format(&d).unwrap().channels, 6);
        d.insert("ch".into(), Value::Integer(258.into()));
        assert!(realtime_format(&d).is_err());
        d.insert("ch".into(), Value::Integer(3.into()));
        assert!(realtime_format(&d).is_err());
        d.insert("ct".into(), Value::Integer(4.into()));
        d.insert("ch".into(), Value::Integer(6.into()));
        assert!(realtime_format(&d).is_err());
        d.insert("ct".into(), Value::Integer(1.into()));
        d.remove("ch");
        assert_eq!(realtime_format(&d).unwrap().channels, 2);
    }

    #[test]
    fn volume_scale() {
        let mut p = Player::new(audio_stream::Config::default(), TimeSync::idle(1));
        assert_eq!(p.output_db(-15.0), -15.0);
        p.volume_range_db = 60.0;
        assert_eq!(p.output_db(-15.0), -30.0);
        assert_eq!(p.output_db(-144.0), -144.0);
        assert_eq!(p.output_db(0.0), 0.0);
        p.apply_volume = false;
        assert_eq!(p.output_db(-15.0), 0.0);
    }

    /// Новый SETUP вытесняет прежний поток, а TEARDOWN прежнего отправителя
    /// не должен останавливать новый.
    #[tokio::test]
    async fn buffered_stream_replacement_and_release() {
        let player = Player::new(
            audio_stream::Config {
                device: "null".into(),
                ..Default::default()
            },
            TimeSync::idle(1),
        );
        let first =
            Stream::buffered(player.audio.clone(), &[1; 32], Arc::new(clock::NoTime)).unwrap();
        first.playout().push(0, 0x1600_0000, vec![0; 8]);
        player.replace(1, first);
        assert_eq!(player.active_packets(), Some(1));

        let second =
            Stream::buffered(player.audio.clone(), &[2; 32], Arc::new(clock::NoTime)).unwrap();
        player.replace(2, second);
        assert_eq!(player.active_packets(), Some(0));

        player.release(1);
        assert_eq!(
            player.active_packets(),
            Some(0),
            "TEARDOWN прежнего отправителя остановил новый поток"
        );
        player.release(2);
        assert_eq!(player.active_packets(), None);
    }

    #[tokio::test]
    async fn rejected_sender_retries_after_the_owner_leaves() {
        let mut player = Player::new(audio_stream::Config::default(), TimeSync::idle(1));
        player.ownership = Ownership::Reject;
        let one =
            Stream::buffered(player.audio.clone(), &[1; 32], Arc::new(clock::NoTime)).unwrap();
        assert!(player.replace(1, one));
        let two =
            Stream::buffered(player.audio.clone(), &[2; 32], Arc::new(clock::NoTime)).unwrap();
        assert!(!player.replace(2, two), "второй отправитель отклонён");
        assert_eq!(player.active_packets(), Some(0), "прежний поток не тронут");

        // TEARDOWN от отклонённого отправителя не освобождает чужой поток.
        player.release(2);
        assert_eq!(player.active_packets(), Some(0));
        player.release(1);
        assert_eq!(player.active_packets(), None);

        // Повторная попытка после ухода владельца принимается.
        let retry =
            Stream::buffered(player.audio.clone(), &[2; 32], Arc::new(clock::NoTime)).unwrap();
        assert!(
            player.replace(2, retry),
            "после освобождения портов второй отправитель принимается"
        );
    }

    #[tokio::test]
    async fn parallel_teardowns_never_free_the_new_owner() {
        let mut player = Player::new(audio_stream::Config::default(), TimeSync::idle(1));
        player.ownership = Ownership::Takeover;
        let player = Arc::new(player);
        let one =
            Stream::buffered(player.audio.clone(), &[1; 32], Arc::new(clock::NoTime)).unwrap();
        assert!(player.replace(1, one));
        let two =
            Stream::buffered(player.audio.clone(), &[2; 32], Arc::new(clock::NoTime)).unwrap();
        assert!(player.replace(2, two));

        let barrier = Arc::new(std::sync::Barrier::new(2));
        std::thread::scope(|scope| {
            let a = player.clone();
            let b = player.clone();
            let first_gate = barrier.clone();
            let second_gate = barrier.clone();
            scope.spawn(move || {
                first_gate.wait();
                a.release(1);
            });
            scope.spawn(move || {
                second_gate.wait();
                b.release(1);
            });
        });
        assert_eq!(
            player.active_packets(),
            Some(0),
            "параллельные TEARDOWN старой сессии не должны остановить новую"
        );
        player.release(2);
        assert_eq!(player.active_packets(), None);
    }

    #[tokio::test]
    async fn reject_policy_is_atomic_for_simultaneous_senders() {
        let mut player = Player::new(audio_stream::Config::default(), TimeSync::idle(1));
        player.ownership = Ownership::Reject;
        let player = Arc::new(player);
        let one =
            Stream::buffered(player.audio.clone(), &[1; 32], Arc::new(clock::NoTime)).unwrap();
        let two =
            Stream::buffered(player.audio.clone(), &[2; 32], Arc::new(clock::NoTime)).unwrap();
        let barrier = Arc::new(std::sync::Barrier::new(2));
        let results = std::thread::scope(|scope| {
            let a = player.clone();
            let b = player.clone();
            let gate = barrier.clone();
            let first = scope.spawn(move || {
                gate.wait();
                a.replace(1, one)
            });
            let second = scope.spawn(move || {
                barrier.wait();
                b.replace(2, two)
            });
            [first.join().unwrap(), second.join().unwrap()]
        });
        assert_eq!(results.into_iter().filter(|ok| *ok).count(), 1);
    }
}

#[cfg(test)]
mod realtime_state_tests {
    use super::*;
    use codec::Codec;
    use std::time::Duration;
    #[derive(Default)]
    struct States(Mutex<Vec<bool>>);
    impl Events for States {
        fn playing(&self, value: bool) {
            self.0.lock().unwrap().push(value);
        }
    }
    #[tokio::test]
    async fn realtime_state_requires_audio_and_respects_owner() {
        let states = Arc::new(States::default());
        let mut player = Player::new(
            audio_stream::Config {
                device: "null".into(),
                ..Default::default()
            },
            TimeSync::idle(1),
        );
        player.events = states.clone();
        let stream = Stream::realtime(
            player.audio.clone(),
            StreamKey::ChaCha([7; 32]),
            Format {
                codec: Codec::Pcm {
                    frames_per_packet: 352,
                },
                sample_rate: 44100,
                channels: 2,
            },
            Arc::new(clock::NoTime),
        )
        .unwrap();
        let port = stream.data_port;
        player.replace(1, stream);
        let socket = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
        socket
            .send_to(b"invalid", ("127.0.0.1", port))
            .await
            .unwrap();
        tokio::time::sleep(Duration::from_millis(40)).await;
        assert!(
            states.0.lock().unwrap().is_empty(),
            "SETUP or invalid data must not announce playing"
        );
        let packet = rtp::AudioCipher::new(&[7; 32]).seal(
            &rtp::Header {
                marker: false,
                payload_type: 96,
                seq: 1,
                timestamp: 0,
                ssrc: 0,
            },
            &[0; 1408],
            1,
        );
        socket.send_to(&packet, ("127.0.0.1", port)).await.unwrap();
        tokio::time::timeout(Duration::from_secs(2), async {
            while states.0.lock().unwrap().is_empty() {
                tokio::task::yield_now().await;
            }
        })
        .await
        .unwrap();
        player.release(2);
        assert_eq!(*states.0.lock().unwrap(), vec![true]);
        player.release(1);
        player.release(1);
        assert_eq!(*states.0.lock().unwrap(), vec![true, false]);
    }

    #[test]
    fn play_accepts_content_location_header_and_seconds() {
        let mut req = Request::new("POST", "/play", "HTTP/1.1");
        req.headers
            .insert("Content-Type", "application/x-apple-binary-plist");
        req.headers
            .insert("Content-Location", "https://example.com/master.m3u8");
        let mut body = Dictionary::new();
        body.insert("Start-Position-Seconds".into(), Value::Real(12.5));
        req.body = write_plist(body);
        let (location, start) = parse_play_request(&req).unwrap();
        assert_eq!(location, "https://example.com/master.m3u8");
        assert_eq!(start, 12.5);
    }

    #[test]
    fn play_reads_body_location_and_text_parameters() {
        let mut req = Request::new("POST", "/play", "HTTP/1.1");
        req.headers
            .insert("Content-Type", "application/x-apple-binary-plist");
        let mut body = Dictionary::new();
        body.insert(
            "Content-Location".into(),
            Value::String("https://example.com/a.m3u8".into()),
        );
        body.insert("uuid".into(), Value::String("x".into()));
        req.body = write_plist(body);
        let (location, start) = parse_play_request(&req).unwrap();
        assert_eq!(location, "https://example.com/a.m3u8");
        assert_eq!(start, 0.0);

        let mut text = Request::new("POST", "/play", "HTTP/1.1");
        text.headers.insert("Content-Type", "text/parameters");
        text.body = b"Content-Location: https://example.com/b.m3u8\nStart-Position: 1.5\n".to_vec();
        assert_eq!(
            parse_play_request(&text).unwrap(),
            ("https://example.com/b.m3u8".into(), 1.5)
        );

        let mut bad = Request::new("POST", "/play", "HTTP/1.1");
        bad.headers.insert("Content-Type", "application/json");
        assert_eq!(parse_play_request(&bad), Err(400));
    }

    #[test]
    fn playback_info_reflects_state() {
        let xml = String::from_utf8(playback_info_xml(120.0, 3.5, 1.0, true)).unwrap();
        assert!(xml.contains("<key>duration</key><real>120</real>"));
        assert!(xml.contains("<key>position</key><real>3.5</real>"));
        assert!(xml.contains("<key>rate</key><real>1</real>"));
        assert!(xml.contains("<key>readyToPlay</key><true/>"));
        let idle = String::from_utf8(playback_info_xml(0.0, 0.0, 0.0, false)).unwrap();
        assert!(idle.contains("<key>readyToPlay</key><false/>"));
    }

    #[test]
    fn property_plists_carry_zero_error() {
        let value = rtsp::plist::parse(&write_plist(error_plist())).unwrap();
        assert_eq!(
            value
                .into_dictionary()
                .unwrap()
                .get("errorCode")
                .and_then(Value::as_signed_integer),
            Some(0)
        );
    }
}

/// Связь соединений по `sessionUUID` и явное назначение сессии.
///
/// Проверено только синтетическими SETUP: реальный отправитель этих полей в
/// таком виде не присылал.
#[cfg(test)]
mod session_tests {
    use super::*;

    struct NoGroup;

    impl SessionGroup for NoGroup {
        fn set_group(&self, _owner: u64, _group: Option<String>) {}
    }

    fn local() -> IpAddr {
        "127.0.0.1".parse().unwrap()
    }

    fn config() -> audio_stream::Config {
        audio_stream::Config {
            device: "null".into(),
            ..Default::default()
        }
    }

    fn context(player: &Arc<Player>) -> MediaContext {
        MediaContext {
            player: player.clone(),
            #[cfg(feature = "mirroring")]
            mirror: None,
            #[cfg(feature = "hls")]
            hls: None,
            #[cfg(feature = "hls")]
            fcup: None,
            remote: Remote::default(),
            mrp: None,
            pairing_id: "test".into(),
            session_group: Arc::new(NoGroup),
        }
    }

    fn media(ctx: &MediaContext, peer: &str) -> Media {
        Media::new(ctx, local(), peer.parse().unwrap())
    }

    fn respond(media: &mut Media, method: &str, body: Dictionary) -> Response {
        let mut req = Request::new(method, "rtsp://127.0.0.1/1", "RTSP/1.0");
        req.headers
            .insert("Content-Type", "application/x-apple-binary-plist");
        req.body = write_plist(body);
        media
            .handle(&req)
            .expect("SETUP обрабатывается медиачастью")
    }

    /// SETUP потока типа 103 (буферизованный звук): нужен только `shk`.
    fn stream_body(shk: u8, extra: &[(&str, Value)]) -> Dictionary {
        let mut stream = Dictionary::new();
        stream.insert("type".into(), Value::Integer(103.into()));
        stream.insert("shk".into(), Value::Data(vec![shk; 32]));
        let mut body = Dictionary::new();
        body.insert(
            "streams".into(),
            Value::Array(vec![Value::Dictionary(stream)]),
        );
        for (key, value) in extra {
            body.insert((*key).into(), value.clone());
        }
        body
    }

    fn initial(session_uuid: &str, declared: Option<bool>) -> Dictionary {
        let mut body = Dictionary::new();
        body.insert("sessionUUID".into(), Value::String(session_uuid.into()));
        if let Some(declared) = declared {
            body.insert("isScreenMirroringSession".into(), Value::Boolean(declared));
        }
        body
    }

    #[test]
    fn registry_attaches_only_the_same_peer_and_releases_by_owner() {
        let registry = SessionRegistry::default();
        let peer: IpAddr = "10.0.0.2".parse().unwrap();
        let other: IpAddr = "10.0.0.9".parse().unwrap();
        assert_eq!(registry.claim("A1B2", 1, peer, None), Claim::Owner);
        assert_eq!(
            registry.claim("A1B2", 2, peer, Some(true)),
            Claim::Attached(1)
        );
        // Назначение запомнилось, даже если его прислало второе соединение.
        assert_eq!(registry.screen_mirroring("A1B2"), Some(true));
        assert_eq!(registry.claim("A1B2", 3, other, None), Claim::Foreign(1));
        registry.release("A1B2", 3);
        registry.release("A1B2", 2);
        assert_eq!(registry.len(), 1, "снимает только владелец");
        registry.release("A1B2", 1);
        assert!(registry.is_empty());
        assert_eq!(registry.claim("A1B2", 4, other, None), Claim::Owner);
    }

    #[test]
    fn setup_reads_session_uuid_and_declared_purpose() {
        let player = Arc::new(Player::new(config(), TimeSync::idle(1)));
        let ctx = context(&player);
        let mut first = media(&ctx, "10.0.0.2");
        assert_eq!(
            respond(&mut first, "SETUP", initial("a1b2", Some(true))).status,
            200
        );
        assert_eq!(first.session_uuid(), Some("A1B2"), "UUID нормализован");
        assert_eq!(first.is_screen_mirroring(), Some(true));

        // Второе соединение того же отправителя: флага нет, значение берётся
        // из общей записи сессии.
        let mut second = media(&ctx, "10.0.0.2");
        assert_eq!(
            respond(&mut second, "SETUP", initial("A1B2", None)).status,
            200
        );
        assert_eq!(second.id, first.id);
        assert_eq!(second.session_uuid(), Some("A1B2"));
        assert_eq!(second.is_screen_mirroring(), Some(true));
    }

    #[test]
    fn another_peer_does_not_take_over_the_session() {
        let player = Arc::new(Player::new(config(), TimeSync::idle(1)));
        let ctx = context(&player);
        let mut first = media(&ctx, "10.0.0.2");
        assert_eq!(
            respond(&mut first, "SETUP", initial("A1B2", None)).status,
            200
        );

        let mut intruder = media(&ctx, "10.0.0.9");
        assert_eq!(
            respond(&mut intruder, "SETUP", initial("A1B2", None)).status,
            200
        );
        assert_ne!(intruder.id, first.id);
        assert_eq!(intruder.session_uuid(), None, "чужой UUID не присвоен");
    }

    #[tokio::test]
    async fn stream_setup_on_a_second_connection_joins_the_session() {
        let mut player = Player::new(config(), TimeSync::idle(1));
        player.ownership = Ownership::Reject;
        let player = Arc::new(player);
        let ctx = context(&player);
        let mut first = media(&ctx, "10.0.0.2");
        assert_eq!(
            respond(&mut first, "SETUP", initial("A1B2", None)).status,
            200
        );
        assert_eq!(
            respond(&mut first, "SETUP", stream_body(7, &[])).status,
            200
        );

        // Новое соединение без initial SETUP: без UUID политика Reject
        // ответила бы 409, с UUID это та же сессия.
        let mut second = media(&ctx, "10.0.0.2");
        let joined = respond(
            &mut second,
            "SETUP",
            stream_body(9, &[("sessionUUID", Value::String("a1b2".into()))]),
        );
        assert_eq!(joined.status, 200);
        assert_eq!(second.id, first.id);
        assert_eq!(second.is_screen_mirroring(), Some(false), "только звук");

        // Контроль: соединение без UUID остаётся вторым отправителем.
        let mut stranger = media(&ctx, "10.0.0.3");
        assert_eq!(
            respond(&mut stranger, "SETUP", stream_body(11, &[])).status,
            409
        );
    }

    #[tokio::test]
    async fn declared_purpose_wins_over_stream_types() {
        let player = Arc::new(Player::new(config(), TimeSync::idle(1)));
        let ctx = context(&player);
        let mut session = media(&ctx, "10.0.0.2");
        assert_eq!(
            respond(&mut session, "SETUP", initial("A1B2", Some(true))).status,
            200
        );
        // Потоки только звуковые: из типов вышло бы false, объявление — true.
        assert_eq!(
            respond(&mut session, "SETUP", stream_body(7, &[])).status,
            200
        );
        assert_eq!(session.is_screen_mirroring(), Some(true));
    }
}
