# MRP (MediaRemote): кадр, protobuf, каталог сообщений и последовательности

Срез: 3 декабря 2026. Приведённые факты проверены и достоверны. Метки:
`[CODE]` — реализация здесь, `[F]` — проверенный факт, `[UNKNOWN]` — не
установлено. Полный справочник по полям (609 маппингов) остаётся в
`AIRPLAY-WIRE-SPEC.md`, §9 и Appendix A; этот документ описывает протокол как
последовательность и объясняет, что где лежит побайтно.

## 1. Место в стеке

MRP не имеет собственного шифрования и собственного TCP-соединения с
приёмником. Он живёт **внутри потока данных AirPlay** `type 130`:

1. после pair-verify и `SETUP` отправитель просит поток 130 (`SETUP` с
   `type=130`, `controlPort`/`timingPort` уже известны);
2. ключи канала выводятся из общего секрета HAP: `seed` в `SETUP` +
   `accessory_data` (`ControlKeys`), шифр — ChaCha20-Poly1305;
3. поверх открытого канала идут транспортные кадры MRP.

Следствия, важные для отладки: MRP нельзя «послушать» без ключей; счётчик
nonce относится к каналу, а не к MRP-кадру; разрыв канала обнуляет состояние
и требует нового `SETUP`/`RECORD`, а не повторной отправки сообщений.

## 2. Транспортный кадр (32 байта)

| Смещение | Размер | Поле | Значение |
| --- | --- | --- | --- |
| 0..4 | 4 | `len` | длина всего кадра в BE, **включая** 32-байтный заголовок |
| 4..8 | 4 | вид | ASCII `sync` — сообщения, `rply` — подтверждение |
| 8..16 | 8 | — | нули |
| 16..20 | 4 | `cmnd` | ASCII `cmnd` у `sync`, нули у `rply` |
| 20..28 | 8 | `seq` | номер кадра u64 BE |
| 28..32 | 4 | — | нули |

Тело — plist: `{ params: { data: <protobuf>, ... } }`. `data` — единственное
обязательное поле; остальные ключи `params` не разбираются (в захватах там
встречается только служебное).

Лимиты `[CODE]`: 4 MiB на кадр, 8192 поля в protobuf-дереве, 128 сообщений в
очереди; превышение — ошибка, а не усечение.

## 3. Protobuf

Кодогенерации нет: сообщение — `Node(Vec<(u32, Value)>)`, где `u32` — номер
поля. `Value`: `Varint(u64)`, `Fixed64`, `Bytes/Vec<u8>`, `Fixed32`.

| wire_type | Смысл | В коде |
| --- | --- | --- |
| 0 | varint | `Value::Varint` |
| 1 | 64-бит fixed | `Value::Fixed64` |
| 2 | length-delimited | `Value::Bytes` (строки и вложенные сообщения — одно и то же) |
| 5 | 32-бит fixed | `Value::Fixed32` |
| 3/4 | группы | отклоняются |

Тег = `(field << 3) | wire_type`. `sint`/`zigzag` не используются: все
отрицательные числа кодируются как varint от дополнения до 64 бит, поэтому
`timestamp` и `position` читаются как `u64`. `[CODE]`

Вложенность: почти каждое сообщение — своё поддерево внутри
`ProtocolMessage`, поэтому «поле 1» значит разное на разных уровнях.

## 4. Два независимых числа: `type` и поле-расширение

Это главный источник путаницы при чтении дампов. На верхнем уровне
`ProtocolMessage`:

- поле **1** `type` — номер **kind** (например 15 = `DEVICE_INFO_MESSAGE`);
- полезная нагрузка лежит в **другом** номере поля — расширении (например 20 =
  `deviceInfoMessage`).

То есть `type=15`, а тело — в поле 20. Номера kind и номера расширений не
совпадают и не обязаны: совпадение — частный случай. `[F]`

### 4.1. Конверт

