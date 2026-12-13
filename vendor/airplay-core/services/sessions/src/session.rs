//! Одно соединение с отправителем на порту 7000: RTSP-запросы, сопряжение,
//! переход на шифрованный канал. Без ввода-вывода — байты на вход и выход.

use std::net::{IpAddr, SocketAddr};
use std::sync::Arc;

use anyhow::Result;
use crypto::Channel;
use crypto::kdf::ControlKeys;
use device::DeviceInfo;
use pair::hap::{PairSetup, PairVerify, SetupOutcome, VerifyOutcome};
use pair::legacy::{LegacyOutcome, LegacyServer};
use pair::{Identity, PairingStore};
use rtsp::{Request, Response};
use tracing::{debug, info, warn};

use media::control::{MrpService, Remote};
#[cfg(feature = "hls")]
use media::hls::HlsOptions;
use media::rx::{Media, MediaContext, Player, SessionGroup};

const PUBLIC: &str = "ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, GET_PARAMETER, SET_PARAMETER, POST, PUT, DELETE, GET";
pub(crate) const BPLIST: &str = "application/x-apple-binary-plist";
pub(crate) const OCTETS: &str = "application/octet-stream";

/// Общее для всех соединений.
pub struct Context {
    pub identity: Identity,
    pub device: DeviceInfo,
    pub store: Box<dyn PairingStore>,
    /// PIN для постоянного HAP-сопряжения.
    pub pin: String,
    /// Только постоянное сопряжение по PIN, без transient.
    pub require_pin: bool,
    pub player: Arc<Player>,
    /// Объявление в Bonjour; обновляется, когда меняется состояние сопряжения.
    pub mdns: std::sync::Mutex<Option<mdns::Advertiser>>,
    pub port: u16,
    /// Зеркалирование экрана: куда отдавать видео.
    #[cfg(feature = "mirroring")]
    pub mirror: Option<mirror::VideoSinkFactory>,
    /// URL-cast output; only configured by hosts with a video renderer.
    #[cfg(feature = "hls")]
    pub hls: Option<HlsOptions>,
    /// FCUP playlist exchange shared by every connection.
    #[cfg(feature = "hls")]
    pub fcup: Option<Arc<media::hls::Fcup>>,
    /// Команды отправителю.
    pub remote: Remote,
    /// Кто разбирает канал потока 130; `None` — поток только регистрируется.
    pub mrp: Option<MrpService>,
    /// `groupUUID` текущей сессии отправителя: идёт в `gid`, как у shairport-sync.
    pub session_group: std::sync::Mutex<Option<String>>,
    pub session_group_owner: std::sync::Mutex<Option<u64>>,
    /// Приём фотографий; `None` — профиль выключен и `/photo` отвечает 501.
    /// Возможность не объявляется в TXT до проверки с iPhone.
    pub photo: Option<Arc<crate::photo::Service>>,
}

impl Context {
    pub fn services(&self) -> Vec<mdns::Service> {
        let device = self.device();
        let mut services = vec![mdns::Service {
            service_type: mdns::AIRPLAY,
            instance: device.name.clone(),
            port: self.port,
            txt: device.airplay_txt(),
        }];
        if device.raop {
            services.push(mdns::Service {
                service_type: mdns::RAOP,
                instance: device.raop_instance(),
                port: self.port,
                txt: device.raop_txt(),
            });
        }
        services
    }

    /// После первого сопряжения в режиме PIN меняются флаги: объявим заново.
    fn paired(&self) {
        if !self.require_pin {
            return;
        }
        let services = self.services();
        if let Some(adv) = self.mdns.lock().unwrap_or_else(|e| e.into_inner()).as_mut()
            && let Err(e) = adv.update(services)
        {
            warn!("Bonjour: {e}");
        }
    }

    /// Сессия отправителя началась (`Some(groupUUID)`) или закончилась:
    /// `gid` в Bonjour, `/info` и карточке меняется, как у shairport-sync.
    pub fn set_session_group(&self, group: Option<String>) {
        {
            let mut current = self.session_group.lock().unwrap_or_else(|e| e.into_inner());
            if *current == group {
                return;
            }
            *current = group.clone();
        }
        if let Some(MrpService::Handler(handler)) = &self.mrp {
            handler.route(group);
        }
        let services = self.services();
        if let Some(adv) = self.mdns.lock().unwrap_or_else(|e| e.into_inner()).as_mut()
            && let Err(e) = adv.update(services)
        {
            warn!("Bonjour: {e}");
        }
    }

    /// Описание приёмника с флагами по текущему состоянию сопряжения.
    pub fn device(&self) -> DeviceInfo {
        let mut d = self.device.clone();
        d.group = self
            .session_group
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone();
        if self.require_pin {
            d.require_pin(!self.store.is_empty());
        }
        d
    }
}

impl Context {
    /// Контекст без Bonjour, сопряжения и вывода — для тестов адаптеров.
    ///
    /// Поля, которые зависят от фич (`mirror`, `hls`), остаются пустыми,
    /// поэтому вызывающий не должен повторять cfg-условия чужого крейта.
    pub fn for_test(
        identity: Identity,
        device: DeviceInfo,
        store: Box<dyn PairingStore>,
        pin: impl Into<String>,
        require_pin: bool,
        player: Arc<Player>,
    ) -> Self {
        Self {
            identity,
            device,
            store,
            pin: pin.into(),
            require_pin,
            player,
            mdns: std::sync::Mutex::new(None),
            port: 0,
            #[cfg(feature = "mirroring")]
            mirror: None,
            #[cfg(feature = "hls")]
            hls: None,
            #[cfg(feature = "hls")]
            fcup: None,
            remote: Default::default(),
            mrp: None,
            session_group: Default::default(),
            session_group_owner: Default::default(),
            photo: None,
        }
    }
}

/// Сессия отправителя сообщает о начале и конце группы объявлению и карточке.
impl SessionGroup for Context {
    fn set_group(&self, owner: u64, group: Option<String>) {
        let mut current = self
            .session_group_owner
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        if group.is_some() {
            *current = Some(owner);
            self.set_session_group(group);
        } else if *current == Some(owner) {
            *current = None;
            self.set_session_group(None);
        }
    }
}

pub struct Session {
    ctx: Arc<Context>,
    photo_owner: u64,
    peer: String,
    /// Сырые байты из сокета (шифротекст, если канал зашифрован).
    wire: Vec<u8>,
    /// Открытый текст, ожидающий разбора в запросы.
    plain: Vec<u8>,
    channel: Option<Channel>,
    setup: Option<PairSetup>,
    verify: Option<PairVerify>,
    legacy: Option<LegacyServer>,
    media: Media,
    /// На этом соединении открыт PTTH-канал событий (`POST /reverse`).
    reverse: bool,
}

impl Session {
    pub fn new(ctx: Arc<Context>, peer: SocketAddr, local: IpAddr) -> Self {
        let media_ctx = MediaContext {
            player: ctx.player.clone(),
            #[cfg(feature = "mirroring")]
            mirror: ctx.mirror.clone(),
            #[cfg(feature = "hls")]
            hls: ctx.hls.clone(),
            #[cfg(feature = "hls")]
            fcup: ctx.fcup.clone(),
            remote: ctx.remote.clone(),
            mrp: ctx.mrp.clone(),
            pairing_id: ctx.device.pairing_id.clone(),
            session_group: ctx.clone(),
        };
        Self {
            photo_owner: {
                static NEXT: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(1);
                NEXT.fetch_add(1, std::sync::atomic::Ordering::Relaxed)
            },
            media: Media::new(&media_ctx, local, peer.ip()),
            peer: peer.to_string(),
            ctx,
            wire: Vec::new(),
            plain: Vec::new(),
            channel: None,
            setup: None,
            verify: None,
            legacy: None,
            reverse: false,
        }
    }

    #[cfg(test)]
    fn encrypted(&self) -> bool {
        self.channel.is_some()
    }

    /// Есть недочитанное сообщение: заголовок или тело пришли не целиком.
    /// По этому признаку [`super::serve`] ограничивает ожидание хвоста.
    pub fn pending_request(&self) -> bool {
        !self.wire.is_empty() || !self.plain.is_empty()
    }

    /// Принимает байты из сокета, дописывает в `out` то, что нужно отправить.
    pub fn on_data(&mut self, data: &[u8], out: &mut Vec<u8>) -> Result<()> {
        self.wire.extend_from_slice(data);
        loop {
            match &mut self.channel {
                Some(ch) => ch.open(&mut self.wire, &mut self.plain)?,
                None => self.plain.append(&mut self.wire),
            }
            let Some(req) = rtsp::decode_request(&mut self.plain)? else {
                return Ok(());
            };
            let request_clock = self.ctx.player.time.selected_reading();
            let request_local = clock::now_ns();
            // Трасса пишется до и после обработчика, чтобы в одном прогоне
            // были видны и запрос, и фактический статус ответа.
            let traced_at = std::time::Instant::now();
            media::wire::request("core", &req, &self.peer);
            let (mut resp, keys) = self.handle(&req);
            if let Some(reading) = request_clock
                && self
                    .ctx
                    .player
                    .time
                    .selected_reading()
                    .is_some_and(|end| end.domain() == reading.domain())
            {
                resp.headers.insert(
                    "X-Apple-RequestReceivedTimestamp",
                    (reading.ns() / 1_000_000).to_string(),
                );
                resp.headers.insert(
                    "X-Apple-ProcessingTime",
                    (clock::now_ns().saturating_sub(request_local) / 1_000_000).to_string(),
                );
            }
            resp.headers.insert(
                "Server",
                format!("AirTunes/{}", self.ctx.device.source_version),
            );
            media::wire::response("core", &req, &resp, traced_at.elapsed());
            let mut bytes = Vec::new();
            resp.encode(&mut bytes);
            match &mut self.channel {
                Some(ch) => ch.seal(&bytes, out)?,
                None => out.extend_from_slice(&bytes),
            }
            if let Some(keys) = keys {
                // Ответ на последний шаг сопряжения ушёл открытым текстом,
                // всё дальше — по шифрованному каналу, в том числе то, что
                // уже лежит в буфере.
                self.channel = Some(Channel::new(keys));
                self.wire = std::mem::take(&mut self.plain);
                info!(peer = %self.peer, "канал зашифрован");
                media::wire::state("core", None, "plain", "encrypted", "pair.complete");
            }
        }
    }

