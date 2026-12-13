# Companion Link: кадры, OPACK, pair-verify, сессии и команды

Срез: 3 декабря 2026. Приведённые факты проверены и достоверны. `[CODE]` —
`crates/companion`, `[F]` — проверенный факт, `[UNKNOWN]` — не установлено.

Companion — не медиатранспорт. Это отдельное TCP-соединение для пульта:
кнопки, тачпад, клавиатура, медиакоманды Apple TV. Оно не имеет отношения к
`shk`/`ekey` из AirPlay и не переносит аудио/видео.

## 1. Кадр

| Смещение | Размер | Поле |
| --- | --- | --- |
| 0 | 1 | тип кадра |
| 1..4 | 3 | длина полезной нагрузки в BE, **включая** 16-байтный тег после шифрования |
| 4.. | — | полезная нагрузка (OPACK) |

Предел полезной нагрузки — 4 MiB; больше считается мусором и рвёт соединение.

| Байт | Тип | Когда |
| --- | --- | --- |
| 0 | Unknown | не распознан |
| 1 | NoOp | подтверждение/такт |
| 3 | PairSetupStart | HAP pair-setup, старт |
| 4 | PairSetupNext | HAP pair-setup, продолжение |
| 5 | PairVerifyStart | проверка пары, наш эфемерный ключ |
| 6 | PairVerifyNext | ответ/продолжение pair-verify |
| 7 | Unencrypted | данные до шифрования |
| 8 | Encrypted | шифрованные данные после verify |
| 9 | Plain | данные без криптослоя |
| 10/11 | PairingRequest / PairingResponse | сохранение пары (в клиенте не используется) |
| 16/17 | SessionStartRequest / Response | транспортный уровень сессии (в клиенте не используются) |
| 18 | SessionData | команды и события |
| 32/33/34 | FamilyIdentity{Request,Response,Update} | идентичность семьи |

`[CODE]` Кадры 10/11, 32–34 объявлены, но сценариев для них нет.

## 2. Шифрование

После pair-verify каждый кадр типа 8 — ChaCha20-Poly1305:

- ключ записи — `ClientEncrypt-main`, ключ чтения — `ServerEncrypt-main`;
- nonce — счётчик кадра, 12 байт little-endian (обнуляется на новом
  соединении, не на новом кадре);
- AAD — 4-байтный заголовок как есть, поэтому длина в заголовке уже включает
  тег;
- тег — 16 байт в конце нагрузки; несовпадение — ошибка кадра, а не пропуск.

Кадры 7 и 9 криптослоя не имеют: 7 — до установления ключей, 9 — служебный
plain.

## 3. OPACK

Компактный формат: тег = тип + длина/значение в одном байте.

| Тег | Значение |
| --- | --- |
| `0x01` / `0x02` | true / false |
| `0x04` | null |
| `0x05` + 16 | UUID |
| `0x08..0x2F` | целое 0..39 (значение = тег − `0x08`) |
| `0x30` / `0x31` / `0x32` / `0x33` | целое 1/2/4/8 байт LE |
| `0x35` / `0x36` | float 4/8 байт LE |
| `0x40..0x60` | строка до 32 байт (длина = тег − `0x40`) |
| `0x61`/`0x62`/`0x63`/`0x64` | строка с длиной 1/2/3/4 байта |
| `0x70..0x90` | данные до 32 байт (длина = тег − `0x70`) |
| `0x91`/`0x92`/`0x93`/`0x94` | данные с длиной 1/2/4/8 байт |
| `0xD0..0xDF` | массив; нижняя тетрада — число элементов, при `0xF` далее `0x03` + 4-байтная длина |
| `0xE0..0xEF` | словарь, то же правило |
| `0xA0..0xC4` | ссылка на уже встреченное значение |

Строки — UTF-8. Ключи словаря тоже OPACK-строки. `[CODE]`

## 4. Pair-verify

Внутри OPACK-кадра лежит словарь с TLV8 под ключом `_pd`
(`PAIRING_DATA`). Обмен — два кадра 5/6, оба несут `_pd`.

1. `PairVerifyStart`: TLV с нашим эфемерным X25519-ключом.
2. Приёмник отвечает своим ключом и шифрованным блоком.
3. Общий секрет = X25519(наш приватный, его публичный).
4. Ключ расшифровки блока: `HKDF-SHA512(shared, info = "Pair-Verify-Encrypt-Info")`.
5. Расшифровка — ChaCha20-Poly1305 с nonce `PV-Msg02` (12 байт, ASCII).
6. Внутри — TLV с подписью; ответ шифруется тем же ключом с nonce `PV-Msg03`.
7. Итоговые ключи канала: `HKDF-SHA512(shared, info = "ClientEncrypt-main")` и
   `...("ServerEncrypt-main")`, по 32 байта.

Подпись проверяется долговременным ключом пары из pair-setup (Ed25519);
pair-setup — обычный HAP SRP, кадры 3/4, PIN вводится на экране Apple TV.

`[CODE]` `[F]` Таймаут задаёт вызывающий: `deadline` на каждый обмен
(в сервисе пульта запись ограничена `WRITE_TIMEOUT = 5 с`); молчание —
`Error::Timeout`, неверный тип ответа — `Session`.

## 5. Сессия и конверт

Конверт (OPACK-словарь):