| Номер | Поле | Назначение |
| --- | --- | --- |
| 1 | `type` | kind сообщения |
| 2 | `identifier` | строка корреляции запрос/ответ |
| 3 | `authenticationToken` | токен авторизации (в реализованном сценарии не используется) |
| 4 | `errorCode` | код ошибки в ответе |
| 5 | `timestamp` | u64, микросекунды с эпохи |
| 78 | `errorDescription` | текст ошибки |
| 85 | `uniqueIdentifier` | uid (например для `origin`) |

### 4.2. Расширения (выборка, полный список — `schema.rs`)

| Поле | Сообщение | Поле | Сообщение |
| --- | --- | --- | --- |
| 6 | `sendCommandMessage` | 51 | `setNowPlayingPlayerMessage` |
| 7 | `sendCommandResultMessage` | 52 | `modifyOutputContextRequestMessage` |
| 9 | `setStateMessage` | 53 | `getVolumeMessage` |
| 10 | `setArtworkMessage` | 54 | `getVolumeResultMessage` |
| 11 | `registerHIDDeviceMessage` | 55 | `setVolumeMessage` |
| 13 | `sendHIDEventMessage` | 56 | `volumeDidChangeMessage` |
| 16 | `notificationMessage` | 57 | `removeClientMessage` |
| 20 | `deviceInfoMessage` | 59 | `updateClientMessage` |
| 21 | `clientUpdatesConfigMessage` | 60 | `updateContentItemMessage` |
| 22 | `volumeControlAvailabilityMessage` | 61 | `updateContentItemArtworkMessage` |
| 27 | `registerForGameControllerEventsMessage` | 62 | `updatePlayerMessage` |
| 28 | `keyboardMessage` | 63 | `promptForRouteAuthorizationMessage` |
| 29 | `getKeyboardSessionMessage` | 64 | `promptForRouteAuthorizationResponseMessage` |
| 30 | `textInputMessage` | 65 | `presentRouteAuthorizationStatusMessage` |
| 33 | `registerVoiceInputDeviceMessage` | 68 | `volumeControlCapabilitiesDidChangeMessage` |
| 35 | `setRecordingStateMessage` | 69 | `updateOutputDeviceMessage` |
| 36 | `sendVoiceInputMessage` | 70 | `removeOutputDevicesMessage` |
| 37 | `playbackQueueRequestMessage` | 71 | `remoteTextInputMessage` |
| 38 | `transactionMessage` | 72 | `getRemoteTextInputSessionMessage` |
| 39 | `cryptoPairingMessage` | 75 | `setDefaultSupportedCommandsMessage` |
| 42 | `setConnectionStateMessage` | 82 | `setDiscoveryModeMessage` |
| 43 | `sendButtonEventMessage` | 83 | `updateEndPointsMessage` |
| 44 | `setHiliteModeMessage` | 84 | `removeEndpointsMessage` |
| 45 | `wakeDeviceMessage` | 86 | `playerClientPropertiesMessage` |
| 46 | `genericMessage` | 87 | `originClientPropertiesMessage` |
| 47 | `sendPackedVirtualTouchEventMessage` | 88/89 | `audioFadeMessage` / `audioFadeResponseMessage` |
| 50 | `setNowPlayingClientMessage` | 94 | `configureConnectionMessage` |

## 5. Каталог `type` (0..120)

Полный список номеров — `schema::kind`. Ниже — все, что встречаются, включая
пропуски в нумерации; пропуск номера означает «не документирован», а не
«не используется».