    fn handle(&mut self, req: &Request) -> (Response, Option<ControlKeys>) {
        debug!(peer = %self.peer, "{} {}", req.method, req.uri);
        match (req.method.as_str(), req.path()) {
            ("OPTIONS", _) => {
                let mut resp = Response::to(req, 200);
                resp.headers.insert("Public", PUBLIC);
                (resp, None)
            }
            ("GET", "/info") => {
                // Карточка, которую читает отправитель: фиксируем, что именно
                // мы объявили, иначе C-03/C-04/U-01 нечем проверить.
                let device = self.ctx.device();
                media::wire::emit(
                    "core",
                    "info.card",
                    None,
                    &[
                        (
                            "features",
                            media::wire::Val::str(format!("0x{:X}", device.features.0)),
                        ),
                        ("features_txt", media::wire::Val::str(device.features.to_txt())),
                        (
                            "status_flags",
                            media::wire::Val::U64(device.status_flags as u64),
                        ),
                        ("model", media::wire::Val::str(device.model.clone())),
                        (
                            "srcvers",
                            media::wire::Val::str(device.source_version.clone()),
                        ),
                        (
                            "accessory_type",
                            media::wire::Val::U64(device.accessory_type.unwrap_or(0)),
                        ),
                    ],
                );
                (
                    Response::to(req, 200)
                        .with_body(BPLIST, device.info_plist_for(Some(&self.peer))),
                    None,
                )
            }
            // `/info` — карточка и qualifier; `/server-info` — плоский ответ
            // для video-ветки после pair-verify (openairplay airplay-spec).
            ("GET", "/server-info") => (self.server_info(req), None),
            ("POST", "/reverse") => {
                self.reverse = true;
                let mut resp = Response::to(req, 101);
                resp.headers.insert("Upgrade", "PTTH/1.0");
                resp.headers.insert("Connection", "Upgrade");
                (resp, None)
            }
            ("POST", "/pair-pin-start") => {
                info!(peer = %self.peer, "запрошен PIN для сопряжения");
                (Response::to(req, 200), None)
            }
            ("POST", "/pair-setup") if req.body.len() == 32 => (self.legacy_setup(req), None),
            ("POST", "/pair-setup") => self.hap_setup(req),
            ("POST", "/pair-verify") if is_legacy_verify(req) => (self.legacy_verify(req), None),
            ("POST", "/pair-verify") => self.hap_verify(req),
            ("ANNOUNCE", _) if self.ctx.require_pin && self.channel.is_none() => {
                (Response::to(req, 403), None)
            }
            ("PUT" | "DELETE", "/photo") if self.ctx.require_pin && self.channel.is_none() => {
                (Response::to(req, 403), None)
            }
            ("POST", "/stop") if self.ctx.require_pin && self.channel.is_none() => {
                (Response::to(req, 403), None)
            }
            ("PUT", "/photo") => (self.photo_put(req), None),
            ("DELETE", "/photo") => (self.photo_delete(req), None),
            ("GET", "/slideshow-features") => (self.slideshow_features(req), None),

            ("POST", "/stop") => {
                if let Some(photo) = &self.ctx.photo {
                    let mut owner = photo.owner.lock().unwrap_or_else(|e| e.into_inner());
                    if *owner == Some(self.photo_owner) {
                        photo.clear();
                        *owner = None;
                    }
                }
                (
                    self.media
                        .handle(req)
                        .unwrap_or_else(|| Response::to(req, 200)),
                    None,
                )
            }
            _ => {
                if let Some(resp) = self.media.handle(req) {
                    if req.method.eq_ignore_ascii_case("TEARDOWN")
                        && let Some(photo) = &self.ctx.photo
                    {
                        let mut owner = photo.owner.lock().unwrap_or_else(|e| e.into_inner());
                        if *owner == Some(self.photo_owner) {
                            photo.clear();
                            *owner = None;
                        }
                    }
                    return (resp, None);
                }
                warn!(peer = %self.peer, "ещё не поддерживается: {} {}", req.method, req.uri);
                (Response::to(req, 501), None)
            }
        }
    }

    /// `GET /server-info`: the flat video-channel card. UxPlay returns the
    /// fixed 0x27F mask here (video, photo, FairPlay, video volume, HLS,
    /// slideshow, audio) plus macAddress/osBuildVersion/vv; an iPhone uses
    /// this card to decide whether the HLS reverse channel can be opened.
    fn server_info(&self, req: &Request) -> Response {
        let device = self.ctx.device();
        let body = format!(
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>
<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">
<plist version=\"1.0\"><dict><key>deviceid</key><string>{}</string><key>macAddress</key><string>{}</string><key>features</key><integer>639</integer><key>model</key><string>{}</string><key>osBuildVersion</key><string>12B435</string><key>protovers</key><string>{}</string><key>srcvers</key><string>{}</string><key>vv</key><integer>2</integer></dict></plist>",
            xml_escape(&device.device_id),
            xml_escape(&device.device_id),
            xml_escape(&device.model),
            DeviceInfo::PROTOCOL_VERSION,
            xml_escape(&device.source_version),
        );
        Response::to(req, 200).with_body("text/x-apple-plist+xml", body.into_bytes())
    }

    /// Сокет переходит в режим событий; транспорт удерживает его после 101.
    pub fn take_reverse(&mut self) -> bool {
        std::mem::take(&mut self.reverse)
    }

    fn hap_setup(&mut self, req: &Request) -> (Response, Option<ControlKeys>) {
        let ctx = self.ctx.clone();
        let setup = self.setup.get_or_insert_with(|| {
            let setup = PairSetup::new(ctx.identity.clone(), ctx.pin.clone());
            if ctx.require_pin {
                setup.without_transient()
            } else {
                setup
            }
        });
        match setup.handle(&req.body, ctx.store.as_ref()) {
            Ok(SetupOutcome::Continue(body)) => {
                (Response::to(req, 200).with_body(OCTETS, body), None)
            }
            Ok(SetupOutcome::Transient {
                reply,
                keys,
                shared,
            }) => {
                info!(peer = %self.peer, "transient-сопряжение выполнено");
                self.media.set_shared(shared);
                self.setup = None;
                (Response::to(req, 200).with_body(OCTETS, reply), Some(keys))
            }
            Ok(SetupOutcome::Paired {
                reply,
                controller_id,
            }) => {
                info!(peer = %self.peer, controller = %String::from_utf8_lossy(&controller_id), "сопряжение по PIN выполнено");
                self.setup = None;
                ctx.paired();
                (Response::to(req, 200).with_body(OCTETS, reply), None)
            }
            Ok(SetupOutcome::Rejected(reply)) => {
                warn!(peer = %self.peer, "pair-setup отклонён: неверный PIN или подпись");
                self.setup = None;
                (Response::to(req, 200).with_body(OCTETS, reply), None)
            }
            Err(e) => {
                warn!(peer = %self.peer, "pair-setup: {e}");
                self.setup = None;
                (Response::to(req, 400), None)
            }
        }
    }

    fn hap_verify(&mut self, req: &Request) -> (Response, Option<ControlKeys>) {
        let ctx = self.ctx.clone();
        let verify = self
            .verify
            .get_or_insert_with(|| PairVerify::new(ctx.identity.clone()));
        match verify.handle(&req.body, ctx.store.as_ref()) {
            Ok(VerifyOutcome::Continue(body)) => {
                (Response::to(req, 200).with_body(OCTETS, body), None)
            }
            Ok(VerifyOutcome::Verified {
                reply,
                keys,
                shared,
            }) => {
                info!(peer = %self.peer, "pair-verify выполнен");
                self.media.set_shared(shared.to_vec());
                self.verify = None;
                (Response::to(req, 200).with_body(OCTETS, reply), Some(keys))
            }
            Ok(VerifyOutcome::Rejected(reply)) => {
                warn!(peer = %self.peer, "pair-verify отклонён: контроллер не сопряжён");
                self.verify = None;
                (Response::to(req, 200).with_body(OCTETS, reply), None)
            }
            Err(e) => {
                warn!(peer = %self.peer, "pair-verify: {e}");
                self.verify = None;
                (Response::to(req, 400), None)
            }
        }
    }

    /// `PUT /photo`: тело — JPEG/PNG, ключ и переход в заголовках.
    fn photo_put(&self, req: &Request) -> Response {
        let Some(photo) = &self.ctx.photo else {
            return Response::to(req, 501);
        };
        let mut owner = photo.owner.lock().unwrap_or_else(|e| e.into_inner());
        let asset = req.headers.get("X-Apple-AssetKey").unwrap_or_default();
        let transition = req.headers.get("X-Apple-Transition");
        let action = req
            .headers
            .get("X-Apple-AssetAction")
            .unwrap_or_default()
            .to_ascii_lowercase();
        if owner.is_some_and(|current| current != self.photo_owner) {
            return Response::to(req, 403);
        }
        let result = if action == "displaycached" {
            photo.display_cached(asset, transition)
        } else {
            photo.put(asset, transition, &req.body, action == "cacheonly")
        };
        match result {
            Ok(()) => {
                *owner = Some(self.photo_owner);
                Response::to(req, 200)
            }
            Err(error) => {
                debug!(peer = %self.peer, "photo: {}", error.message());
                Response::to(req, error.status())
            }
        }
    }

    fn photo_delete(&self, req: &Request) -> Response {
        let Some(photo) = &self.ctx.photo else {
            return Response::to(req, 501);
        };
        let owner = photo.owner.lock().unwrap_or_else(|e| e.into_inner());
        if *owner != Some(self.photo_owner) {
            return Response::to(req, 403);
        }
        let asset = req
            .headers
            .get("X-Apple-AssetKey")
            .map(str::to_owned)
            .or_else(|| {
                req.uri
                    .split_once("asset=")
                    .map(|(_, value)| value.split('&').next().unwrap_or(value).to_owned())
            })
            .unwrap_or_default();
        if asset.is_empty() {
            return Response::to(req, 400);
        }
        if photo.remove(&asset) {
            Response::to(req, 200)
        } else {
            Response::to(req, 412)
        }
    }