| Ключ | Значение |
| --- | --- |
| `_i` | идентификатор команды (`_sessionStart`, `_hidC`, `_hidT`, `_mcc`, …) |
| `_t` | 1 = событие, 2 = запрос, 3 = ответ |
| `_c` | содержимое |
| `_x` | идентификатор обмена (только запрос/ответ) |
| `_em` | метка ошибки в ответе: команда отклонена |

`_sessionStart` — обычный зашифрованный кадр (тип 8) с OPACK-конвертом
`{_i: "_sessionStart", _t: 2, _c: {_srvT: "com.apple.tvremoteservices",
_sid: <локальный u32>}, _x}`; ответ приносит `_c._sid` приёмника. Для
`_sessionStop` в `_sid` собирается пара: `(remote << 32) | local`. Приёмник
отвечает на тот же `_x`; событие без нашего `_x` пропускается.

Типы кадров 16/17 (`SessionStartRequest/Response`) объявлены для транспортного
уровня, но клиент ими не пользуется: команды сессии идут как 8/18.

`TVRCSessionStart` с `ProtocolVersionKey = "1.2"` нужен на tvOS 26 до
`FetchAttentionState`.

## 6. Команды

### 6.1. HID (`_hidC`, поле `_hidC` = код, `_hBtS` = 1 нажатие / 2 отпускание)

| Код | Кнопка | Код | Кнопка |
| --- | --- | --- | --- |
| 1 | Up | 11 | Screensaver |
| 2 | Down | 12 | Sleep |
| 3 | Left | 13 | Wake |
| 4 | Right | 14 | PlayPause |
| 5 | Menu | 15 | ChannelIncrement |
| 6 | Select | 16 | ChannelDecrement |
| 7 | Home | 17 | Guide |
| 8 | VolumeUp | 18 | PageUp |
| 9 | VolumeDown | 19 | PageDown |
| 10 | Siri | | |

### 6.2. Медиакоманды (`_mcc`)

| Код | Команда | Код | Команда |
| --- | --- | --- | --- |
| 1 | Play | 8 | FastForwardBegin |
| 2 | Pause | 9 | FastForwardEnd |
| 3 | NextTrack | 10 | RewindBegin |
| 4 | PreviousTrack | 11 | RewindEnd |
| 5 | GetVolume | 12 | GetCaptionSettings |
| 6 | SetVolume | 13 | SetCaptionSettings |
| 7 | SkipBy | | |

### 6.3. Тачпад (`_touchStart` / `_hidT` / `_touchStop`)

`_touchStart` — `{_height: 1000.0, _width: 1000.0, _tFl: 0}` (Double, не Int);
ответ несёт идентификатор устройства касания. Событие `_hidT` — `_t = 1`
(событие), но `_x` присутствует, `_c = {_ns, _tFg: 1, _tPh, _cx, _cy}`.

| `_tPh` | Фаза |
| --- | --- |
| 1 | Press |
| 3 | Hold |
| 4 | Release |
| 5 | Click |

Координаты `0..=1000`, начало — левый верхний угол; вне диапазона
прижимаются к границе. `_ns` — наносекунды с момента соединения.

### 6.4. Прочее

`FetchAttentionState` (состояние системы 1 Asleep, 2 Screensaver, 3 Awake,
4 Idle), `_subscribe`/`_unsubscribe` на события, текстовый ввод (`_tiStart`,
`_tiStop`, `_ti`), `TVRCSessionStart`. Полный список идентификаторов —
`commands.rs`.

## 7. Последовательность

```
TCP connect (порт из RP/TXT-обнаружения)
C→S  5  PairVerifyStart  {_pd: TLV(pub)}        — без шифрования
S→C  6  PairVerifyNext   {_pd: TLV(pub, enc)}   — без шифрования
C→S  6  PairVerifyNext   {_pd: TLV(enc)}        — без шифрования
      — ключи канала выведены —
C→S  8  _systemInfo  (непустой _i — иначе нет TVSystemStatus)
C→S  8  _touchStart  {_height, _width, _tFl}
C→S  8  _sessionStart {_srvT, _sid}
S→C  8  ответ {_cid/_sid}
C→S  8  TVRCSessionStart {ProtocolVersionKey: "1.2"}
C→S  8  _tiStart
C→S  8  подписка _iMC
C→S  8  _hidC / _hidT / _mcc ...                — команды
S→C  8  ответы, события (TVSystemStatus и др.)
      — выход —
C→S  8  снятие подписок → _sessionStop {_sid: remote<<32|local}
C→S  8  _touchStop → _tiStop
```

## 8. Границы

Проверено `[CODE]`: кадрирование, OPACK, pair-verify с векторами, сессии,
HID/тач/медиа-команды, `_sessionStop`. Не проверено: `PairingRequest/Response`
(10/11), `FamilyIdentity*` (32–34), поведение при нескольких одновременных
сессиях, реакция приёмника на неверный `_sid`. `[UNKNOWN]`: как приёмник
выбирает `_sessionStart`-ответ при занятой сессии; формат `_captionSettings`.

## 9. Источники

- `crates/companion/src/frame.rs` — кадры и шифрование;
- `crates/companion/src/opack.rs` — теги;
- `crates/companion/src/auth.rs` — pair-verify, TLV, ключи;
- `crates/companion/src/session.rs` — конверт, `_x`-корреляция, таймауты;
- `crates/companion/src/commands.rs` — все идентификаторы и коды;
- `docs/COMPANION-SESSION-20261126.md`, `COMPANION-REMOTE-20261125.md`,
  `COMPANION-TOUCH-20261125.md` — захваты и подтверждения.