| # | Сообщение | # | Сообщение |
| --- | --- | --- | --- |
| 0 | UNKNOWN | 44 | SEND_LYRICS_EVENT |
| 1 | SEND_COMMAND | 46 | SET_NOW_PLAYING_CLIENT |
| 2 | SEND_COMMAND_RESULT | 47 | SET_NOW_PLAYING_PLAYER |
| 3 | GET_STATE | 48 | MODIFY_OUTPUT_CONTEXT_REQUEST |
| 4 | SET_STATE | 49 | GET_VOLUME |
| 5 | SET_ARTWORK | 50 | GET_VOLUME_RESULT |
| 6 | REGISTER_HID_DEVICE | 51 | SET_VOLUME |
| 7 | REGISTER_HID_DEVICE_RESULT | 52 | VOLUME_DID_CHANGE |
| 8 | SEND_HID_EVENT | 53 | REMOVE_CLIENT |
| 9 | SEND_HID_REPORT | 54 | REMOVE_PLAYER |
| 10 | SEND_VIRTUAL_TOUCH_EVENT | 55 | UPDATE_CLIENT |
| 11 | NOTIFICATION | 56 | UPDATE_CONTENT_ITEM |
| 12 | CONTENT_ITEMS_CHANGED_NOTIFICATION | 57 | UPDATE_CONTENT_ITEM_ARTWORK |
| 15 | DEVICE_INFO | 58 | UPDATE_PLAYER |
| 16 | CLIENT_UPDATES_CONFIG | 59 | PROMPT_FOR_ROUTE_AUTHORIZATION |
| 17 | VOLUME_CONTROL_AVAILABILITY | 60 | PROMPT_FOR_ROUTE_AUTHORIZATION_RESPONSE |
| 18 | GAME_CONTROLLER | 61 | PRESENT_ROUTE_AUTHORIZATION_STATUS |
| 19 | REGISTER_GAME_CONTROLLER | 62 | GET_VOLUME_CONTROL_CAPABILITIES |
| 20 | REGISTER_GAME_CONTROLLER_RESPONSE | 63 | GET_VOLUME_CONTROL_CAPABILITIES_RESULT |
| 21 | UNREGISTER_GAME_CONTROLLER | 64 | VOLUME_CONTROL_CAPABILITIES_DID_CHANGE |
| 22 | REGISTER_FOR_GAME_CONTROLLER_EVENTS | 65 | UPDATE_OUTPUT_DEVICE |
| 23 | KEYBOARD | 66 | REMOVE_OUTPUT_DEVICES |
| 24 | GET_KEYBOARD_SESSION | 67 | REMOTE_TEXT_INPUT |
| 25 | TEXT_INPUT | 68 | GET_REMOTE_TEXT_INPUT_SESSION |
| 26 | GET_VOICE_INPUT_DEVICES | 69 | REMOVE_OUTPUT_DEVICES2 |
| 27 | GET_VOICE_INPUT_DEVICES_RESPONSE | 70 | PLAYBACK_SESSION_REQUEST |
| 28 | REGISTER_VOICE_INPUT_DEVICE | 71 | PLAYBACK_SESSION_RESPONSE |
| 29 | REGISTER_VOICE_INPUT_DEVICE_RESPONSE | 72 | SET_DEFAULT_SUPPORTED_COMMANDS |
| 30 | SET_RECORDING_STATE | 73 | PLAYBACK_SESSION_MIGRATE_REQUEST |
| 31 | SEND_VOICE_INPUT | 74 | PLAYBACK_SESSION_MIGRATE_RESPONSE |
| 32 | PLAYBACK_QUEUE_REQUEST | 75 | PLAYBACK_SESSION_MIGRATE_BEGIN |
| 33 | TRANSACTION | 76 | PLAYBACK_SESSION_MIGRATE_END |
| 34 | CRYPTO_PAIRING | 77 | UPDATE_ACTIVE_SYSTEM_ENDPOINT |
| 35 | GAME_CONTROLLER_PROPERTIES | 101 | SET_DISCOVERY_MODE |
| 36 | SET_READY_STATE | 102 | UPDATE_END_POINTS |
| 37 | DEVICE_INFO_UPDATE | 103 | REMOVE_ENDPOINTS |
| 38 | SET_CONNECTION_STATE | 104 | PLAYER_CLIENT_PROPERTIES |
| 39 | SEND_BUTTON_EVENT | 105 | ORIGIN_CLIENT_PROPERTIES |
| 40 | SET_HILITE_MODE | 106 | AUDIO_FADE |
| 41 | WAKE_DEVICE | 107 | AUDIO_FADE_RESPONSE |
| 42 | GENERIC | 120 | CONFIGURE_CONNECTION |
| 43 | SEND_PACKED_VIRTUAL_TOUCH_EVENT | | |