    /// Минимальный список переходов; сам слайд-шоу не запускаем.
    fn slideshow_features(&self, req: &Request) -> Response {
        let body = r#"<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict><key>transitions</key><array>
<string>None</string><string>Dissolve</string><string>SlideLeft</string><string>SlideRight</string>
</array></dict></plist>"#;
        Response::to(req, 200).with_body("text/x-apple-plist+xml", body.as_bytes().to_vec())
    }

    fn legacy_setup(&mut self, req: &Request) -> Response {
        let ctx = self.ctx.clone();
        let legacy = self
            .legacy
            .get_or_insert_with(|| LegacyServer::new(ctx.identity.clone()));
        match legacy.pair_setup(&req.body) {
            Ok(body) => Response::to(req, 200).with_body(OCTETS, body),
            Err(e) => {
                warn!(peer = %self.peer, "legacy pair-setup: {e}");
                Response::to(req, 400)
            }
        }
    }

    fn legacy_verify(&mut self, req: &Request) -> Response {
        let ctx = self.ctx.clone();
        let legacy = self
            .legacy
            .get_or_insert_with(|| LegacyServer::new(ctx.identity.clone()));
        match legacy.pair_verify(&req.body) {
            Ok(LegacyOutcome::Continue(body)) => Response::to(req, 200).with_body(OCTETS, body),
            Ok(LegacyOutcome::Verified { shared }) => {
                info!(peer = %self.peer, "legacy pair-verify выполнен");
                #[cfg(feature = "mirroring")]
                self.media.set_legacy_shared(shared);
                #[cfg(not(feature = "mirroring"))]
                let _ = shared;
                Response::to(req, 200)
            }
            Err(e) => {
                warn!(peer = %self.peer, "legacy pair-verify: {e}");
                Response::to(req, 403)
            }
        }
    }
}

impl Drop for Session {
    fn drop(&mut self) {
        if let Some(photo) = &self.ctx.photo {
            let mut owner = photo.owner.lock().unwrap_or_else(|e| e.into_inner());
            if *owner == Some(self.photo_owner) {
                photo.clear();
                *owner = None;
            }
        }
    }
}

/// Legacy pair-verify: 68 байт, первые 4 — флаг шага и три нуля, без
/// заголовка `X-Apple-HKP`, который ставят клиенты HAP.
fn xml_escape(value: &str) -> String {
    value
        .replace('&', "&amp;")
        .replace('<', "&lt;")
        .replace('>', "&gt;")
        .replace('"', "&quot;")
        .replace('\'', "&apos;")
}

fn is_legacy_verify(req: &Request) -> bool {
    req.headers.get("X-Apple-HKP").is_none()
        && req.body.len() == 68
        && req.body[1..4] == [0, 0, 0]
        && req.body[0] <= 1
}

#[cfg(test)]
mod tests {
    use super::*;
    use crypto::kdf::ControlKeys;
    use device::Features;
    use pair::MemoryStore;
    use pair::hap::{ControllerSetup, ControllerVerify};
    use pair::legacy::LegacyClient;

    fn ctx() -> Arc<Context> {
        let identity = Identity::from_seed("acc-uuid", &[5; 32]);
        Arc::new(Context {
            device: DeviceInfo {
                name: "Тест".into(),
                device_id: "02:00:00:00:00:01".into(),
                model: "AirPlay".into(),
                accessory_type: None,
                features: Features::AUDIO_RECEIVER,
                status_flags: 4,
                pairing_id: identity.pairing_id.clone(),
                public_key: identity.public_key(),
                source_version: "366.0".into(),
                display: None,
                audio_only_ui: false,
                group: None,
                pgid: "00000000-0000-4000-8000-000000000000".into(),
                enclosure_color: None,
                raop: true,
            },
            identity,
            store: Box::new(MemoryStore::default()),
            pin: "1234".into(),
            require_pin: false,
            mdns: std::sync::Mutex::new(None),
            port: 7000,
            #[cfg(feature = "mirroring")]
            mirror: None,
            #[cfg(feature = "hls")]
            hls: None,
            #[cfg(feature = "hls")]
            fcup: None,
            remote: Default::default(),
            mrp: None,
            session_group: Default::default(),
            session_group_owner: Default::default(),
            photo: None,
            player: Arc::new(Player::new(
                audio_stream::Config {
                    device: "null".into(),
                    ..Default::default()
                },
                timesync::TimeSync::idle(1),
            )),
        })
    }

    /// Минимальный клиент поверх сессии: отправляет запрос, читает ответ.
    struct Client {
        session: Session,
        channel: Option<Channel>,
        cseq: u32,
    }

    impl Client {
        fn new(ctx: Arc<Context>) -> Self {
            Self {
                session: Session::new(
                    ctx,
                    "127.0.0.1:50000".parse().unwrap(),
                    IpAddr::from([127, 0, 0, 1]),
                ),
                channel: None,
                cseq: 0,
            }
        }

        fn call(
            &mut self,
            method: &str,
            uri: &str,
            headers: &[(&str, &str)],
            body: Vec<u8>,
        ) -> Response {
            self.cseq += 1;
            let mut req = Request::new(method, uri, "RTSP/1.0");
            req.headers.insert("CSeq", self.cseq.to_string());
            for (k, v) in headers {
                req.headers.insert(*k, *v);
            }
            req.body = body;
            let mut bytes = Vec::new();
            req.encode(&mut bytes);
            let mut wire = Vec::new();
            match &mut self.channel {
                Some(ch) => ch.seal(&bytes, &mut wire).unwrap(),
                None => wire = bytes,
            }
            let mut out = Vec::new();
            self.session.on_data(&wire, &mut out).unwrap();
            let mut plain = Vec::new();
            match &mut self.channel {
                Some(ch) => ch.open(&mut out, &mut plain).unwrap(),
                None => plain = out,
            }
            let resp = rtsp::decode_response(&mut plain)
                .unwrap()
                .expect("полный ответ");
            assert_eq!(
                resp.headers.get("CSeq"),
                Some(self.cseq.to_string().as_str())
            );
            resp
        }

        fn encrypt(&mut self, keys: ControlKeys) {
            self.channel = Some(Channel::new(keys));
        }
    }

    #[test]
    fn info_is_a_binary_plist() {
        let mut c = Client::new(ctx());
        let resp = c.call("GET", "/info", &[], vec![]);
        assert_eq!(resp.status, 200);
        let v = plist::Value::from_reader(std::io::Cursor::new(resp.body)).unwrap();
        assert_eq!(v.as_dictionary().unwrap()["name"].as_string(), Some("Тест"));
    }

    /// Как iPhone: transient-сопряжение, SETUP сессии и буферизованного
    /// потока, шифрованный AAC по TCP, якорь, громкость, TEARDOWN.
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn buffered_audio_end_to_end() {
        use plist::{Dictionary, Value};
        use tokio::io::AsyncWriteExt;

        let ctx = ctx();
        let mut c = Client::new(ctx.clone());
        let mut setup = ControllerSetup::new(Identity::from_seed("ctl", &[6; 32]), "", true);
        let hkp = [("X-Apple-HKP", "4")];
        let m2 = c.call("POST", "/pair-setup", &hkp, setup.m1()).body;
        let m4 = c
            .call("POST", "/pair-setup", &hkp, setup.m3(&m2).unwrap())
            .body;
        c.encrypt(setup.check_m4(&m4).unwrap().unwrap());

        let to_plist = |d: Dictionary| {
            let mut out = Vec::new();
            Value::Dictionary(d).to_writer_binary(&mut out).unwrap();
            out
        };
        let reply = |r: Response| {
            assert_eq!(r.status, 200);
            plist::from_bytes::<Value>(&r.body)
                .unwrap()
                .into_dictionary()
                .unwrap()
        };

        // Сессия: открываем канал событий без начального updateInfo.
        let mut d = Dictionary::new();
        d.insert("timingProtocol".into(), "PTP".into());
        let session = reply(c.call("SETUP", "rtsp://x/1", &[], to_plist(d)));
        assert!(session.contains_key("timingPeerInfo"));
        let event_port = session["eventPort"].as_unsigned_integer().unwrap() as u16;
        let _events = tokio::net::TcpStream::connect(("127.0.0.1", event_port))
            .await
            .unwrap();

        // Поток AAC 44,1 кГц.
        let shk = [3u8; 32];
        let mut s = Dictionary::new();
        s.insert("type".into(), Value::Integer(103.into()));
        s.insert("shk".into(), Value::Data(shk.to_vec()));
        let mut d = Dictionary::new();
        d.insert("streams".into(), Value::Array(vec![s.into()]));
        let streams = reply(c.call("SETUP", "rtsp://x/1", &[], to_plist(d)));
        let stream = streams["streams"].as_array().unwrap()[0]
            .as_dictionary()
            .unwrap();
        let data_port = stream["dataPort"].as_unsigned_integer().unwrap() as u16;

        let frames = adts_frames(include_bytes!(
            "../../../crates/codec/tests/data/sine440.adts"
        ));
        let cipher = rtp::AudioCipher::new(&shk);
        let mut wire = Vec::new();
        for (i, f) in frames.iter().enumerate() {
            let h = rtp::Header {
                marker: false,
                payload_type: 0x67,
                seq: i as u16,
                timestamp: 1000 + i as u32 * 1024,
                ssrc: 0x1600_0000,
            };
            rtp::frame_buffered(&cipher.seal(&h, f, i as u64), &mut wire);
        }
        let mut data = tokio::net::TcpStream::connect(("127.0.0.1", data_port))
            .await
            .unwrap();
        data.write_all(&wire).await.unwrap();
        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(3);
        while ctx.player.active_packets() != Some(frames.len()) {
            assert!(std::time::Instant::now() < deadline, "пакеты не дошли");
            tokio::time::sleep(std::time::Duration::from_millis(10)).await;
        }

        assert_eq!(c.call("RECORD", "rtsp://x/1", &[], vec![]).status, 200);
        let volume = c.call(
            "SET_PARAMETER",
            "rtsp://x/1",
            &[("Content-Type", "text/parameters")],
            b"volume: -10.0\r\n".to_vec(),
        );
        assert_eq!(volume.status, 200);
        let mut d = Dictionary::new();
        d.insert("rate".into(), Value::Real(1.0));
        d.insert("rtpTime".into(), Value::Integer(1000.into()));
        d.insert("networkTimeSecs".into(), Value::Integer(1.into()));
        d.insert("networkTimeFrac".into(), Value::Integer(0.into()));
        d.insert("networkTimeTimelineID".into(), Value::Integer(42.into()));
        let anchor = c.call("SETRATEANCHORTIME", "rtsp://x/1", &[], to_plist(d));
        assert_eq!(anchor.status, 200);

        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(5);
        while ctx.player.active_packets() != Some(0) {
            assert!(std::time::Instant::now() < deadline, "звук не проигран");
            tokio::time::sleep(std::time::Duration::from_millis(20)).await;
        }
        assert_eq!(c.call("TEARDOWN", "rtsp://x/1", &[], vec![]).status, 200);
        assert_eq!(ctx.player.active_packets(), None);
    }

    fn adts_frames(mut data: &[u8]) -> Vec<&[u8]> {
        let mut frames = Vec::new();
        while data.len() > 7 && data[0] == 0xFF && data[1] & 0xF0 == 0xF0 {
            let len = ((data[3] as usize & 3) << 11)
                | ((data[4] as usize) << 3)
                | (data[5] as usize >> 5);
            let header = if data[1] & 1 == 0 { 9 } else { 7 };
            frames.push(&data[header..len]);
            data = &data[len..];
        }
        frames
    }

    #[tokio::test]
    async fn realtime_reply_reports_no_extra_fixed_render_interval() {
        let mut client = Client::new(ctx());
        let mut stream = plist::Dictionary::new();
        stream.insert("type".into(), 96u64.into());
        stream.insert("ct".into(), 1u64.into());
        stream.insert("sr".into(), 44_100u64.into());
        stream.insert("spf".into(), 352u64.into());
        stream.insert("latencyMin".into(), 11_025u64.into());
        stream.insert("shk".into(), plist::Value::Data(vec![7; 32]));
        let mut body = plist::Dictionary::new();
        body.insert("streams".into(), plist::Value::Array(vec![stream.into()]));
        let mut bytes = Vec::new();
        plist::Value::Dictionary(body)
            .to_writer_binary(&mut bytes)
            .unwrap();
        let response = client.call("SETUP", "rtsp://x/1", &[], bytes);
        assert_eq!(response.status, 200);
        let reply = plist::from_bytes::<plist::Value>(&response.body).unwrap();
        let stream = &reply.as_dictionary().unwrap()["streams"]
            .as_array()
            .unwrap()[0];
        assert_eq!(
            stream.as_dictionary().unwrap()["latencyMin"].as_unsigned_integer(),
            Some(0)
        );
        assert_eq!(
            client.call("TEARDOWN", "rtsp://x/1", &[], vec![]).status,
            200
        );
    }
    #[cfg(not(feature = "mirroring"))]
    #[tokio::test]
    async fn audio_build_rejects_video_setup_without_opening_a_stream() {
        let context = ctx();
        let mut client = Client::new(context.clone());
        let mut stream = plist::Dictionary::new();
        stream.insert("type".into(), plist::Value::Integer(110.into()));
        let mut body = plist::Dictionary::new();
        body.insert("streams".into(), plist::Value::Array(vec![stream.into()]));
        let mut encoded = Vec::new();
        plist::Value::Dictionary(body)
            .to_writer_binary(&mut encoded)
            .unwrap();
        let response = client.call("SETUP", "rtsp://x/1", &[], encoded);
        assert_eq!(response.status, 500);
        assert!(response.body.is_empty());
        assert_eq!(context.player.active_packets(), None);
        assert_eq!(context.device.features, device::Features::AUDIO_RECEIVER);
    }

    /// Видео сохраняется для проверки в тесте.
    #[cfg(feature = "mirroring")]
    #[derive(Default, Clone)]
    struct Recorded(Arc<std::sync::Mutex<Vec<Packet>>>);

    /// `true` — параметры декодера, `false` — кадр.
    #[cfg(feature = "mirroring")]
    type Packet = (bool, Vec<u8>);

    #[cfg(feature = "mirroring")]
    impl mirror::VideoSink for Recorded {
        fn config(&mut self, _codec: mirror::Codec, record: &[u8]) {
            self.0.lock().unwrap().push((true, record.to_vec()));
        }
        fn frame(&mut self, _pts_ns: u64, nals: &[u8]) {
            self.0.lock().unwrap().push((false, nals.to_vec()));
        }
    }

    /// Зеркалирование: FairPlay → SETUP с ekey и NTP → поток 110 → кадры,
    /// расшифрованные ключом, выведенным из ekey.
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    #[cfg(feature = "mirroring")]
    async fn mirroring_end_to_end() {
        use plist::{Dictionary, Value};
        use tokio::io::AsyncWriteExt;

        let recorded = Recorded::default();
        let sink = recorded.clone();
        let mut ctx = ctx();
        Arc::get_mut(&mut ctx).unwrap().mirror = Some(mirror::VideoSinkFactory::new(move |_| {
            Box::new(sink.clone())
        }));
        let mut c = Client::new(ctx);

        // FairPlay: векторы из тестов fairplay, ekey → 51e601d6...
        let mut m1 = [0u8; 16];
        m1[4] = 3;
        m1[14] = 1;
        assert_eq!(c.call("POST", "/fp-setup", &[], m1.to_vec()).status, 200);
        let mut keymsg = [0x41u8; 164];
        keymsg[..5].copy_from_slice(b"FPLY\x03");
        keymsg[12] = 1;
        assert_eq!(
            c.call("POST", "/fp-setup", &[], keymsg.to_vec()).status,
            200
        );
        let mut ekey = [0x42u8; 72];
        ekey[..4].copy_from_slice(b"FPLY");
        let aes: [u8; 16] = hex::decode("51e601d65942f9bd660b57bf98800cdf")
            .unwrap()
            .try_into()
            .unwrap();

        let to_plist = |d: Dictionary| {
            let mut out = Vec::new();
            Value::Dictionary(d).to_writer_binary(&mut out).unwrap();
            out
        };
        let mut d = Dictionary::new();
        d.insert("ekey".into(), Value::Data(ekey.to_vec()));
        d.insert("eiv".into(), Value::Data(vec![0; 16]));
        d.insert("timingProtocol".into(), "NTP".into());
        d.insert("timingPort".into(), Value::Integer(0.into()));
        let r = c.call("SETUP", "rtsp://x/1", &[], to_plist(d));
        assert_eq!(r.status, 200);
        let session = plist::from_bytes::<Value>(&r.body)
            .unwrap()
            .into_dictionary()
            .unwrap();
        assert!(session["timingPort"].as_unsigned_integer().unwrap() > 0);

        let id = 7_u64;
        let mut s = Dictionary::new();
        s.insert("type".into(), Value::Integer(110.into()));
        s.insert("streamConnectionID".into(), Value::Integer(id.into()));
        let mut d = Dictionary::new();
        d.insert("streams".into(), Value::Array(vec![s.into()]));
        let r = c.call("SETUP", "rtsp://x/1", &[], to_plist(d));
        assert_eq!(r.status, 200);
        let streams = plist::from_bytes::<Value>(&r.body)
            .unwrap()
            .into_dictionary()
            .unwrap();
        let port = streams["streams"].as_array().unwrap()[0]
            .as_dictionary()
            .unwrap()["dataPort"]
            .as_unsigned_integer()
            .unwrap() as u16;

        let packet = |kind: u16, body: &[u8]| {
            let mut p = vec![0u8; mirror::HEADER_LEN];
            p[0..4].copy_from_slice(&(body.len() as u32).to_le_bytes());
            p[4..6].copy_from_slice(&kind.to_le_bytes());
            p.extend_from_slice(body);
            p
        };
        let config = [
            1u8, 0x64, 0, 0x28, 0xFF, 0xE1, 0, 2, 0x67, 0x64, 1, 0, 1, 0x68,
        ];
        let frames: Vec<Vec<u8>> = vec![
            vec![0, 0, 0, 3, 0x65, 1, 2],
            vec![0, 0, 0, 20, 0x41].into_iter().chain(0..20).collect(),
        ];
        let (key, iv) = mirror::stream_key_iv(&aes, id);
        let mut cipher = crypto::ctr::aes128_ctr(&key, &iv);
        let mut wire = packet(1, &config);
        for f in &frames {
            let mut enc = f.clone();
            crypto::ctr::apply(&mut cipher, &mut enc);
            wire.extend(packet(0, &enc));
        }
        let mut conn = tokio::net::TcpStream::connect(("127.0.0.1", port))
            .await
            .unwrap();
        conn.write_all(&wire).await.unwrap();
        drop(conn);

        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(3);
        while recorded.0.lock().unwrap().len() < 3 {
            assert!(std::time::Instant::now() < deadline, "видео не дошло");
            tokio::time::sleep(std::time::Duration::from_millis(10)).await;
        }
        let got = recorded.0.lock().unwrap().clone();
        assert_eq!(got[0], (true, config.to_vec()));
        assert_eq!(got[1], (false, frames[0].clone()));
        assert_eq!(got[2], (false, frames[1].clone()));
    }