Используются в этом репозитории `[CODE]`: 1/2, 3/4, 15, 16, 37, 38, 46/47,
48, 49/50/51/52, 59/60/61, 62/63/64, 65, 69, 104/105 и служебный 42.
Остальные номера известны по схеме, но их тела и порядок применения в наших
сценариях не проверялись.

## 6. Ключевые сообщения по полям

### 6.1. `DEVICE_INFO` (type 15, поле 20)

Приёмник объявляет себя: `name`, `model` (`AudioAccessory5,1`), `localizedModel`,
`uid` (`psi` из `/info`), `groupID` (`pi`), `systemApp` bundle id,
`protocolVersion`, `lastSupportedMessageType`. Отправитель кэширует это и
показывает имя в списке устройств. `[CODE]`

### 6.2. `SET_STATE` (type 4, поле 9)

Основной носитель «сейчас играет»: `displayID`, `playbackState`,
`nowPlayingInfo` (title/artist/album/duration/elapsedTime/contentIdentifier/
artworkIdentifier), `supportedCommands`, `playbackQueue`. Приёмник отвечает тем
же сообщением с `identifier` из запроса. `[CODE]`

### 6.3. `SEND_COMMAND` (type 1, поле 6) и результат

Тело: `command` (enum ниже), `options` (`sourceId`, `mediaType`,
`externalPlayerCommand`).

| `command` | Значение | `command` | Значение |
| --- | --- | --- | --- |
| 0 | Unknown | 18 | SkipForward |
| 1 | Play | 19 | SkipBackward |
| 2 | Pause | 20 | ChangePlaybackRate |
| 3 | TogglePlayPause | 21 | RateTrack |
| 4 | Stop | 22 | LikeTrack |
| 5 | NextTrack | 23 | DislikeTrack |
| 6 | PreviousTrack | 24 | BookmarkTrack |
| 7 | AdvanceShuffleMode | 45 | SeekToPlaybackPosition |
| 8 | AdvanceRepeatMode | 46 | ChangeRepeatMode |
| 9 | BeginFastForward | 47 | ChangeShuffleMode |
| 10 | EndFastForward | 53 | EnableLanguageOption |
| 11 | BeginRewind | 54 | DisableLanguageOption |
| 12 | EndRewind | | |
| 13/14 | Rewind/FastForward 15 с | | |
| 15/16 | Rewind/FastForward 30 с | | |

Ответ — `SEND_COMMAND_RESULT` (type 2, поле 7) с `command` и `status`;
`status = 0` — успех, иначе `SendError`: 1 ApplicationNotFound, 2
ConnectionFailed, 3 Ignored, 4 CouldNotLaunchApplication, 5 TimedOut,
6 OriginDoesNotExist, 7 InvalidOptions, 8 NoCommandHandlers,
9 ApplicationNotInstalled, 10 NotSupported. `[CODE]` `[F]`

### 6.4. Громкость

| type | Поле | Тело |
| --- | --- | --- |
| 49/50 | 53/54 | `GET_VOLUME` → `GET_VOLUME_RESULT` (`volume`, `outputDeviceUID`) |
| 51 | 55 | `SET_VOLUME`: `volume` 0..1, `outputDeviceUID` |
| 52 | 56 | `VOLUME_DID_CHANGE` (уведомление источнику) |
| 17 | 22 | `VOLUME_CONTROL_AVAILABILITY` |
| 62/63/64 | — | capabilities: запрос, результат, изменение |

`SET_VOLUME` без `outputDeviceUID` адресуется «себе»; с uid — конкретному
выходу. `[CODE]`