    /// Пульт: команды уходят отправителю по каналу событий, канал MRP
    /// (поток 130) расшифровывается и пересылается в службу MRP.
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn remote_control_end_to_end() {
        use media::control::{Command, Remote};
        use plist::{Dictionary, Value};
        use tokio::io::{AsyncReadExt, AsyncWriteExt};

        let backend = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let remote = Remote::new();
        let mut ctx = ctx();
        {
            let c = Arc::get_mut(&mut ctx).unwrap();
            c.mrp = Some(media::control::MrpService::Bridge(
                backend.local_addr().unwrap(),
            ));
            c.remote = remote.clone();
        }
        let mut c = Client::new(ctx);
        let mut setup = ControllerSetup::new(Identity::from_seed("ctl", &[6; 32]), "", true);
        let hkp = [("X-Apple-HKP", "4")];
        let m2 = c.call("POST", "/pair-setup", &hkp, setup.m1()).body;
        let m4 = c
            .call("POST", "/pair-setup", &hkp, setup.m3(&m2).unwrap())
            .body;
        c.encrypt(setup.check_m4(&m4).unwrap().unwrap());
        let shared = setup.session_key().unwrap().to_vec();
        let to_plist = |d: Dictionary| {
            let mut out = Vec::new();
            Value::Dictionary(d).to_writer_binary(&mut out).unwrap();
            out
        };
        let reply = |r: Response| {
            assert_eq!(r.status, 200);
            plist::from_bytes::<Value>(&r.body)
                .unwrap()
                .into_dictionary()
                .unwrap()
        };

        // Канал событий передаёт команды без начального updateInfo.
        assert!(!remote.send(Command::Next), "отправителя ещё нет");
        let session = reply(c.call("SETUP", "rtsp://x/1", &[], to_plist(Dictionary::new())));
        let event_port = session["eventPort"].as_unsigned_integer().unwrap() as u16;
        let mut events = tokio::net::TcpStream::connect(("127.0.0.1", event_port))
            .await
            .unwrap();
        let mut channel = Channel::new(ControlKeys::controller_events(&shared));
        let mut wire = Vec::new();
        let mut plain = Vec::new();
        let mut next_request = async || loop {
            if let Some(req) = rtsp::decode_request(&mut plain).unwrap() {
                return req;
            }
            let mut buf = [0u8; 4096];
            let n = events.read(&mut buf).await.unwrap();
            assert!(n > 0, "канал событий закрыт");
            wire.extend_from_slice(&buf[..n]);
            channel.open(&mut wire, &mut plain).unwrap();
        };
        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(3);
        while !remote.connected() {
            assert!(
                std::time::Instant::now() < deadline,
                "канал событий не привязан"
            );
            tokio::time::sleep(std::time::Duration::from_millis(5)).await;
        }
        assert!(remote.send(Command::Next));
        assert!(remote.send(Command::Volume(0.5)));
        let next = next_request().await;
        assert_eq!(next.headers.get("CSeq"), Some("1"));
        let body = plist::from_bytes::<Value>(&next.body).unwrap();
        let body = body.as_dictionary().unwrap();
        assert_eq!(body["type"].as_string(), Some("sendMediaRemoteCommand"));
        assert_eq!(
            body["modernMediaRemoteCommand"].as_unsigned_integer(),
            Some(4)
        );
        let volume = next_request().await;
        assert_eq!(volume.headers.get("CSeq"), Some("2"));
        let vol = c.call("GET_PARAMETER", "rtsp://x/1", &[], b"volume\r\n".to_vec());
        assert_eq!(vol.body, b"volume: -15.000000\r\n");

        // Поток 130 без seed — только регистрация.
        let stream = |seed: Option<u64>| {
            let mut s = Dictionary::new();
            s.insert("type".into(), Value::Integer(130.into()));
            if let Some(seed) = seed {
                s.insert("seed".into(), Value::Integer(seed.into()));
            }
            let mut d = Dictionary::new();
            d.insert("streams".into(), Value::Array(vec![s.into()]));
            to_plist(d)
        };
        let first = |d: Dictionary| {
            d["streams"].as_array().unwrap()[0]
                .as_dictionary()
                .unwrap()
                .clone()
        };
        let logical = first(reply(c.call("SETUP", "rtsp://x/1", &[], stream(None))));
        assert_eq!(logical["streamID"].as_unsigned_integer(), Some(1));
        assert!(!logical.contains_key("dataPort"));

        // С seed — шифрованный канал до службы MRP и обратно.
        let seed = u64::MAX - 7;
        let data = first(reply(c.call(
            "SETUP",
            "rtsp://x/1",
            &[],
            stream(Some(seed)),
        )));
        let port = data["dataPort"].as_unsigned_integer().unwrap() as u16;
        let mut client = tokio::net::TcpStream::connect(("127.0.0.1", port))
            .await
            .unwrap();
        let mut ch = Channel::new(ControlKeys::controller_data(&shared, seed));
        let mut out = Vec::new();
        ch.seal(b"ping", &mut out).unwrap();
        client.write_all(&out).await.unwrap();
        let (mut service, _) = backend.accept().await.unwrap();
        let mut got = [0u8; 4];
        service.read_exact(&mut got).await.unwrap();
        assert_eq!(&got, b"ping");
        let pong = mrp::frame::reply(7);
        service.write_all(&pong).await.unwrap();
        let mut sealed = Vec::new();
        let mut opened = Vec::new();
        while opened.len() < pong.len() {
            let mut buf = [0u8; 256];
            let n = client.read(&mut buf).await.unwrap();
            assert!(n > 0);
            sealed.extend_from_slice(&buf[..n]);
            ch.open(&mut sealed, &mut opened).unwrap();
        }
        assert_eq!(opened, pong);
    }

    /// Карточка приёмника: MRP по шифрованному каналу потока 130.
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn card_over_stream_130() {
        use mrp::frame::{self, Decoder, Frame};
        use mrp::schema::{field as f, kind};
        use plist::{Dictionary, Value};
        use tokio::io::{AsyncReadExt, AsyncWriteExt};

        let mut ctx = ctx();
        let card = {
            let c = Arc::get_mut(&mut ctx).unwrap();
            let card = remote::card::Card::new(
                remote::card::Card::device(&c.device),
                c.remote.clone(),
                Arc::new(media::events::NoEvents),
            );
            c.mrp = Some(media::control::MrpService::Handler(card.clone()));
            card
        };
        let mut c = Client::new(ctx);
        let mut setup = ControllerSetup::new(Identity::from_seed("ctl", &[7; 32]), "", true);
        let hkp = [("X-Apple-HKP", "4")];
        let m2 = c.call("POST", "/pair-setup", &hkp, setup.m1()).body;
        let m4 = c
            .call("POST", "/pair-setup", &hkp, setup.m3(&m2).unwrap())
            .body;
        c.encrypt(setup.check_m4(&m4).unwrap().unwrap());
        let shared = setup.session_key().unwrap().to_vec();
        let to_plist = |d: Dictionary| {
            let mut out = Vec::new();
            Value::Dictionary(d).to_writer_binary(&mut out).unwrap();
            out
        };
        assert_eq!(
            c.call("SETUP", "rtsp://x/1", &[], to_plist(Dictionary::new()))
                .status,
            200
        );
        let seed = 42u64;
        let mut s = Dictionary::new();
        s.insert("type".into(), Value::Integer(130.into()));
        s.insert("seed".into(), Value::Integer(seed.into()));
        let mut d = Dictionary::new();
        d.insert("streams".into(), Value::Array(vec![s.into()]));
        let r = c.call("SETUP", "rtsp://x/1", &[], to_plist(d));
        let r = plist::from_bytes::<Value>(&r.body).unwrap();
        let port = r.as_dictionary().unwrap()["streams"].as_array().unwrap()[0]
            .as_dictionary()
            .unwrap()["dataPort"]
            .as_unsigned_integer()
            .unwrap() as u16;

        let mut conn = tokio::net::TcpStream::connect(("127.0.0.1", port))
            .await
            .unwrap();
        let mut ch = Channel::new(ControlKeys::controller_data(&shared, seed));
        let send = |ch: &mut Channel, messages: &[mrp::wire::Node]| {
            let mut out = Vec::new();
            ch.seal(&frame::sync(1, messages), &mut out).unwrap();
            out
        };
        let info = mrp::messages::envelope(
            kind::DEVICE_INFO_MESSAGE,
            &mrp::wire::Node::default(),
            Some("1"),
        );
        let subscribe = mrp::messages::envelope(
            kind::CLIENT_UPDATES_CONFIG_MESSAGE,
            &mrp::wire::Node::default(),
            Some("2"),
        );
        conn.write_all(&send(&mut ch, &[info, subscribe]))
            .await
            .unwrap();

        let (mut sealed, mut plain, mut decoder) = (Vec::new(), Vec::new(), Decoder::new());
        let mut next = async || loop {
            while let Some(frame) = decoder.next_frame().unwrap() {
                if let Frame::Sync { messages, .. } = frame {
                    return messages;
                }
            }
            if !plain.is_empty() {
                decoder.push(&plain);
                plain.clear();
                continue;
            }
            let mut buf = [0u8; 8192];
            let n = conn.read(&mut buf).await.unwrap();
            assert!(n > 0, "канал MRP закрыт");
            sealed.extend_from_slice(&buf[..n]);
            ch.open(&mut sealed, &mut plain).unwrap();
        };
        let m = next().await;
        let body = m[0].nested(f::ProtocolMessage::deviceInfoMessage).unwrap();
        // Имя у карточки станции общее на процесс (её константа NAME), в тестах
        // его мог задать другой тест.
        assert!(
            body.string(f::DeviceInfoMessage::name)
                .is_some_and(|n| !n.is_empty())
        );

        // Трек от отправителя — карточка подписанному iPhone.
        use ::media::events::Events;
        loop {
            let m = next().await;
            if m.iter()
                .any(|m| m.string(f::ProtocolMessage::identifier) == Some("2"))
            {
                break;
            }
        }
        card.metadata(&::media::events::Metadata {
            title: Some("Песня".into()),
            ..Default::default()
        });
        let m = next().await;
        let state = m[0].nested(f::ProtocolMessage::setStateMessage).unwrap();
        let queue = state.nested(f::SetStateMessage::playbackQueue).unwrap();
        let item = queue.nested(f::PlaybackQueue::contentItems).unwrap();
        let md = item.nested(f::ContentItem::metadata).unwrap();
        assert_eq!(md.string(f::ContentItemMetadata::title), Some("Песня"));
    }

    #[derive(Default)]
    struct EventLog(std::sync::Mutex<Vec<String>>);

    impl ::media::events::Events for EventLog {
        fn volume(&self, db: f32) {
            self.0.lock().unwrap().push(format!("volume {db}"));
        }
        fn playing(&self, playing: bool) {
            self.0.lock().unwrap().push(format!("playing {playing}"));
        }
        fn metadata(&self, m: &::media::events::Metadata) {
            let title = m.title.clone().unwrap_or_default();
            self.0.lock().unwrap().push(format!("title {title}"));
        }
        fn artwork(&self, mime: &str, data: &[u8]) {
            self.0
                .lock()
                .unwrap()
                .push(format!("artwork {mime} {}", data.len()));
        }
        fn progress(&self, p: ::media::events::Progress) {
            self.0.lock().unwrap().push(format!(
                "progress {}/{}",
                p.position.as_secs(),
                p.duration.as_secs()
            ));
        }
    }