### 6.5. Выходы и контекст

`UPDATE_OUTPUT_DEVICE` (65/69) объявляет устройство вывода: `uid`, `name`,
`modelID`, `deviceType`, `isClusterLeader`, `supportsVolume`, `clusterID`.
`MODIFY_OUTPUT_CONTEXT_REQUEST` (48/52) приносит два независимых списка —
устройства и кластеры, каждый с операциями add/remove/set; пустое повторяемое
поле **не** означает сброс. `[CODE]`

### 6.6. Авторизация маршрута (PIN)

| type | Поле | Тело |
| --- | --- | --- |
| 59 | 63 | `PROMPT_FOR_ROUTE_AUTHORIZATION`: `route`, `inputType` |
| 60 | 64 | ответ: `response` — введённый код строкой |
| 61 | 65 | `PRESENT_ROUTE_AUTHORIZATION_STATUS`: `route`, `status` |

`status`: 0 — запрос показан, 2 — принято, 5 — отклонено/неверно. Приёмник
показывает запрос, ждёт ответа и только затем отвечает статусом; без
`identifier` ответ не сопоставить. `[CODE]`

### 6.7. `SET_CONNECTION_STATE` (38/42)

`state`: 0 None, 1 Connecting, 2 Connected, 3 Disconnected. Отправитель
присылает `Connected` после установки канала и `Disconnected` при уходе;
приёмник использует это как признак жизни, а не как команду. `[CODE]`

## 7. Последовательность установления

```
C→R SETUP type=130        (после pair-verify)         — канал
R→C RECORD                                            — канал открыт
C→R DEVICE_INFO (15)                                  — кто ты
R→C DEVICE_INFO (15) + rply, identifier
C→R CLIENT_UPDATES_CONFIG (16)                         — что умеет клиент
C→R SET_CONNECTION_STATE (38) state=2
C→R SET_NOW_PLAYING_CLIENT (46) / PLAYER (47)          — чей это плеер
C→R SET_STATE (4) / UPDATE_CLIENT (55)                 — карточка
R→C те же с rply
C→R SET_VOLUME (51) ⇄ R→C VOLUME_DID_CHANGE (52)       — громкость
C→R SEND_COMMAND (1)   ⇄ R→C SEND_COMMAND_RESULT (2)   — play/pause/seek
```

Механика подтверждений побайтно: на каждый входящий `sync` отвечают **пустым**
`rply` с тем же `seq` (тело отсутствует, `len = 32`); содержательный ответ
приходит отдельным `sync` с тем же `identifier` в конверте. Поэтому «ответа» в
одном кадре нет: подтверждение доставки и ответ на команду — разные кадры.

## 8. Границы и неизвестное

Не проверено живым устройством в этом срезе: `PLAYBACK_SESSION_*` (70–76),
`PLAYBACK_QUEUE_REQUEST` (32) с непустой очередью, текстовый ввод и
голосовые устройства (23–31), game controller (18–22), `AUDIO_FADE` (106/107),
`CONFIGURE_CONNECTION` (120). Их номера и поля известны по схеме, порядок
применения — нет.

Отдельно `[UNKNOWN]`: смысл `cmnd` в заголовке кадра; правила, по которым
Apple выбирает между `SET_STATE` и `UPDATE_CLIENT` для одного и того же
изменения; формат `playbackQueue` для видео.

## 9. Источники

- `crates/mrp/src/frame.rs` — кадр;
- `crates/mrp/src/wire.rs` — protobuf;
- `crates/mrp/src/schema.rs` — номера kind, полей и расширений (609 маппингов);
- `crates/mrp/src/messages.rs` — `DeviceInfo`, `SetState`, громкость;
- `crates/mrp/src/authorization.rs` — 59/60/61;
- `crates/mrp/src/output_context.rs` — 48/52;
- `docs/AIRPLAY-WIRE-SPEC.md` §9 — справочник полей и захваты.