    /// SET_PARAMETER и SETRATEANCHORTIME доходят до Events; громкость
    /// сообщается, но (с apply_volume = false) не применяется.
    #[test]
    fn events_from_sender() {
        let events = Arc::new(EventLog::default());
        let mut ctx = ctx();
        {
            let player = Arc::get_mut(&mut Arc::get_mut(&mut ctx).unwrap().player).unwrap();
            player.events = events.clone();
            player.apply_volume = false;
        }
        let mut c = Client::new(ctx);
        let text = [("Content-Type", "text/parameters")];
        assert_eq!(
            c.call(
                "SET_PARAMETER",
                "rtsp://x/1",
                &text,
                b"volume: -15.0\r\n".to_vec()
            )
            .status,
            200
        );
        assert_eq!(
            c.call("GET_PARAMETER", "rtsp://x/1", &[], b"volume\r\n".to_vec())
                .body,
            b"volume: -15.000000\r\n"
        );
        c.call(
            "SET_PARAMETER",
            "rtsp://x/1",
            &text,
            b"progress: 0/88200/441000\r\n".to_vec(),
        );
        let mut dmap = b"mlit".to_vec();
        dmap.extend_from_slice(&12u32.to_be_bytes());
        dmap.extend_from_slice(b"minm");
        dmap.extend_from_slice(&4u32.to_be_bytes());
        dmap.extend_from_slice(b"Song");
        c.call(
            "SET_PARAMETER",
            "rtsp://x/1",
            &[("Content-Type", "application/x-dmap-tagged")],
            dmap,
        );
        c.call(
            "SET_PARAMETER",
            "rtsp://x/1",
            &[("Content-Type", "image/jpeg")],
            vec![0xFF, 0xD8, 0xFF],
        );

        let mut d = plist::Dictionary::new();
        d.insert("rate".into(), plist::Value::Real(1.0));
        d.insert("rtpTime".into(), plist::Value::Integer(1.into()));
        d.insert("networkTimeSecs".into(), plist::Value::Integer(1.into()));
        let mut body = Vec::new();
        plist::Value::Dictionary(d)
            .to_writer_binary(&mut body)
            .unwrap();
        c.call("SETRATEANCHORTIME", "rtsp://x/1", &[], body);
        c.call("TEARDOWN", "rtsp://x/1", &[], Vec::new());

        assert_eq!(
            *events.0.lock().unwrap(),
            [
                "volume -15",
                "progress 2/10",
                "title Song",
                "artwork image/jpeg 3",
                "playing true",
                "playing false"
            ]
        );
    }

    #[test]
    fn transient_pairing_switches_to_encrypted_channel() {
        let mut c = Client::new(ctx());
        let mut setup = ControllerSetup::new(Identity::from_seed("ctl", &[6; 32]), "", true);
        let hkp = [("X-Apple-HKP", "4")];
        let m2 = c.call("POST", "/pair-setup", &hkp, setup.m1()).body;
        let m4 = c
            .call("POST", "/pair-setup", &hkp, setup.m3(&m2).unwrap())
            .body;
        let keys = setup.check_m4(&m4).unwrap().unwrap();
        assert!(c.session.encrypted());
        c.encrypt(keys);
        assert_eq!(c.call("GET", "/info", &[], vec![]).status, 200);
    }

    #[test]
    fn pin_pairing_then_verify_on_new_connection() {
        let ctx = ctx();
        let ctl = Identity::from_seed("ctl", &[6; 32]);
        let hkp = [("X-Apple-HKP", "3")];

        let mut c = Client::new(ctx.clone());
        let mut setup = ControllerSetup::new(ctl.clone(), "1234", false);
        let m2 = c.call("POST", "/pair-setup", &hkp, setup.m1()).body;
        let m4 = c
            .call("POST", "/pair-setup", &hkp, setup.m3(&m2).unwrap())
            .body;
        assert!(setup.check_m4(&m4).unwrap().is_none());
        let m6 = c
            .call("POST", "/pair-setup", &hkp, setup.m5().unwrap())
            .body;
        let acc = setup.check_m6(&m6).unwrap();
        assert!(!c.session.encrypted());

        let mut c = Client::new(ctx);
        let mut verify = ControllerVerify::new(ctl, acc);
        let m2 = c.call("POST", "/pair-verify", &hkp, verify.m1()).body;
        let m4 = c
            .call("POST", "/pair-verify", &hkp, verify.m3(&m2).unwrap())
            .body;
        c.encrypt(verify.check_m4(&m4).unwrap());
        assert_eq!(c.call("GET", "/info", &[], vec![]).status, 200);
    }

    #[test]
    fn pin_only_mode() {
        let mut ctx = ctx();
        Arc::get_mut(&mut ctx).unwrap().require_pin = true;
        let info = |c: &mut Client| {
            let body = c.call("GET", "/info", &[], vec![]).body;
            let d = plist::from_bytes::<plist::Value>(&body)
                .unwrap()
                .into_dictionary()
                .unwrap();
            let flags = d["statusFlags"].as_unsigned_integer().unwrap();
            let features = d["features"].as_unsigned_integer().unwrap();
            (flags, features & Features::SYSTEM_PAIRING != 0)
        };
        let hkp = [("X-Apple-HKP", "3")];
        let mut c = Client::new(ctx.clone());
        assert_eq!(info(&mut c), (0x204, false));

        // transient отклоняется сразу на M2.
        let setup = ControllerSetup::new(Identity::from_seed("ctl", &[6; 32]), "", true);
        let m2 = c.call("POST", "/pair-setup", &hkp, setup.m1()).body;
        assert!(
            pair::tlv8::Tlv8::decode(&m2)
                .unwrap()
                .get(pair::tlv8::ERROR)
                .is_some()
        );

        let mut setup = ControllerSetup::new(Identity::from_seed("ctl", &[6; 32]), "1234", false);
        let m2 = c.call("POST", "/pair-setup", &hkp, setup.m1()).body;
        let m4 = c
            .call("POST", "/pair-setup", &hkp, setup.m3(&m2).unwrap())
            .body;
        setup.check_m4(&m4).unwrap();
        c.call("POST", "/pair-setup", &hkp, setup.m5().unwrap());
        assert_eq!(info(&mut c), (0x604, false));
    }

    #[test]
    fn pin_only_mode_rejects_unpaired_raop_announce() {
        let mut context = ctx();
        Arc::get_mut(&mut context).unwrap().require_pin = true;
        let mut client = Client::new(context);
        let sdp = b"v=0\r\nm=audio 0 RTP/AVP 96\r\na=rtpmap:96 L16/44100/2\r\n".to_vec();
        assert_eq!(
            client
                .call(
                    "ANNOUNCE",
                    "rtsp://x/1",
                    &[("Content-Type", "application/sdp")],
                    sdp
                )
                .status,
            403
        );
    }

    #[test]
    fn legacy_pairing() {
        let mut c = Client::new(ctx());
        let client = LegacyClient::new(Identity::from_seed("ctl", &[7; 32]));
        let server_ed: [u8; 32] = c
            .call("POST", "/pair-setup", &[], client.pair_setup())
            .body
            .try_into()
            .unwrap();
        let reply = c.call("POST", "/pair-verify", &[], client.verify1()).body;
        let (msg2, _) = client.verify2(&server_ed, &reply).unwrap();
        assert_eq!(c.call("POST", "/pair-verify", &[], msg2).status, 200);
    }

    /// Политика Reject: второй отправитель получает 409, первый продолжает
    /// играть; поздний TEARDOWN второго его не останавливает.
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn reject_policy_keeps_the_first_sender() {
        use plist::{Dictionary, Value};

        let mut ctx = ctx();
        {
            let player = Arc::get_mut(&mut Arc::get_mut(&mut ctx).unwrap().player).unwrap();
            player.ownership = media::rx::Ownership::Reject;
        }
        let to_plist = |d: Dictionary| {
            let mut out = Vec::new();
            Value::Dictionary(d).to_writer_binary(&mut out).unwrap();
            out
        };
        let stream_setup = |c: &mut Client| {
            let mut s = Dictionary::new();
            s.insert("type".into(), Value::Integer(96.into()));
            s.insert("ct".into(), Value::Integer(2.into()));
            s.insert("sr".into(), Value::Integer(44_100.into()));
            s.insert("spf".into(), Value::Integer(352.into()));
            s.insert("shk".into(), Value::Data(vec![9; 32]));
            let mut d = Dictionary::new();
            d.insert("streams".into(), Value::Array(vec![s.into()]));
            c.call("SETUP", "rtsp://x/1", &[], to_plist(d))
        };
        let group_setup = |c: &mut Client, group: &str| {
            let mut d = Dictionary::new();
            d.insert("timingProtocol".into(), "PTP".into());
            d.insert("groupUUID".into(), group.into());
            c.call("SETUP", "rtsp://x/1", &[], to_plist(d))
        };

        let mut first = Client::new(ctx.clone());
        assert_eq!(group_setup(&mut first, "first").status, 200);
        assert_eq!(stream_setup(&mut first).status, 200);
        assert_eq!(ctx.player.active_packets(), Some(0));

        let mut second = Client::new(ctx.clone());
        assert_eq!(group_setup(&mut second, "second").status, 200);
        assert_eq!(*ctx.session_group.lock().unwrap(), Some("first".into()));
        assert_eq!(stream_setup(&mut second).status, 409);
        // Поздний TEARDOWN отклонённого не должен останавливать первый поток.
        assert_eq!(
            second.call("TEARDOWN", "rtsp://x/1", &[], vec![]).status,
            200
        );
        assert_eq!(ctx.player.active_packets(), Some(0));

        assert_eq!(
            first.call("TEARDOWN", "rtsp://x/1", &[], vec![]).status,
            200
        );
        assert_eq!(ctx.player.active_packets(), None);
        // Освобождённый плеер снова доступен.
        assert_eq!(stream_setup(&mut second).status, 200);
        assert_eq!(*ctx.session_group.lock().unwrap(), Some("second".into()));
        assert_eq!(
            second.call("TEARDOWN", "rtsp://x/1", &[], vec![]).status,
            200
        );
    }

    #[test]
    fn profile_can_leave_only_the_airplay_service() {
        let mut ctx = ctx();
        Arc::get_mut(&mut ctx).unwrap().device.raop = false;
        let services = ctx.services();
        assert_eq!(services.len(), 1);
        assert_eq!(services[0].service_type, mdns::AIRPLAY);
    }

    #[test]
    fn unknown_request_is_not_implemented() {
        let mut c = Client::new(ctx());
        assert_eq!(c.call("DESCRIBE", "rtsp://x/1", &[], vec![]).status, 501);
    }

    /// Classic AirPlay 1: ANNOUNCE/SDP → UDP SETUP → RECORD → открытый ALAC
    /// по RTP превращается в известный PCM, затем громкость, FLUSH и TEARDOWN.
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn raop_end_to_end_plays_alac() {
        use std::sync::Mutex as StdMutex;
        use tokio::net::UdpSocket;

        #[derive(Clone, Default)]
        struct Capture(Arc<StdMutex<Vec<i16>>>);

        impl audio::Sink for Capture {
            fn sample_rate(&self) -> u32 {
                44_100
            }
            fn write(&mut self, samples: &[i16]) -> std::io::Result<()> {
                self.0.lock().unwrap().extend_from_slice(samples);
                Ok(())
            }
            fn delay_frames(&mut self) -> u32 {
                0
            }
            fn stop(&mut self) {}
        }

        let capture = Capture::default();
        let sink = capture.clone();
        let mut context = ctx();
        {
            let player = Arc::get_mut(&mut Arc::get_mut(&mut context).unwrap().player).unwrap();
            player.audio.sink = Some(audio::SinkFactory::new(move |_, _| {
                Ok(Box::new(sink.clone()) as Box<dyn audio::Sink>)
            }));
        }
        let mut c = Client::new(context.clone());

        let sdp = "v=0\r\no=Sender 42 0 IN IP4 127.0.0.1\r\ns=AirTunes\r\n\
            c=IN IP4 127.0.0.1\r\nt=0 0\r\nm=audio 0 RTP/AVP 96\r\n\
            a=rtpmap:96 AppleLossless\r\na=fmtp:96 352 0 16 40 10 14 2 255 0 0 44100\r\n\
            a=et:0\r\n";
        let announce = c.call(
            "ANNOUNCE",
            "rtsp://127.0.0.1/1",
            &[("Content-Type", "application/sdp")],
            sdp.as_bytes().to_vec(),
        );
        assert_eq!(announce.status, 200);

        let setup = c.call(
            "SETUP",
            "rtsp://127.0.0.1/1",
            &[(
                "Transport",
                "RTP/AVP/UDP;unicast;mode=record;control_port=6001;timing_port=6002",
            )],
            Vec::new(),
        );
        assert_eq!(setup.status, 200);
        let transport = setup
            .headers
            .get("Transport")
            .expect("Transport")
            .to_owned();
        let port = transport
            .split(';')
            .find_map(|p| p.strip_prefix("server_port="))
            .expect("server_port")
            .parse::<u16>()
            .unwrap();
        assert!(port > 0);
        assert_eq!(
            c.call("RECORD", "rtsp://127.0.0.1/1", &[], vec![]).status,
            200
        );

        let socket = UdpSocket::bind("127.0.0.1:0").await.unwrap();
        socket.connect(("127.0.0.1", port)).await.unwrap();
        for (i, base) in [0i32, 352].into_iter().enumerate() {
            let header = rtp::Header {
                marker: i == 0,
                payload_type: 96,
                seq: i as u16,
                timestamp: 1000 + i as u32 * 352,
                ssrc: 0x1234_5678,
            };
            let mut packet = header.encode().to_vec();
            packet.extend_from_slice(&alac_escape(base, 352));
            socket.send(&packet).await.unwrap();
        }

        let pattern = [10i16, -10, 20, -20, 30, -30];
        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(5);
        loop {
            let pcm = capture.0.lock().unwrap().clone();
            if pcm.windows(pattern.len()).any(|w| w == pattern) {
                break;
            }
            assert!(
                std::time::Instant::now() < deadline,
                "известный ALAC не превратился в PCM: {} сэмплов",
                pcm.len()
            );
            tokio::time::sleep(std::time::Duration::from_millis(20)).await;
        }

        let volume = c.call(
            "SET_PARAMETER",
            "rtsp://127.0.0.1/1",
            &[("Content-Type", "text/parameters")],
            b"volume: -20.0\r\n".to_vec(),
        );
        assert_eq!(volume.status, 200);
        assert_eq!(
            c.call(
                "GET_PARAMETER",
                "rtsp://127.0.0.1/1",
                &[],
                b"volume\r\n".to_vec()
            )
            .body,
            b"volume: -20.000000\r\n"
        );

        let flush = c.call(
            "FLUSH",
            "rtsp://127.0.0.1/1",
            &[("RTP-Info", "seq=2;rtptime=1704")],
            Vec::new(),
        );
        assert_eq!(flush.status, 200);
        assert_eq!(
            c.call("TEARDOWN", "rtsp://127.0.0.1/1", &[], vec![]).status,
            200
        );
        assert_eq!(context.player.active_packets(), None);
    }

    /// ALAC-кадр без сжатия: известные сэмплы, восстанавливаемые декодером.
    fn alac_escape(base: i32, frames: u32) -> Vec<u8> {
        #[derive(Default)]
        struct Bits {
            bytes: Vec<u8>,
            acc: u64,
            n: u32,
        }
        impl Bits {
            fn put(&mut self, value: u32, bits: u32) {
                self.acc = (self.acc << bits) | (value as u64 & ((1u64 << bits) - 1));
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
        let mut bits = Bits::default();
        bits.put(1, 3);
        bits.put(0, 4);
        bits.put(0, 12);
        bits.put(0, 1);
        bits.put(0, 2);
        bits.put(1, 1);
        for i in 0..frames {
            let left = (base + i as i32) * 10;
            bits.put(left as u32 & 0xffff, 16);
            bits.put((-left) as u32 & 0xffff, 16);
        }
        bits.put(7, 3);
        bits.finish()
    }
    #[test]
    fn sender_playback_commands_update_events_without_teardown() {
        let events = Arc::new(EventLog::default());
        let mut context = ctx();
        Arc::get_mut(&mut Arc::get_mut(&mut context).unwrap().player)
            .unwrap()
            .events = events.clone();
        let mut client = Client::new(context);
        for state in [1u64, 2, 1, 99] {
            let mut params = plist::Dictionary::new();
            params.insert(
                "mrPlaybackState".into(),
                plist::Value::Integer(state.into()),
            );
            let mut command = plist::Dictionary::new();
            command.insert("type".into(), "updateMRPlaybackState".into());
            command.insert("params".into(), params.into());
            let mut body = Vec::new();
            plist::Value::Dictionary(command)
                .to_writer_binary(&mut body)
                .unwrap();
            assert_eq!(client.call("POST", "/command", &[], body).status, 200);
        }
        assert_eq!(
            *events.0.lock().unwrap(),
            vec!["playing true", "playing false", "playing true"]
        );
    }

    /// S3/S4/S6: обрыв без TEARDOWN освобождает сессию и gid, а новое
    /// соединение может снова открыть SETUP на том же контексте.
    #[test]
    fn abrupt_disconnect_clears_group_and_reconnect_succeeds() {
        use plist::{Dictionary, Value};
        let ctx = ctx();
        let to_plist = |group: &str| {
            let mut d = Dictionary::new();
            d.insert("timingProtocol".into(), "PTP".into());
            d.insert("groupUUID".into(), group.into());
            let mut out = Vec::new();
            Value::Dictionary(d).to_writer_binary(&mut out).unwrap();
            out
        };
        let mut first = Client::new(ctx.clone());
        assert_eq!(
            first
                .call("SETUP", "rtsp://x/1", &[], to_plist("group-1"))
                .status,
            200
        );
        assert_eq!(
            *ctx.session_group.lock().unwrap(),
            Some("group-1".to_string())
        );
        // Краткий обрыв: клиент исчезает без TEARDOWN.
        drop(first);
        assert_eq!(*ctx.session_group.lock().unwrap(), None);
        assert_eq!(ctx.player.active_packets(), None);

        let mut second = Client::new(ctx.clone());
        assert_eq!(
            second
                .call("SETUP", "rtsp://x/1", &[], to_plist("group-2"))
                .status,
            200
        );
        assert_eq!(
            *ctx.session_group.lock().unwrap(),
            Some("group-2".to_string())
        );
        assert_eq!(
            second.call("TEARDOWN", "rtsp://x/1", &[], vec![]).status,
            200
        );
        assert_eq!(*ctx.session_group.lock().unwrap(), None);
    }

    #[test]
    fn old_sender_cannot_clear_new_senders_group() {
        let context = ctx();
        let body = |name: &str| {
            let mut data = plist::Dictionary::new();
            data.insert("timingProtocol".into(), "PTP".into());
            data.insert("groupUUID".into(), name.into());
            let mut output = Vec::new();
            plist::Value::Dictionary(data)
                .to_writer_binary(&mut output)
                .unwrap();
            output
        };
        let mut first = Client::new(context.clone());
        let mut second = Client::new(context.clone());
        assert_eq!(
            first.call("SETUP", "rtsp://x/1", &[], body("first")).status,
            200
        );
        assert_eq!(
            second
                .call("SETUP", "rtsp://x/1", &[], body("second"))
                .status,
            200
        );
        drop(first);
        assert_eq!(
            *context.session_group.lock().unwrap(),
            Some("second".into())
        );
        drop(second);
        assert_eq!(*context.session_group.lock().unwrap(), None);
    }

    #[derive(Default)]
    struct PhotoLog(std::sync::Mutex<Vec<String>>);

    impl crate::photo::Sink for PhotoLog {
        fn display(&self, photo: &crate::photo::Photo) {
            self.0.lock().unwrap().push(format!(
                "display {} {}x{}",
                photo.asset, photo.width, photo.height
            ));
        }

        fn clear(&self) {
            self.0.lock().unwrap().push("clear".into());
        }
    }

    fn jpeg(width: u16, height: u16) -> Vec<u8> {
        vec![
            0xff,
            0xd8,
            0xff,
            0xe0,
            0,
            4,
            0,
            0,
            0xff,
            0xc0,
            0,
            11,
            8,
            (height >> 8) as u8,
            height as u8,
            (width >> 8) as u8,
            width as u8,
            3,
            1,
            1,
            0,
        ]
    }

    /// Отдельный профиль фото: без настройки 501, затем проверка, кэш и
    /// очистка при завершении сессии. HLS не задействован.
    #[test]
    fn photo_profile_accepts_validates_caches_and_clears() {
        let mut disabled = Client::new(ctx());
        assert_eq!(
            disabled
                .call(
                    "PUT",
                    "/photo",
                    &[("X-Apple-AssetKey", "A")],
                    jpeg(100, 100)
                )
                .status,
            501
        );

        let log = Arc::new(PhotoLog::default());
        let mut context = ctx();
        Arc::get_mut(&mut context).unwrap().photo = Some(crate::photo::Service::new(log.clone()));
        let mut client = Client::new(context);
        assert_eq!(
            client
                .call(
                    "PUT",
                    "/photo",
                    &[
                        ("X-Apple-AssetKey", "A"),
                        ("X-Apple-Transition", "Dissolve")
                    ],
                    jpeg(100, 100)
                )
                .status,
            200
        );
        assert_eq!(*log.0.lock().unwrap(), ["display A 100x100"]);

        assert_eq!(
            client
                .call(
                    "PUT",
                    "/photo",
                    &[
                        ("X-Apple-AssetKey", "B"),
                        ("X-Apple-AssetAction", "cacheOnly")
                    ],
                    jpeg(320, 240)
                )
                .status,
            200
        );
        assert_eq!(log.0.lock().unwrap().len(), 1);
        assert_eq!(
            client
                .call(
                    "PUT",
                    "/photo",
                    &[
                        ("X-Apple-AssetKey", "B"),
                        ("X-Apple-AssetAction", "displayCached")
                    ],
                    vec![]
                )
                .status,
            200
        );
        assert_eq!(
            *log.0.lock().unwrap(),
            ["display A 100x100", "display B 320x240"]
        );

        assert_eq!(
            client
                .call(
                    "PUT",
                    "/photo",
                    &[("X-Apple-AssetKey", "bad")],
                    b"GIF89a".to_vec()
                )
                .status,
            400
        );
        assert_eq!(client.call("PUT", "/photo", &[], jpeg(10, 10)).status, 400);
        assert_eq!(
            client
                .call(
                    "PUT",
                    "/photo",
                    &[
                        ("X-Apple-AssetKey", "missing"),
                        ("X-Apple-AssetAction", "displayCached")
                    ],
                    vec![]
                )
                .status,
            412
        );

        assert_eq!(
            client.call("TEARDOWN", "rtsp://x/1", &[], vec![]).status,
            200
        );
        assert_eq!(
            log.0.lock().unwrap().last().map(String::as_str),
            Some("clear")
        );
    }

    #[test]
    fn another_session_cannot_clear_photo() {
        let log = Arc::new(PhotoLog::default());
        let mut context = ctx();
        Arc::get_mut(&mut context).unwrap().photo = Some(crate::photo::Service::new(log.clone()));
        let mut first = Client::new(context.clone());
        let mut second = Client::new(context);
        assert_eq!(
            first
                .call(
                    "PUT",
                    "/photo",
                    &[("X-Apple-AssetKey", "A")],
                    jpeg(100, 100)
                )
                .status,
            200
        );
        second.call("POST", "/stop", &[], vec![]);
        second.call("TEARDOWN", "rtsp://x/1", &[], vec![]);
        assert_eq!(
            second
                .call(
                    "PUT",
                    "/photo",
                    &[
                        ("X-Apple-AssetKey", "B"),
                        ("X-Apple-AssetAction", "cacheOnly")
                    ],
                    jpeg(10, 10)
                )
                .status,
            403
        );
        assert_eq!(
            second
                .call(
                    "PUT",
                    "/photo",
                    &[
                        ("X-Apple-AssetKey", "A"),
                        ("X-Apple-AssetAction", "displayCached")
                    ],
                    vec![]
                )
                .status,
            403
        );
        assert_eq!(*log.0.lock().unwrap(), ["display A 100x100"]);
        first.call("POST", "/stop", &[], vec![]);
        assert_eq!(
            log.0.lock().unwrap().last().map(String::as_str),
            Some("clear")
        );
    }

    #[test]
    fn disconnected_photo_owner_releases_the_profile() {
        let log = Arc::new(PhotoLog::default());
        let mut context = ctx();
        Arc::get_mut(&mut context).unwrap().photo = Some(crate::photo::Service::new(log.clone()));
        let mut first = Client::new(context.clone());
        let mut second = Client::new(context);
        assert_eq!(
            first
                .call("PUT", "/photo", &[("X-Apple-AssetKey", "A")], jpeg(10, 10))
                .status,
            200
        );
        assert_eq!(
            second
                .call("PUT", "/photo", &[("X-Apple-AssetKey", "B")], jpeg(10, 10))
                .status,
            403
        );
        drop(first);
        assert_eq!(
            second
                .call("PUT", "/photo", &[("X-Apple-AssetKey", "B")], jpeg(10, 10))
                .status,
            200
        );
    }

    /// Испорченные параметры потока: sr=0 раньше ронял поток вывода делением
    /// на ноль, spf=0 останавливал курсор, короткий shk отвергался.
    #[tokio::test]
    async fn setup_rejects_impossible_stream_parameters() {
        use plist::{Dictionary, Value};

        fn body(sr: u64, spf: u64, ss: u64, shk: Vec<u8>) -> Vec<u8> {
            let mut s = Dictionary::new();
            s.insert("type".into(), Value::Integer(96.into()));
            s.insert("ct".into(), Value::Integer(1.into()));
            s.insert("sr".into(), Value::Integer(sr.into()));
            s.insert("spf".into(), Value::Integer(spf.into()));
            s.insert("ss".into(), Value::Integer(ss.into()));
            s.insert("shk".into(), Value::Data(shk));
            let mut d = Dictionary::new();
            d.insert("streams".into(), Value::Array(vec![s.into()]));
            let mut out = Vec::new();
            Value::Dictionary(d).to_writer_binary(&mut out).unwrap();
            out
        }

        let context = ctx();
        let mut client = Client::new(context.clone());
        for (sr, spf, ss) in [
            (0, 352, 16),
            (4_294_967_296, 352, 16),
            (44_100, 0, 16),
            (44_100, 100_000, 16),
            (44_100, 352, 272),
            (44_100, 352, 17),
        ] {
            let response = client.call("SETUP", "rtsp://x/1", &[], body(sr, spf, ss, vec![1; 32]));
            assert_eq!(response.status, 500, "sr={sr} spf={spf} ss={ss}");
            assert_eq!(context.player.active_packets(), None);
        }

        for len in [0usize, 16, 31, 33, 64] {
            let response = client.call(
                "SETUP",
                "rtsp://x/1",
                &[],
                body(44_100, 352, 16, vec![2; len]),
            );
            assert_eq!(response.status, 500, "shk длиной {len}");
            assert_eq!(context.player.active_packets(), None);
        }

        // Рабочий набор после отказов проходит как раньше.
        let response = client.call(
            "SETUP",
            "rtsp://x/1",
            &[],
            body(44_100, 352, 16, vec![3; 32]),
        );
        assert_eq!(response.status, 200);
        assert_eq!(
            client
                .call("TEARDOWN", "rtsp://x/1", &[], Vec::new())
                .status,
            200
        );
    }

    /// Тело с глубокой вложенностью plist: до ограничения разбор снимал
    /// стек потока вместе со всем процессом, теперь — обычный отказ.
    #[test]
    fn setup_rejects_deeply_nested_plist_without_crashing() {
        let mut body = String::from("<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>");
        body.push_str(&"<array>".repeat(1000));
        body.push_str(&"</array>".repeat(1000));
        body.push_str("</dict></plist>");
        assert!(body.len() < rtsp::MAX_BODY);
        let mut client = Client::new(ctx());
        let response = client.call("SETUP", "rtsp://x/1", &[], body.into_bytes());
        assert_eq!(response.status, 400);
        // Соединение живо: следующий запрос обрабатывается.
        assert_eq!(
            client.call("OPTIONS", "rtsp://x/1", &[], Vec::new()).status,
            200
        );
    }

    /// Класс из shairport 5.5.1: `timingPeerInfo.Addresses` не того типа или
    /// с мусором. Нестроковые элементы пропускаются, список ограничен; и
    /// отсутствие `timingPeerInfo` не ломает сессию.
    #[test]
    fn setup_tolerates_malformed_timing_peer_info() {
        use plist::{Dictionary, Value};

        fn session_body(peer: Value) -> Vec<u8> {
            let mut d = Dictionary::new();
            d.insert("timingProtocol".into(), "PTP".into());
            d.insert("timingPeerInfo".into(), peer);
            let mut out = Vec::new();
            Value::Dictionary(d).to_writer_binary(&mut out).unwrap();
            out
        }

        let mut addresses: Vec<Value> = vec![
            Value::Integer(7.into()),
            Value::Dictionary(Dictionary::new()),
            "not-an-ip".into(),
            "0.0.0.0".into(),
            "::".into(),
            "192.168.1.10".into(),
        ];
        addresses.extend((0..1000).map(|i| format!("10.1.{}.{}", i / 256, i % 256).into()));
        let mut peer = Dictionary::new();
        peer.insert("Addresses".into(), Value::Array(addresses));
        peer.insert("ID".into(), "peer".into());

        let mut client = Client::new(ctx());
        for value in [
            Value::Dictionary(peer),
            "строка".into(),
            Value::Integer(1.into()),
        ] {
            let response = client.call("SETUP", "rtsp://x/1", &[], session_body(value));
            assert_eq!(response.status, 200);
            let reply = plist::from_bytes::<Value>(&response.body).unwrap();
            assert!(
                reply.as_dictionary().unwrap()["timingPeerInfo"]
                    .as_dictionary()
                    .is_some_and(|d| d.contains_key("Addresses"))
            );
        }
        assert_eq!(
            client
                .call("TEARDOWN", "rtsp://x/1", &[], Vec::new())
                .status,
            200
        );
    }
}
