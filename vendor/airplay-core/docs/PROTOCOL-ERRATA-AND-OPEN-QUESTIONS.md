# Реестр исправлений и неизвестных данных протоколов

Срез: 3 декабря 2026, коммит `a8fb636` (`origin/main`). Номера строк и ссылки ниже относятся к этому коммиту; после слияния они могут сместиться, поэтому привязку к тесту указывать важнее номера. Этот документ — рабочий реестр для развития документации и проверки ядра. Он не является официальной спецификацией и не утверждает совместимость с конкретной версией устройства без отдельного теста. Старые датированные документы сохраняют исторический контекст; актуальную реализацию сверять с кодом и [STATUS](STATUS.md). Порядок работ и критерии закрытия пунктов — [RESEARCH-PLAN](RESEARCH-PLAN.md).

Обозначения: **исправлено** — утверждение уточнено ниже; **открыто** — точного ответа нет; **признак** — идентификатор или имя присутствует, но связь с сетевым поведением ещё не доказана. Для каждой закрытой задачи фиксировать версию ОС, роль отправителя/приёмника, тест, формат входа/выхода и границы результата. Не переносить результаты между профилями без отдельной проверки.

## Исправления и противоречия

| ID | Статус | Что исправить / уточнить | Проверка в проекте |
| --- | --- | --- | --- |
| C-01 | исправлено в этом реестре | Формулировка в [FAIRPLAY-V2](FAIRPLAY-V2.md), что classic AP1 RX отсутствует и любой ANNOUNCE возвращает 501, устарела. В текущем коде есть ограниченный открытый RAOP RX; неподдержанные шифрованные ANNOUNCE отклоняются. Это не доказывает совместимость macOS Music. | [RAOP](../services/media/src/raop.rs), [STATUS](STATUS.md); уточнено в R-01 |
| C-02 | открыто | Утверждение «протокол v2 известен полностью» в FAIRPLAY-V2 шире имеющейся проверки: там же отмечено отсутствие полного публичного набора векторов M2/ответ/ekey. Считать описанные размеры и поля характеристиками конкретных профилей, а не исчерпывающей спецификацией всех версий. | [FairPlay](../crates/fairplay/src/lib.rs), [FAIRPLAY-V2](FAIRPLAY-V2.md) |
| C-03 | открыто | Названия metadata bits 15/16 расходятся между описаниями. Код назначает bit 15 `METADATA_PROGRESS`, bit 16 `METADATA_ARTWORK`; [wire reference](AIRPLAY-WIRE-SPEC.md) отмечает противоположное именование в одном из описаний. Сохранять числовые значения, не переименовывать на основании одного имени; проверить по независимым сценариям progress/artwork. | [device](../crates/device/src/lib.rs), [тесты](../crates/device/tests/capability_bits.rs); уточнено в R-02 |
| C-04 | открыто | Комментарий в коде `MIRROR_RECEIVER` о том, что «только» такой mask заставляет iOS 18 присылать `ekey`, нельзя считать универсальным правилом всех сборок, моделей и режимов. Проверить разные маски и переговоры при неизменных остальных настройках. | [device](../crates/device/src/lib.rs), [wire reference §2](AIRPLAY-WIRE-SPEC.md); уточнено в R-03 |
| C-05 | исправлено в этом реестре | В [COMPONENTS-AND-NAMING](COMPONENTS-AND-NAMING.md) есть историческое описание Companion как заглушки и отдельного бинарника. Текущий статус описывает экспериментальную реализацию Companion и библиотечный runtime. Проверять актуальное дерево и не переносить состояние старого среза на текущую ветку. | [STATUS](STATUS.md), [companion](../crates/companion/) |
| C-06 | открыто | Строки с `fairplay-client`, именами FairPlay или сообщениями о защищённом буфере не доказывают, что конкретный материал, заставка или поток защищён DRM. AirPlay pairing/FairPlay setup, транспортное шифрование и лицензирование защищённого контента необходимо документировать отдельно. | [FAIRPLAY-V2](FAIRPLAY-V2.md), [SECURITY](SECURITY.md); уточнено в R-07 |

## Проверено по коду (`a8fb636`)

Ниже — только то, что читается из текущего дерева, с указанием файла и теста. Это проверка кода, а не поведения устройств: ни одна запись не подтверждает, что реальный отправитель или приёмник поступит так же.

### R-01 — Признак шифрованного classic ANNOUNCE (уточняет C-01)

[raop.rs](../services/media/src/raop.rs): `parse_sdp` и `Raop::announce`; тесты `encryption_is_rejected_not_ignored` и `rejected_announce_clears_previous_format`.

| Вход SDP | Разбор | Ответ |
| --- | --- | --- |
| есть `a=rsaaeskey:` / `a=fpaeskey:` / `a=aesiv:` в любой строке | `Encrypted` | 501 |
| есть `a=et:`, ни один элемент списка не равен `0` (например `et:1`) | `Encrypted` | 501 |
| `a=et:0` или `a=et:0,1` без обёрнутого ключа | открытый поток | 200 |
| признаков `a=et:` и ключей нет | открытый поток | 200 |
| `Content-Type` без `application/sdp` | не разбирается | 415 |

Тестом закреплено, что отклонённый ANNOUNCE сбрасывает ранее принятый формат: последующий `SETUP` не может переиспользовать открытый формат прошлой попытки. Ключи не извлекаются и не применяются; RSA- и FairPlay-путей для RX в коде нет.

Остаётся неизвестным: (1) приходит ли `a=aesiv:` без обёрнутого ключа у какого-либо отправителя для открытого потока — текущий код в этом случае отказывает; (2) означает ли отсутствие `a=et:` именно открытый профиль у всех отправляющих сборок; (3) достаточно ли 501, чтобы отправитель перешёл к открытому профилю или завершил сессию — код ответа проверен, реакция отправителя нет. Сверка правила с `shairport-sync` 5.6.3 взята из комментария кода и здесь независимо не проверялась.

### R-02 — metadata bits 15/16/17: код, тест и цитируемая маска расходятся (уточняет C-03)

- [device](../crates/device/src/lib.rs): bit 15 — `METADATA_PROGRESS`, bit 16 — `METADATA_ARTWORK`, bit 17 — `METADATA_TEXT`.
- Ни один путь кода не ветвится по этим битам: вне определений они встречаются только в маске `AUDIO_RECEIVER` и в тестах — проверках нумерации [capability_bits](../crates/device/tests/capability_bits.rs) и фикстуре `profile_info_txt`. Имя бита сейчас не влияет ни на разбор метаданных, ни на их выдачу, поэтому расхождение из C-03 нельзя закрыть тестом репозитория.
- Комментарий к `AUDIO_RECEIVER` называет маску `0x1C340405D4A00`, а сама константа равна `0x1C340405FCA00`; различаются ровно биты 15 и 17. Тест `audio_receiver_matches_shairport_sync` фиксирует значение константы и строку `0x405FCA00,0x1C340`, литерал из комментария не проверяется.
- Следствие для C-03: в цитируемой маске bit 16 выставлен, а 15 и 17 — нет. То есть имя «16 = artwork» с ней согласуется, а «15 = progress» и «17 = text» внешнего подтверждения в репозитории не имеют, хотя `AUDIO_RECEIVER` объявляет все три.
- Что нужно: снятое объявление features (TXT или `/info`) с точным значением, затем маски, отличающиеся одним битом, и сценарии «только artwork» и «только progress». До этого сохранять числовые значения и не переименовывать биты.

### R-03 — Два зеркальных mask расходятся битом 27 (уточняет C-04)

- `Features::MIRROR_RECEIVER = 0x527FFEE6`: выставлены биты 1, 2, 5–7, 9–22, 25, 28, 30; бит 27 и все биты ≥ 32 сняты. `MIRROR_RECEIVER_HEVC` добавляет только bit 42.
- [wire reference §2](AIRPLAY-WIRE-SPEC.md) приводит для текущего UxPlay значение `0x5A7FFEE6` с bit 27 ON. Разница с константой — ровно bit 27, остальные биты совпадают.
- Комментарий к константе объясняет снятие бита 27 и утверждает, что `ekey` приходит только с этим набором; источник утверждения — сторонняя реализация и одна версия iOS 18.
- Тест `built_in_mirror_mask_preserves_its_current_bits` проверяет лишь то, что константа сохраняет снятые биты 27/40/41/48. Это защита от случайного изменения, а не свидетельство поведения iOS.
- Что нужно: одна сборка iOS, две маски, отличающиеся только битом 27, при неизменных остальных полях TXT и `/info`; фиксировать приход `ekey`, код ответа `SETUP` и начало потока. До этого нельзя утверждать, что снятие бита 27 необходимо.

## Статически проверено на сборках приёмников (3 декабря 2026)

Срез ниже — по конкретным сборкам: HomePod mini, audioOS 27.2 (24K122) и LG o22, 33.31.68.01, компонент `/usr/sbin/airplay`. Уровень доказательства — **признак**: строки, форматные строки и имена функций присутствуют в этом компоненте этой сборки. Ни один пункт не проверен сетевым обменом, запуском или дизассемблированием, и ни один список не является требованием протокола за пределами названной сборки.

### R-04 — Набор методов и путей различается между двумя приёмниками

| Свойство | HomePod mini 24K122, компонент приёмника | LG o22 33.31.68.01, `/usr/sbin/airplay` |
| --- | --- | --- |
| Строка списка методов (одна) | `ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, GET_PARAMETER, SET_PARAMETER, POST, GET, PUT` | `ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, FLUSHBUFFERED, TEARDOWN, OPTIONS, POST, GET, PUT` |
| `GET_PARAMETER` / `SET_PARAMETER` | в списке | отсутствуют в списке |
| `FLUSHBUFFERED` | отсутствует в списке | в списке |
| `PAUSE`, `PUT` | в списке | в списке |

Пути, найденные как отдельные строки в тех же компонентах:

| Группа | HomePod mini 24K122 | LG o22 33.31.68.01 |
| --- | --- | --- |
| Информация | `/info`, `/server-info` | `/info`, `/diag-info`, `/logs` |
| Управление воспроизведением | `/command`, `/play`, `/rate`, `/rateandanchortime`, `/scrub`, `/stop`, `/reverse`, `/playback-info`, `/action` | `/command` |
| Фото и презентация | `/photo`, `/slideshow-features`, `/slideshows/1`, `/present`, `/authorize` | нет в этой сборке |
| Pairing | `/pair-setup`, `/pair-setup-pin`, `/pair-pin-start`, `/pair-verify`, `/pair-add`, `/pair-remove`, `/pair-list` | те же и `/pairings` |
| FairPlay / ключи | `/fp-setup`, `/fp-setup2` | `/auth-setup`; строк FPS-путей в этой сборке нет |
| HomeKit-протокол поверх RTSP | нет в этой сборке | `/accessories`, `/characteristics`, `/config`, `/prepare`, `/resource` |
| Служебные | `/event`, `/feedback`, `/metrics`, `/perf`, `/configure`, `/ensure-pair-pin`, `/resources`, `/test` | `/feedback`, `/metrics`, `/secure-message`, `/configure`, `/identify`, `/developer`, `/system`, `/test` |

«Нет в этой сборке» — отсутствие строки в одном компоненте, не доказательство отсутствия на устройстве: реализация может жить в другом процессе или библиотеке (у LG рядом есть `airplay-adaptor` и приложение `LunaExecutable`, у Apple — тот же приёмник в другом процессе).

Следствие: оба приёмника объявляют `PAUSE` и `PUT`, но расходятся в `GET_PARAMETER`/`SET_PARAMETER` против `FLUSHBUFFERED`. Список методов нельзя считать инвариантом протокола и нельзя выводить совместимость из совпадения одной строки.

Сверка с текущим RX проекта ([rx.rs](../services/media/src/rx.rs), один диспетчер): обрабатываются `ANNOUNCE`, `SETUP`, `RECORD`, `FLUSH`, `FLUSHBUFFERED`, `SETRATEANCHORTIME`, `SETPEERS`/`SETPEERSX`, `SET_PARAMETER`, `GET_PARAMETER`, `TEARDOWN`, `POST /fp-setup`, `POST /fp-setup2` (отказ 421), `POST /command`, `/play`, `/action`, `/rate`, `/stop`, `/scrub`, `/playback-info`, `PUT /setProperty`, `POST|GET /getProperty`, `/feedback`, `/audioMode`, HLS-пути. В диспетчере нет `PAUSE`, `PUT` вне `/setProperty`, `/reverse`, `/volume`, `/server-info`, `/event`, `/present`, `/photo`, `/slideshow-features`. Нужно ли их добавлять — открытый вопрос: неизвестно, требует ли какая-либо отправляющая сборка этих вызовов для успешного сценария, и ответ нельзя получить из наличия строк у приёмника.

### R-05 — Представление features и statusFlags: что подтверждено, а что нет

- В обеих сборках присутствует одна и та же форматная строка `0x%X,0x%X`; в HomePod она соседствует с ключами `features`, `featuresEx`, `statusFlags`, `txtAirPlay`, в LG — с теми же ключами и `pairing.features`.
- Что это даёт: два 32-битных слова в одном текстовом значении, без ведущих нулей. **Порядок аргументов из форматной строки не выводится** — она одинаково читается при `low,high` и `high,low`. Для утверждения о порядке нужен снятый TXT с известной маской, а не строка формата. Разделение на два слова само по себе подтверждает, что 64-битная маска в тексте не помещается в одно число.
- В HomePod присутствует имя `_APAdvertiserInfoCreateAPSFeaturesFromTXTRecordEx` — разбор features из TXT-записи отдельной функцией. Это признак пути, а не описание формата: какие ключи и какой порядок она принимает, из имени не следует.
- В HomePod есть формат лога ` SystemFlags=0x%04X` — то есть системные/статусные флаги печатаются как 16-битное значение. Это относится к логу этой сборки; связь с полем `statusFlags` в `/info` или с TXT-ключом `sf` не доказана.
- Остаётся неизвестным: какие биты `featuresEx` дублируют `features`, а какие добавляются; ширина `statusFlags` в `/info` и `sf` в TXT (16 или 32 бита); правило, по которому приёмник выбирает между `features` и `featuresEx` при ответе.

### R-06 — Модель сессий и вытеснение (HomePod mini 24K122)

Признаки в компоненте приёмника:

- Четыре вида сессий в сообщениях: `Started audio session`, `Started video session`, `Started %@ presentation session`, `music mode video`; идентификатор сессии печатается как `%u` (32-битный), идентификатор устройства — как `0x%llx` (64-битный), рядом трёхсимвольный признак `(%c%c%c)`.
- Явные решения о замене: `*** Hijacking <kind> session ID %u, device 0x%llx for <kind> device 0x%llx` и `### Denying interruption of <kind> from device 0x%llx for <kind> from device 0x%llx`. То есть новая сессия либо вытесняет текущую, либо получает отказ — по паре «вид новой сессии → вид текущей».
- Идемпотентность по идентификатору: `Ignoring stop <kind> with stale session ID %u ... (current session ID %u, device 0x%llx)`. Остановка с устаревшим ID не завершает текущую сессию.
- Имена функций того же компонента: `_APReceiverSessionManagerCanHijack`, `_APReceiverSessionManagerHijack`, `_APReceiverSessionManagerSetAsMainAirPlaySession`, `_APReceiverSessionManagerUpdateAndNotifyReceiverSessionState`, `_APReceiverRequestProcessorHijackAndBecomeMainSession`, `_DowngradeSessionIfEligible`, `_IgnoreTerminationForSession`, тип `AirPlayReceiverSessionTerminationReason`.
- `Rejecting PIN UI for device 0x%llx while session(s) are active (%c%c%c)` — запрос PIN не показывается при активных сессиях.

Что это даёт: у приёмника есть понятие основной сессии и политики вытеснения, отдельной от простого «кто последний подключился», и есть понижение сессии вместо завершения. Что остаётся неизвестным: что кодируют три символа; полная матрица «кто кого вытесняет» для аудио, видео, презентации и music mode; от чего зависит выбор между вытеснением и отказом (приоритет вида, политика конфигурации или состояние UI). Ни одна из строк не проверена обменом.

### R-07 — FairPlay, транспортные ключи и PWD разделены (HomePod mini 24K122)

- FairPlay-часть вынесена в отдельный помощник с по-сессионными FPS-сессиями: `APReceiverFairPlayHelperCreate`, `apReceiverFairPlayHelper_SetupFPSession`, `APReceiverFairPlayHelperCopyAuthorizeItemResponseIntoBuffer|IntoDictionary`, `apReceiverFairPlayHelper_CopyPICResponseData`, `APReceiverFairPlayHelperProcessFPInfo`. Имена указывают на авторизацию элемента (item), то есть на путь защищённого контента, а не на транспорт.
- Транспортные ключи задаются отдельно и по-разному для звука и экрана: `APReceiverAudioSessionRealTimeSetSecurityInfo(void *, const uint8_t *, const uint8_t *)` — два буфера (ключ и IV); `aprscreen_SetSecurityInfoAES(..., const uint8_t *, const uint8_t *)` и `aprscreen_SetSecurityInfoChaCha(..., const uint8_t *, size_t)` — для экрана в этой сборке есть и AES, и ChaCha20; расшифровка кадра — `aprscreen_decryptBuffer`.
- Есть отдельный механизм защиты отображения: `<PWDKeyExchange> ... protectionBits=0x%x`, `Auxiliary screen session reusing PWD context ... (clientDeviceID=%llu, protectionBits=0x%x)`, `Display protection change detected to lower level, from 0x%x --> 0x%x. Terminating the session`.

Следствие для C-06: наличие FairPlay-помощника, FPS-сессий и `protectionBits` не доказывает лицензирование защищённого контента в конкретном сценарии — в этой сборке это раздельные механизмы (авторизация элемента / ключи транспорта / защита отображения), и ни один не проверен запуском. Остаётся неизвестным: как связаны ключ звука и ключ кадра, откуда берётся nonce для ChaCha20, какие уровни кодирует `protectionBits` и почему понижение уровня завершает сессию.

### R-08 — Две подсистемы времени: RTCP-NTP и gPTP

- В компоненте приёмника есть NTP-клиент поверх RTCP: `APReceiverNTPClientCreate(Boolean, Boolean, sockaddr_ip, int, AirTunesClockRef, ...)`, `ntpClient_sendRequest`, `ntpClient_processResponse(APReceiverNTPClientRef, APSRTCPTimeSyncPacket *, const AirTunesTime *)`. Типы в сигнатурах — RTCP-пакет синхронизации времени и `AirTunesTime`; это подтверждает существование обмена, но не даёт байтового формата.
- Отдельно от этого существует сообщение времени внутри аудиосессии: `audioSession_timingProcessTimeAnnounce(..., const APSNetworkTime *, uint32_t, const APReceiverAudioSessionTimeAnnounceCommand *)`, `audioSession_handleTimeAnnounceIfNeeded`, `audioSession_logTimeAnnounce`. То есть время приходит ещё и командой в потоке сессии, с 32-битным полем и структурой `APSNetworkTime`.
- Grandmaster присутствует как 64-битный идентификатор: `... at NetworkTime: %f; using GM 0x%016llx` (лог первого ненулевого PCM-пакета) и `using GM 0x%016llx` для обнаруженного ненулевого сэмпла.
- В сборках `clocksyncd` (tvOS 27.2 и audioOS 27.2, 24K122) присутствуют счётчики обслуживания, характерные для 802.1AS: `Sync Counter`, `PDelay Request/Response/FollowUp Counter`, `Delay Request/Response Counter`, `Raw Delay`, `Propagation Delay`, `Maximum/Minimum ... Delay`, `Port Type: Unicast UDPv4 PtP` / `UDPv6 PtP` / `Link Layer PtP`, `Local Clock Port Number`. Это счётчики и типы портов, а не формат пакетов; вывод о применении gPTP в сессии AirPlay из них не следует.

Что остаётся неизвестным: как `APSNetworkTime` соотносится с полями RTCP-пакета (смещения, типы, порядок байтов); какой из двух путей задаёт якорь воспроизведения для буферизованного звука и для зеркалирования; что происходит при смене grandmaster и при потере gPTP-участника; используется ли NTP-клиент вообще, если сессия объявила PTP. В проекте сейчас есть two-step gPTP с Announce/FollowUp и peer-delay ([clock](../crates/clock/src/)), NTP-часы для RX ([timesync](../services/timesync/src/)) и TimeAnnounce в TX зеркалирования ([mirror](../services/media/src/tx/mirror.rs)); соответствие этих трёх путей приёмнику не проверено.

### Блокеры статического сравнения

- Отправитель iOS в собранном наборе представлен только тонким `/usr/libexec/airplayd` (в нём почти нет протокольных строк); реализации отправителя в виде отдельных библиотек нет. Сравнение «отправитель ↔ приёмник» на уровне полей поэтому остаётся открытым.
- У Apple TV 4K (tvOS 27.2, 24K122) в наборе есть только тонкий `airplayd` и `Info.plist` приёмника без исполняемого файла.
- LG `airplay` — 32-битный ARM EABI5, stripped; дизассемблирование и трассировка вызовов не выполнялись, выводы остаются на уровне символов и строк.
- Ни для одной сборки нет захвата обмена: все утверждения выше — статические признаки, а не наблюдённое поведение.

## Контейнеры прошивок Sony и Yamaha (3 декабря 2026)

Ниже — проверки, выполненные на самих файлах: границы, заголовки, энтропия, поиск сигнатур и гипотезы о контрольной сумме. Ни одна из них не даёт извлечённого кода: обе задачи остаются открытыми.

### R-09 — Yamaha: заголовок 512 байт, граница `LEN` подтверждена, CRC не воспроизводится

Файл 59 219 552 байта. Заголовок занимает ровно первые 512 байт:

| Смещение | Поле | Тип и формат | Значение в образе |
| --- | --- | --- | --- |
| `0x00` | `MID:` | ASCII, десятичное | `001034` |
| `0x0b` | `SYS:` | ASCII, `%d.%02d` | `01.81` |
| `0x15` | `NET:` | ASCII, `%d.%02d` | `24.30` |
| `0x1f` | `REV:` | ASCII, пусто | — |
| `0x24` | `CRC:` | ASCII-метка `CRC:`, значение — 8 шестнадцатеричных цифр с `0x28`, верхний регистр | `8320F9F6` |
| `0x31` | `SIG:` | ASCII, `ГГГГММДД` | `20250115` |
| `0x3e` | `DGT:` | ASCII, `YES`/`NO` | `YES` |
| `0x46` | `LEN:` | ASCII, десятичное | `59219040` |
| `0x53`–`0x5f` | — | нули (13 байт) | — |
| `0x60`–`0x1ff` | без поля-имени | 416 байт, распределение близко к случайному | — |

Поля разделены `\n`; последний байт текста — `0x52`. Смещения даны по фактическому размещению в этом файле, а не выведены из шаблона.

- **Граница подтверждена:** `LEN` ровно равен размеру файла минус 512 (59 219 552 − 512 = 59 219 040). Ранее это было предположением; теперь это проверено на этом файле.
- **CRC не воспроизводится стандартными вариантами.** Проверено (`zlib`, CRC-32/ISO-HDLC): весь payload = `0x3C2F95AE`; его дополнение = `0xC3D06A51`; заголовок с занулённым значением на `0x28` + payload = `0xD6382E7D`; то же с пробелами = `0x18A84167`; вся строка `CRC:...\n` на `0x24` занулённая + payload = `0x98DE75DF`; она же с пробелами = `0xF77088A2`; только заголовок с занулённым значением = `0x50B3983D`; заголовок целиком = `0xDF850BFC`; `adler32(payload)` = `0x2BC4EC69`; `sum32(payload)` = `0xC21C8B3E`. Ни одно значение не равно `0x8320F9F6` и не равно его байтовому развороту `0xF6F92083`.
- **Не проверено:** неотражённые полиномы (CRC-32/MPEG-2, CRC-32/BZIP2, CRC-32/POSIX), CRC-32C, а также CRC по расшифрованному содержимому. Последнее — наиболее вероятное объяснение: если `CRC` относится к открытым данным, проверить его без расшифровки нельзя. Это и есть точный следующий шаг, а не «другой диапазон».
- **Payload не содержит открытого контейнера.** Энтропия 7.997 бит/байт на первых 6 МиБ; частота нулевого байта 231 013 из 59 219 040 (0.39 %, ожидание для равномерного ≈ 0.39 %); в первых 4 МиБ все 262 144 шестнадцатибайтных блока различны. Совпадения сигнатур `gzip`, `bzip2`, `lzma` единичны и не сопровождаются корректными заголовками — это шум. Отсутствие `hsqs`, `UBI#`, `\x7fELF` по всему файлу означает: ни SquashFS, ни UBI, ни ELF в открытом виде в образе нет.
- **Остаётся неизвестным:** алгоритм и охват `CRC`; что находится в 416 байтах `0x60`–`0x1ff` (подпись, ключ или инициализационный вектор — по распределению не различить); схема шифрования/сжатия payload; формат после расшифровки. Без ключа или точки перехвата обновлятора извлечь AirPlay-бинарник из этого файла нельзя, и задачу нельзя считать завершённой.

### R-10 — Sony: заголовка нет, RkNano-формат в plaintext отсутствует

Файл 636 653 792 байта.

- Первые байты — `02 9b b3 57 1a e0 87 9e ...`: ни ASCII-заголовка, ни сигнатуры контейнера. Размер не кратен 512 (остаток 224) и кратен 16. Последние 64 байта также без подписи или трейлера.
- Энтропия 7.997–7.998 бит/байт на первых 6 МиБ; сигнатуры `gzip`, `bzip2`, `lzma` встречаются десятки раз (44/32/35) без корректных заголовков — шум на случайных данных. `hsqs`, `UBI#`, `sqsh`, `\x7fELF` по всему файлу не найдены, то есть открытых SquashFS/UBI/ELF в образе нет.
- Официальный пакет вендора для MCU описывает формат заголовка прошивки Rockchip RkNano: `FIRMWARE_HEADER` с полями `Year`, `Date`, `MasterVer`, `SlaveVer`, `SmallVer`, `LoaderVer` (`uint16`, BCD) в начале (смещения `0x00`–`0x0a`), затем `MachineID[4]` (`0x0c`), `VendorName[32]` (`0x10`), `ModelName[32]` (`0x30`), далее блоки `CODE_INFO`, `FONT_INFO`, `CHAR_ENC_INFO`, `MENU_INFO`, `UI_INFO`, `Reserved[88]`, `FwEndOffset` и в конце `FwSign[8]` со значением `RkNanoFw`. Там же определены `FLASH_MAGIC = 0x4E414E44`, `CHIP_SIGN = 0x4F4E414E` («NANO») и magic блока ID `0x0FF0AA55`. Смещения даны по объявлению структуры без упаковки; полный размер зависит от `CODE_NUM`, которого в разобранных заголовках нет.
- Поиск по образу: `RkNanoFw` — 0 вхождений; `NANO` — 0; `FLASH_MAGIC` в обоих порядках байтов — 0; magic блока ID `0x0FF0AA55` в обоих порядках — 0; то же для файла Yamaha — 0 по всем перечисленным образцам.

Следствие: если MCU-прошивка и вложена в эти образы, то не в открытом RkNano-формате. Связь между официальным пакетом MCU и контейнером `F_A5HT2.UPG` не установлена; утверждать, что образ «содержит RkNanoFw» или что он расшифрован, нельзя ни в ту, ни в другую сторону. Для Yamaha тот же вывод: заголовок свой (R-09), вложенных сигнатур RkNano нет.

Что нужно, чтобы закрыть задачу: ключ или точка перехвата обновлятора; либо воспроизводимый расчёт `CRC` Yamaha по открытым данным после расшифровки; либо документированный вендором формат контейнера `UPG` с контрольным примером. До этого AirPlay-бинарники из Sony HT-A5000 1.802 и Yamaha RX-V6A 1.81 не извлечены.

## Companion и MRP: что видно в строках

Уровень доказательства тот же — **признак**: отобранные строки компонентов конкретных сборок. Дампы отфильтрованы с разной глубиной (например, `rapportd` — 1616 строк для tvOS и 350 для macOS), поэтому сравнивать частоты между профилями нельзя; отсутствие строки в коротком дампе ничего не доказывает.

### R-11 — Companion и Rapport: один сервисный тип, разные уровни

Профили: Apple TV 4K, tvOS 27.2 (24K122); macOS 27.2 (26B123).

- Сервисный тип `_companion-link._tcp` встречается в дампе `rapportd` tvOS дважды; класса `CompanionLink` — 327 вхождений, `RPIdentity` — 4. В macOS-дампе `_companion-link._tcp` нет ни разу, но дамп в 4.6 раза короче.
- Набор строк `PairVerify` в двух дампах после сортировки совпадает строка-в-строку (45 из 45). Это согласуется с общей реализацией, но доказывает лишь совпадение отобранных строк, а не идентичность компонентов.
- `OPACK` не встречается ни в одном из дампов (0 вхождений). Версию формата по строкам установить нельзя.
- `companiond` (tvOS) перечисляет локальные имена: `com.apple.companiond.xpc`, `com.apple.CompanionUIService.xpc`, `com.apple.CompanionLink`, `com.apple.CompanionServices`, `com.apple.CompanionNotifications`, `com.apple.CompanionViewService`, `com.apple.CompanionAuthentication.GetNotifInfo`, `com.apple.sharing.DeviceDiscovery`, `com.apple.bluetooth.discovery`, `com.apple.HomeKit`, а также два идентификатора с префиксом `com.apple.private.alloy.companion.auth` и `...companion.auth0`.
- Следствие: в одном профиле сосуществуют сетевой сервис (`_companion-link._tcp`), локальные XPC (`*.xpc`) и идентификаторы `private.alloy.*`. Ни в одном месте этого набора не видно, что XPC и сетевой сервис передают одни и те же сообщения; приравнивать их к одному протоколу нельзя.
- Остаётся неизвестным: TXT-объявление `_companion-link._tcp` (ключи, версия, флаги); формат и версия сообщений; порядок и содержимое pair-verify; роль `alloy`-каналов; условия авторизации пульта.
- Что проверить: снятый TXT с версией; трасса pair-verify на своей паре устройств; одно и то же действие (например, кнопка пульта) на сетевом и локальном уровне одновременно, чтобы установить соответствие или его отсутствие.

### R-12 — MRP: ключи команд и локальные каналы

Профили те же.

- В дампах `mediaremoted` обоих профилей присутствуют одни и те же ключи: `kMRMediaRemoteCommandInfoCurrentPlaybackSessionTypes`, `...IsActiveKey`, `...PlaybackSessionIdentifier`, `...PreferredIntervalsKey`, `...ProactiveCommandOptions`, `...SupportedPlaybackSessionTypes`, а также `kMRMediaRemoteNowPlayingInfoDidChangeNotification`. В tvOS-дампе есть `MRMediaRemoteSendCommand` (4 вхождения).
- Что это даёт: модель «команда + информационный блок» с активностью, типом сеанса и опциями, и отдельное уведомление об изменении now-playing. Кодировку сообщения эти ключи не описывают.
- Локальные имена в tvOS-дампе: `com.apple.mediaremote.set`, `.ui`, `.send`, `.remote`, `.output`, `.nearby`, `.group`, `com.apple.nowplaying.remote`, `com.apple.mediaremoted`, и отдельно `com.apple.private.alloy.groupRemoteControl.messaging`.
- Следствие: у MRP есть несколько локальных каналов и как минимум один именованный межустройственный (`groupRemoteControl.messaging`). Какой из них соответствует обмену MRP на сети, из имён не следует; соответствие локального вызова сетевому сообщению нужно доказывать отдельно.
- Остаётся неизвестным: framing, корреляция ответов, полный набор полей now-playing и очереди, поведение после разрыва; является ли `groupRemoteControl.messaging` тем же каналом, что и MRP, или отдельным групповым пультом.

## AirDrop и общий буфер (3 декабря 2026)

Уровень — **признак**: строки, имена классов и селекторов в `sharingd` и `pasted` указанных сборок. Профили: iOS 27.2 (24B119) — `sharingd` и `pasted`; macOS 27.2 (26B123) — `sharingd`; для tvOS/audioOS 27.2 (24K122) есть только отобранные строки, и они у этих двух профилей совпадают побайтно. Ни один пункт не проверен обменом; формат сообщений на проводе из этих данных не следует.

### R-13 — AirDrop: три слоя обнаружения, согласие как отдельный запрос, обработчики по типам

- Обнаружение опирается на сервисные типы, найденные в `sharingd` обеих платформ: `_airdrop._tcp`, `_airdrop-alt._tcp`, `_continuity._tcp`, `_device-info._tcp` (рядом — `_http._tcp`, `_file._tcp`, `_smb._tcp` и др.). Наличие двух типов для AirDrop (`_airdrop` и `_airdrop-alt`) само по себе означает, что одно имя сервиса не описывает весь механизм.
- В компоненте три независимых слоя: AWDL (`SDAirDropAWDLSingleBandManager`), BLE (`SDAirDropBLEBroadcaster`, `SDAirDropBLEController`) и Bonjour (`SDAirDropBonjourBrowser`, `SDAirDropBonjourServer`, `SDAirDropBonjourDiscoverConnection`), плюс `SDAirDropConnectionCache`. То есть «найти приёмник», «получить согласие» и «передать файл» — разные механизмы с разными транспортами.
- Согласие оформлено отдельным запросом и ответом: `AskRequest`, `AskResponse` и их `CodingKeys`, `SDAirDropAskRunnerProtocol`, `SDAirDropAskFanoutHelper` (один запрос сразу нескольким приёмникам), `SDPermissionRequestTask`; отказ и отмена обрабатываются отдельно, есть троттлинг «слишком скоро после отмены пользователем».
- Передача разложена по обработчикам содержимого: `SDAirDropContentHandler*` (например, `...AppStoreLinks`, `...CalendarEvents`, `...Contacts`, `...CredentialLinks`, `...CustomDestinationProviding`), а также `SDAirDropCompressor` и `SDAirDropAgent`/`SDAirDropAgentClient` у отправителя.
- Видимость «только для контактов» опирается на `SDAirDropContactHashManager` и на серверные задачи `SDAppleIDServerTask` (`_parseCreateCertificateResponse`, `_parseFetchCertificateResponse`, `_parseFindPersonResponse`, `_parseGetMyInfoResponse`). В этой реализации видимость и удостоверение личности не сводятся к локальному обмену: в коде есть обращения за сертификатом и данными о человеке.
- Масштаб поверхности: 666 уникальных имён классов `SD*` в iOS-сборке и 577 в macOS; строк, содержащих `SDAirDrop`, — 907 и 1762. Совпадение имени класса между версиями не означает совпадения поведения.
- Числовых портов `8770`–`8772` в строках обеих сборок нет (0 совпадений): порт не зашит здесь как литерал.
- Остаётся неизвестным: ключи и значения TXT-записей `_airdrop._tcp` и `_airdrop-alt._tcp`; метод и путь HTTP-обмена; формат манифеста элементов и метаданных; где и как сравниваются версии; содержимое BLE-объявления; как связаны имя из Apple ID, сертификат и сессионный ключ.
- Что проверить: снятая TXT-запись с обеих сторон; один и тот же файл в режимах «только контакты» и «всем» с одновременной фиксацией BLE, AWDL и Bonjour; поведение при отсутствии сети (видимость должна деградировать, а не молча менять смысл).

### R-14 — `pasted`: модель локального буфера, согласие и ленивая загрузка

- `pasted` — XPC-сервер буфера: `pasteboardServiceListener`, `PBNewClientToServerXPCInterface`, `getPasteboardNamed:bundleID:teamID:createIfNeeded:localOnly:processInfo:deviceIsLocked:completionBlock:`, `savePasteboard:...`, `getAllPasteboardsCompletionBlock`, уведомления с `changeCount` и списком удалённых UUID (`initWithNotificationState:changeCount:sharingToken:removedItemUUIDs:`).
- Загрузка разделена на метаданные и данные: `isRemoteMetadataLoaded` / `isRemoteDataLoaded`, `workQueue_faultMetadataForRemotePasteboard:` и `workQueue_faultDataForRemotePasteboard:`. Сначала приходит описание (типы, размер), содержимое — по запросу (`getDataFileWithCompletionBlock:`).
- Типы в бинарнике не перечислены: есть `availableTypes`, `itemQueue_typeOrder` и запрос `requestItemFromPasteboardWithName:...typeIdentifier:...`, но строк вида `public.utf8-plain-text` или `public.file-url` в этой сборке 0. Идентификаторы берутся из системного реестра типов, поэтому «список поддерживаемых типов» из файла вычитать нельзя.
- Согласие привязано к процессу, а не к заявлению приложения: `PBAuditTokenInfo`, `accessToPasteboard:auditTokenInfo:authenticationMessage:sharingToken:dataOwner:`, `pasteAccessFromTCCForAuditTokenInfo:`, `tccAuthorizationRightForAuditTokenInfo:`, право `com.apple.private.tcc.manager.check-by-audit-token`, интерактивный запрос `requestUserAuthorizationForPasteboard:...completionHandler:` с записью решения.
- Классификация вставки раздельная: `isPasteNativeForPasteboard:`, `isPasteTimelyForPasteboard:currentTimestamp:`, `isPasteExemptForPasteboard:`, `isPasteManageableForPasteboard:auditTokenInfo:dataOwner:` — «своя», «свежая», «освобождённая» и «управляемая» проверяются по отдельности, а не одним флагом.
- Ограничение по времени: `UISPasteSharingToken`, `_PBSharingTokenTimeoutInterval`, `isSharingTokenValidForPasteboard:token:` — доступ по токену с истечением срока.
- Блокировка устройства учитывается явно: `deviceIsLocked`, `isDeviceLockedPasteboard`, `setDeviceLockedPasteboard`. Срок жизни и очистка: `deleteIfExpired`, `deletePasteboardNamed:bundleID:teamID:completionBlock:`, `workQueue_deleteOrphanedPasteboardFiles`.
- Continuity-часть в этом процессе только объявляет и запрашивает: «Advertising general pasteboard over Continuity.» и «Not advertising local-only general pasteboard over Continuity.», `isContinuityPasteboardWithManagedDataAllowed`, `anyContinuityDisplay`, `DRPasteAnnouncementContinuityEndpoint`, а ошибки — «Failed to announce paste due to XPC error» и «Failed to announce deny due to XPC error». Значит объявление и отказ уходят по XPC в другой процесс.
- Сетевой стороны в этом наборе нет: в `sharingd` обеих платформ строк с `pasteboard` и `sharingToken` — 0. Владелец канала установлен отдельно — `useractivityd`, см. R-19; `sharingd` в этой схеме только решает, когда объявлять о готовности обмена (`SFActivityAdvertiserOptionFlagCopyPasteKey`, `shouldScanForCopyPaste`).
- Отдельный серверный механизм: `requestPatternDetectionsFromPasteboardWithName:...patterns:needValues:` и `PBDataDetective` — распознавание (телефон, адрес и т. п.) выполняется на стороне буфера, а не клиентом.
- macOS: в системе присутствует агент `com.apple.coreservices.UASharedPasteboardProgressUI` — отдельный индикатор прогресса общей вставки; самого `pasted` в наборе macOS нет, поэтому построчное сравнение между платформами не выполнено.
- Остаётся неизвестным: сообщения announce/deny/типы/данные на проводе и их кодировка; формат sharing-токена; как выбирается транспорт (BLE-триггер плюс Wi-Fi или инфраструктурная сеть). Владелец канала определён в R-19: `useractivityd`, локальные серверы `pasted`/`pboard` — его клиенты.
- Что проверить: копирование на iPhone отдельно при выключенном Bluetooth и выключенном Wi-Fi; вставка на Mac после истечения таймаута токена; вставка при заблокированном устройстве.

### R-15 — Что из этого реализуемо на Windows

| Механизм | Что требуется по свидетельствам | Вердикт |
| --- | --- | --- |
| AirDrop: обнаружение и передача | AWDL-слой, BLE-объявление, Bonjour, сертификат и данные о человеке с серверной задачи Apple ID, сотни классов логики | Несовместимо: в Windows нет AWDL-стека и доступа к такому удостоверению. Свой обмен файлами по Bonjour/HTTP — это не AirDrop, и называть его так нельзя |
| Общий буфер Apple: канал между устройствами | XPC-объявление, sharing-токен с таймаутом, проверка TCC по audit token, неизвестный межустройственный канал | Несовместимо. Модель (типы → данные по запросу, короткоживущий токен, явное согласие) воспроизводима в собственном протоколе, но не на проводе Apple |
| Локальная часть буфера | типы из системного реестра, разделение метаданных и данных, срок жизни, учёт блокировки | Воспроизводимо у себя; для совместимости с iPhone бесполезно без второй половины |

Вывод: ни AirDrop, ни общий буфер Apple на Windows не реализуются совместимо. Всё, что имеет смысл делать, — собственный обмен с явным согласием и сроком жизни, и его нельзя выдавать за AirDrop или Continuity.

### R-19 — Межустройственным каналом общего буфера владеет `useractivityd`, а не `pasted`, `rapportd` или `sharingd` (уточняет R-14, D-03)

Профили: iOS 27.2 (24B119), macOS 27.2 (26B123), tvOS/audioOS 27.2 (24K122).
Основание — статические plist-файлы запуска и извлечённые строки бинарников;
сети никто не снимал.

**Ответ.** Общим (межустройственным) буфером владеет
`useractivityd` из `UserActivity.framework` — тот же агент, что обслуживает
Handoff. Локальные серверы буфера (`pasted` на iOS и tvOS, `pboard` на macOS)
являются его клиентами: они держат право
`com.apple.private.coreservices.useractivityd.sharedpasteboard`, линкуют
`UserActivity.framework` и сами объявляют службу
`com.apple.coreservices.uauseractivitypasteboardclient.xpc`. Ни `rapportd`,
ни `nearbyd`, ни `sharingd` не содержат протокола буфера.

**Службы (MachServices в plist-файлах запуска):**

| Профиль | Задание | Службы |
| --- | --- | --- |
| iOS 24B119 | `/System/Library/PrivateFrameworks/Pasteboard.framework/Support/pasted`, пользователь `mobile` | `com.apple.pasteboard.pasted`, `com.apple.coreservices.uauseractivitypasteboardclient.xpc`, `com.apple.pasteboard.cache-delete` |
| iOS 24B119 | `/System/Library/PrivateFrameworks/UserActivity.framework/Agents/useractivityd` | `com.apple.coreservices.uasharedpasteboardmanager.xpc`, `…uasharedpasteboardaux.xpc`, `…uasharedpasteboardcontroll.xpc` (плюс `lsuseractivity*`) |
| macOS 26B123 | `/usr/libexec/pboard` (LaunchAgent) | `com.apple.pasteboard.1`, `com.apple.coreservices.uauseractivitypasteboardclient.xpc` |
| macOS 26B123 | `UserActivity.framework/Agents/useractivityd` (LaunchAgent) | те же три `uasharedpasteboard*` (плюс `lsuseractivity*`, `…simulatorsupport`) |
| macOS 26B123 | `UserActivity.framework/Agents/UASharedPasteboardProgressUI.app` | `com.apple.coreservices.uasharedpasteboardprogressui.xpc` — отдельный индикатор прогресса общей вставки |
| tvOS 24K122 | `UserActivity.framework/Agents/useractivityd` | те же три `uasharedpasteboard*`; локального сервера буфера в наборе нет |

Имя `…uauseractivitypasteboardclient.xpc` принадлежит именно локальному
серверу буфера, а `…uasharedpasteboardmanager.xpc` — агенту. То есть клиент и
менеджер разнесены по разным процессам, и это видно по объявленным службам, а
не по названиям классов.

**`pasted` — только локальная половина.** В бинарнике iOS 24B119:

- линкуется `UserActivity.framework`, используется класс `UASharedPasteboard`,
  есть `NSXPCConnection` с именем `UAToPasteboardConnection` — канал к агенту,
  а не к сети;
- категория `PBPasteboardModel(ContinuityPasteboard)`:
  `workQueue_saveGeneralPasteboardFromContinuityPasteboard:`,
  `workQueue_removeRemotePasteboardAndRestoreGeneralPasteboard`,
  `workQueue_reallyFaultMetadataForRemotePasteboard:processInfo:`,
  `workQueue_reallyFaultDataForRemotePasteboard:processInfo:` — то есть
  подмена и восстановление общего буфера и ленивая загрузка выполняются здесь;
- `PBRemotePasteboardItemProviderInputStream` — поток чтения удалённого
  провайдера; данные приходят как поток, а не целым файлом;
- обратные вызовы `remotePasteboardAvailable:`,
  `_remotePasteboardDidBecomeAvailable:`, `requestRemotePasteboardTypesForProcess:withCompletion:`,
  `requestRemotePasteboardDataForProcess:withCompletion:` — уведомление о
  появлении удалённого буфера приходит извне, а типы и данные запрашиваются
  отдельно;
- объявления: `announcePasteForPasteboard:auditTokenInfo:` и
  `pasteAnnoucementForPasteboard:auditTokenInfo:loadContext:timeout:` (опечатка
  `Annoucement` — в самом селекторе), отказы — через тот же канал;
- строк с `rapport`, `CompanionLink`, `IDS`, `AWDL`, `WiFiP2P`, `nearbyd`
  нет: транспорт внутри `pasted` не реализован.

Чтобы не спутать слои: сообщения «Advertising general pasteboard over
Continuity» и `DRPasteAnnouncementContinuityEndpoint` из R-14 — это подготовка
объявления в своём процессе, а не отправка по сети.

**Отрицательные результаты (извлечённые строки, счётчик `pasteboard`):**

| Бинарник | Строк | `pasteboard` | Что есть вместо этого |
| --- | --- | --- | --- |
| macOS `rapportd` | 14 337 | 0 | 7 строк про Handoff (`CallHandoff`, `ProxHandoff`, `com.apple.handoff.*`), службы `CompanionLink`, `RPPairing`, `RemoteDisplay` |
| macOS `nearbyd` | 35 328 | 0 | нет |
| macOS `sharingd` | 30 707 | 0 | `SFActivityAdvertiserOptionFlagCopyPasteKey`, `shouldScanForCopyPaste`, журнал `scanForCopyPaste:` |
| macOS `mediacontinuityd` | 374 | 0 | нет |
| tvOS `rapportd` | 1 616 | 0 | 83 639 байт дампа строк; как у macOS |
| iOS `sharingd` | 2 690 | 0 | та же строка журнала с `scanForCopyPaste` |

Поэтому уточнение к R-14: в `sharingd` действительно нет ни `pasteboard`, ни
`sharingToken`, но слой «копирование» там есть — флаг рекламы
`SFActivityAdvertiserOptionFlagCopyPasteKey` и решение `shouldScanForCopyPaste`.
Значит `sharingd` решает, *когда* объявить о готовности обмена и участвовать в
сканировании (через nearbyd/BLE), а сами типы и данные буфера через него не
идут. `rapportd` остаётся ниже: у него ноль специфичных для буфера имён, и
если он и переносит байты, то как непрозрачный поток — это надо проверять
снятием, а не строками.

**Статус:** владение каналом и разделение ролей — подтверждено по plist-файлам
запуска и строкам трёх сборок. Транспорт (Rapport/CompanionLink, BLE плюс
Wi-Fi, IDS или иное), кодировка сообщений и формат sharing-токена — не
установлены: бинарника `useractivityd` в наборе нет.

**Что проверить:** снять XPC-обмен `pasted` ↔ `useractivityd` (имена сообщений
`announce`/`deny`/`fault` уже известны); проверить, устанавливается ли канал
при выключенном Bluetooth и при выключенном Wi-Fi по отдельности; сопоставить
момент появления `remotePasteboardAvailable:` с записями `rapportd` и
`nearbyd`, чтобы увидеть, кто именно доставил уведомление.

## Aerial: каталог, модель, выбор сцен и кэш (3 декабря 2026)

Профили: macOS 27.2 (26B123) и tvOS 27.2 / audioOS 27.2 (24K122). Ниже — то,
что читается в самих артефактах этих сборок. Сетевой обмен, длительности сцен
и переходы не снимались, поэтому остаются открытыми (U-09).

### R-16 — Каталог macOS 27.2 плоский, а имена полей не те, что в D-06 (уточняет D-06, D-07)

**Где:** `System/Library/ExtensionKit/Extensions/WallpaperAerialsExtension.appex/Contents/Resources/entries.json`,
194 264 байта — встроенный запасной манифест сборки. Это же расширение
(`WallpaperAerialsExtension`, проект `WallpaperMac-313.1.14.401`) обслуживает
обои Aerial.

**Верхний уровень:** `version` = 2, `localizationVersion` = `22L-1`,
`initialAssetCount` = 4, `assets` (164), `categories` (6). Ни `remoteURLs`,
ни `playOrder`, ни `previewImageURL`, ни `User` в манифесте нет: имена из D-06
принадлежат модели Core Data, а не формату каталога (см. R-17). Само наличие
JSON с встроенными URL не доказывает, что это runtime-каталог: бинарник называет
его `bundledManifest`/fallback и также умеет «Loading downloaded manifest».

**Запись `assets[]`** — плоский список, вложенных `assets` в категориях нет:

| Поле | Тип | Наблюдение |
| --- | --- | --- |
| `id` | строка | UUID записи |
| `shotID` | строка | монтажный код, например `GG_LM_H`, `W010_C003_F01`; уникален во всех 164 записях |
| `localizedNameKey`, `accessibilityLabel` | строка | ключ локализации и подпись (у большинства `"macOS"`) |
| `categories` | массив строк | идентификаторы категорий |
| `subcategories` | массив строк | идентификаторы подкатегорий (UUID) |
| `includeInShuffle` | bool | истина у 117 из 164 |
| `showInTopLevel` | bool | истина у 125 из 164 |
| `preferredOrder` | число | значения 0…83, всего 84 разных на 164 записи; связь этого поля с `playOrder` и алгоритмом выбора не установлена |
| `pointsOfInterest` | объект | строковые числовые ключи `"0"`, `"100"`, … → строковые ID точек; непустой у 143 из 164, максимум 14 элементов. Единицы ключей из JSON не выводятся. |
| `previewImage` | строка | URL превью |
| `url-4K-SDR-240FPS` | строка | URL файла; **единственный** ключ `url-*` во всех 164 записях |
| `variant` | объект | только у 4 записей: `appearance` = `light`/`dark`, `orientation` = `landscape`/`portrait` |
| `group` | строка | присутствует у 44 записей; встречаются `19J-1`, `19K-1`, `21J-1`. Семантика поля по одному manifest не установлена. |
| `videoGravity` | строка | только у 4 записей, значение `resize` |

**Категории и подкатегории.** Шесть категорий, из них одна текстовая
(`dynamic-aerials`) и пять с UUID; поля: `id`, `localizedNameKey`,
`localizedDescriptionKey`, `preferredOrder` (0…5), `previewImage`,
`representativeAssetID`, `subcategories`. Подкатегорий 65 (1 + 19 + 6 + 17 + 21 + 1),
поля те же; `combineVariants` есть только у подкатегории `dynamic-aerials`
(значение `true`).

**Модель macOS в бинарнике (не Core Data-схема).** В `WallpaperAerialsExtension`
и `WallpaperAerialsCore` присутствуют Swift-типы `AerialAsset`,
`AerialAssetCategory`, `AerialAssetSubcategory`, `AerialIDs`, `AerialManifest`,
`AerialVariant` и enum `CodingKeys`. Извлечённые coding-key строки включают
`categoryIDs`, `subcategoryIDs`, `assetIDs`, `combined`, `asset`, `previewImage`,
`pointsOfInterest`, `url4KSDR240FPS`, `localizedDescriptionKey`,
`representativeAssetID`. Это согласуется с JSON-манифестом и указывает, что
строковые массивы ID связывают плоские записи и категории; типы, optionality,
точный owner `combined` и runtime-структура объектов из string table сами по
себе не восстанавливаются. В выбранном macOS extracted-наборе нет `.mom`, а
`User` как отдельный тип модели в дампе строк не подтверждён; не переносим
Core Data-структуру tvOS на macOS.

**Связи JSON macOS.** Каждая из 164 записей имеет ровно один ID категории и
один ID подкатегории; ссылки на все шесть категорий и 65 подкатегорий разрешаются,
все category/subcategory `representativeAssetID` указывают на существующий
asset. В категориях JSON подкатегории вложены, но сами записи assets остаются
в общем массиве `assets[]`; категория не содержит вложенного списка
`subcategories[].assets[]`. Каскадного владения из такой сериализации не
следует: это перекрёстные ID-ссылки и отображение в Swift-модели.

**Статус:** подтверждено на встроенном файле одной сборки (содержимое файла,
а не поведение сети). Формат скачанного манифеста и совпадение полей с
ответом `resources-config-27-2.plist` не проверялись.

**Что остаётся неизвестным:** как скачанный манифест отличается от встроенного,
что означают числа `initialAssetCount` и `version` при миграции, почему у 21
записи `pointsOfInterest` пуст, и какие ключи `url-*` приходят для других
разрешений.

### R-17 — Модель Core Data tvOS 27.2: четыре сущности со связями и выбором пользователя (уточняет D-06)

**Где:** `System/Library/PrivateFrameworks/TVIdleServices.framework/Aerial.momd`,
файлы `Aerial-v2.mom` … `Aerial-v6.mom` плюс `Aerial-v6.omo`; текущая — шестая.
Модель читается как `NSKeyedArchiver`-plist: сущности, `NSPropertyName`,
`NSAttributeType`.

**Сущности и поля (v6):**

| Сущность | Поля |
| --- | --- |
| `Asset` (класс `TVISAerialAssetEntity`) | Поля: строковые `identifier`, `shotID`, `localizedNameKey`, `accessibilityLabel`, `group`; transformable `remoteURLs`, `pointsOfInterest` (оба `NSSecureUnarchiveFromData`); URI/`NSURL` `previewImageURL`; date `lastDownloaded`; int64 `preferredOrder`; int16 `playOrder` (default −1); bool `includeInShuffle`, `showInTopLevel`, `isActive` (default true). Все перечисленные attributes optional. Связи: to-many `categories`, `subcategories`, `pinnedForUsers`, `representingSubcategories`. |
| `Category` | Строковые `identifier`, `localizedNameKey`, `localizedDescriptionKey`; int64 `preferredOrder`; URI/`NSURL` `previewImageURL`; bool `isActive` (не optional, default true). Связи: to-many `assets`, `subcategories`, `activeForUsers`. |
| `Subcategory` | Строковые `identifier` (required), `localizedNameKey`, `localizedDescriptionKey`; int64 `preferredOrder`; bool `isActive` (required, default false). Связи: to-many `assets`, `activeForUsers`; to-one `category`, `representativeAsset`. |
| `User` | Строковый `identifier` (required), date `lastActiveDate`. Связи: to-many `pinnedAssets`, `activeCategories`, `activeSubcategories`. |

**Связи модели (v6) существуют и двунаправлены:** `Asset.categories` ↔ `Category.assets`; `Asset.subcategories` ↔ `Subcategory.assets`; `Category.subcategories` ↔ `Subcategory.category`; `Subcategory.representativeAsset` ↔ `Asset.representingSubcategories`; `Asset.pinnedForUsers` ↔ `User.pinnedAssets`; `Category.activeForUsers` ↔ `User.activeCategories`; `Subcategory.activeForUsers` ↔ `User.activeSubcategories`. В Core Data это отношения, а не строки-ID. Отдельно JSON-манифест macOS (R-16) сериализует соответствующие связи списками ID (`categories`, `subcategories`, `representativeAssetID`). `User` — не только запись активности: его отношения прямо задают закреплённые assets и активные категории/подкатегории, то есть персональный выбор. `Category.subcategories` имеет Cascade (raw delete-rule 2), прочие listed relationships — Nullify (raw 1; см. [Apple `Configuring Relationships`](https://developer.apple.com/documentation/coredata/configuring-relationships)); правило читается из модели, но операции удаления на устройстве не выполнялись.

Исправление истории: старая фраза «связей нет» неверна. В v2 уже есть `Asset.categories` ↔ `Category.assets`; в v3 добавлены `Asset.subcategories` ↔ `Subcategory.assets`, `Category.subcategories` ↔ `Subcategory.category` и связь представительного asset с подкатегорией; в v4 добавлены `User`, pin и active-selection отношения; более поздних отношений в v5/v6 не добавлено. Имена сущностей из метамодели — не полный граф: надо читать `NSProperties` и inverse-отношения.

**Миграции:** `VersionInfo.plist` задаёт `NSManagedObjectModel_CurrentVersionName = Aerial-v6`, поэтому v6 — текущая модель в этой сборке, не просто максимальное имя в каталоге. `Aerial.mom` (модель по умолчанию) совпадает по схеме с v2. Переход v2→v3 добавил `Subcategory`, `Asset.previewImageURL`, отношения asset/subcategory и representative asset; v3→v4 добавил `User` и отношения pin/active selection; v4→v5 добавил в `Asset` `includeInShuffle`, `localizedNameKey`, `preferredOrder`, `showInTopLevel`; v5→v6 добавил `Asset.isActive`. Версии выводятся сравнением моделей и сверены с `NSManagedObjectModel_VersionChecksums` в `VersionInfo.plist`. `playOrder` уже присутствует в v2, default −1; это не поле, впервые появившееся вместе с shuffle.

**Статус:** подтверждено по модели одной сборки.

**`remoteURLs` и `pointsOfInterest`: тип доказан, объект внутри — нет.** Raw type 1800 в Core Data — `Transformable`, не UUID (UUID = 1100; URI = 1200; [Apple `NSAttributeType`](https://developer.apple.com/documentation/coredata/nsattributetype)). У обоих полей transformer `NSSecureUnarchiveFromData`, optional, без заданного value class и default `nil`. Это подтверждает безопасно архивируемое transformable-значение, но не раскрывает конкретный класс/форму объекта в базе. В JSON macOS `pointsOfInterest` в JSON — словарь «числовой строковый ключ → ID точки» (например, `"0": "W010_C003_0"`); это сами данные не доказывают, что ключ измеряется секундами. `remoteURLs` как поле в manifest отсутствует, ссылки представлены именами `url-*`. Явного маппинга JSON → Core Data и сериализованных значений базы нет — соответствие не домысливаем.

`VersionInfo.plist` текущую версию подтверждает; однако runtime-прогон на Apple TV, фактическое открытие/миграция пользовательской базы и класс объектов после unarchive в наборе не наблюдались. В выбранном extracted-срезе macOS 27.2 есть bundled `entries.json` и исполняемое расширение, но Core Data `.mom` модели Aerial нет; поэтому Core Data-граф для macOS отдельно не подтверждён и не переносится с tvOS по сходству названий.

### R-18 — Выбор сцены, кэш и граница «видео / анимация» (уточняет D-07, U-09)

**Каталог и версия (macOS 27.2 / 26B123).** В бинарнике найдена строка конфигурации
`https://configuration.apple.com/configurations/internetservices/aerials/resources-config-27-2.plist`
и имена `AerialManifestURLOverride`, `AerialManifestLocalPathOverride`,
`AerialManifestForceLocal`; это статические признаки, сетевой ответ не получен.
Бинарник различает `bundledManifest`, `manifestDownloadURL`,
`manifestStorageURL`, `manifestJSONFileName`, `manifestSourceFileName`;
сообщения говорят «Loading downloaded manifest», а при ошибке —
«Loading fallback manifest». Значит встроенный `entries.json` — резервный
каталог, а не доказательство runtime-каталога. Есть отказ «Unable to decompress
manifest since file isn't downloaded», «No aerial categories found in manifest»
и миграционные сообщения о сбросе неизвестного ID к системному default.
Фактические config/manifest данные, URL версий внутри них и формат скачанного
ресурса не наблюдались.

**Выбор и shuffle (macOS 27.2).** Частота смены объявлена перечислением:
`AerialShuffleFrequency` = `fiveSeconds`, `twelveHours`, `continuously`,
`oneDay`, `twoDays`, `oneWeek`, `oneMonth`; отдельный флаг
`ShowFiveSecondAerialShuffleOption`. Каталог macOS для профиля 27.2 даёт 117/164
assets с `includeInShuffle=true`; 125/164 с `showInTopLevel=true`, причём у 8
значения такие: `showInTopLevel=true`, `includeInShuffle=false`. Это два разных
каталожных фильтра; фактическое UI-поведение по manifest не проверено.
`playOrder` — целочисленное поле Core Data с default −1, `preferredOrder` —
поле порядка в каталоге; точная логика применения обоих полей по именам не
устанавливается, их нельзя считать взаимозаменяемыми. В бинарнике видны
`ShuffleItemLoader`, `ROTATES_THROUGH_%d_AERIALS`, `selectedAerialIDs`,
`AerialChoiceConfiguration(assetID)`, `ActiveAerialWallpaperRegistry`.
Для динамических заставок отдельно существуют `AerialSolarPosition`, `AerialAppearance`, `AerialVariant` и `combineVariants`. Четыре `GG_*` записи с `variant` — это light/dark × landscape/portrait, все с `includeInShuffle=false`; это не самостоятельные элементы обычного shuffle. `combineVariants=true` находится на единственной динамической подкатегории в bundled manifest; как её исполняет runtime, строками не доказано. Солнечные фазы (`GG_A_SUNSET`, `GG_A_DAY`, `GG_A_EVENING`, `GG_A_NIGHT`) — отдельные записи одной подкатегории, а не кадры одного файла.

**Кэш (macOS 27.2).** Разрешённый корень — `/Library/Application Support/com.apple.idleassetsd/`; виден подкаталог `Customer/`. В бинарнике отдельно названы `manifestStorageURL`, `manifestThumbnailStorageURL`, `manifestVideoStorageURL`, `progressCache`, `resumeDataCache`, `NSCache`, `CacheDeleteManager` и `cacheDeleteManager:filesWereRemoved:` — отдельно организованы manifest, thumbnails и videos, есть прогресс/возобновление загрузки и реакция на освобождение кэша. Символы — признак кодовых путей/свойств, а не прямое наблюдение фактических файлов или заполненного кэша. Точные файлы/TTL/лимиты по строкам не устанавливаются. Манифестом и файлами заведуют `AerialAssetManifestManager`, `AerialActivityScheduler`, `AerialNetworkMonitor`, `AerialAssetLoader`; политика загрузки — `AerialBackgroundDownloadPolicy` с тремя отказами: состояние устройства, бюджет времени, недоступная сеть;
полнометражная версия умолчаний грузится отдельно и только при разрешённых
автоматических загрузках системных данных. Отметки: `LastAerialDownloadDate`,
на запись — `WallpaperAssetDownloadState` (`assetID`, `progress`,
`isDownloaded`). Кроме того, встречаются `AerialAsset.lastDownloaded`,
`First asset already downloaded`, `Re-downloaded in-use video` и загрузка
missing combined variants — признак ранжирования/восстановления уже
используемого контента, но не его фактического планировщика. Отладочный интерфейс: `downloadAsset`, `removeAsset`,
`downloadAssetState`, `accessAllAssets`, `DebugAssetType` (в том числе
`downloaded`).

**Кэш (tvOS 27.2).** LaunchDaemon `idleassetsd` работает под пользователем `mobile`, отдаёт
MachServices `com.apple.idleassetsd.xpc`, `com.apple.idleassetsd.ambient.xpc` и
`com.apple.idleassetsd.CacheDelete`; entitlement перечисляет
`/Library/Caches/com.apple.idleassetsd/` и
`/Library/HTTPStorages/com.apple.idleassetsd/`. В том же наборе разрешённых путей
встречается `/Library/Caches/com.apple.AppleTV/ScreenSaverImages/`, но это
отдельный photo/screensaver cache path: принадлежность его к видеокэшу Aerial
не подтверждена. Настройки
`com.apple.idleassetsd.etags` и `com.apple.idleassetsd.portraitClock`.
Демон просыпается по notifyd: изменения настроек и типа хранителя,
`IdleScreenRefreshIntervalChanged`, фильтр Photos, обновление службы ассетов,
завершение старта PineBoard, смена языка. Права:
`com.apple.private.CacheDelete` и `com.apple.private.assetsd.xpcstore_restricted.access`.

**FairPlay на tvOS.** В правах того же `idleassetsd` есть `fairplay-client` и
`com.apple.fairplayd.versioned`. Это признак, что `idleassetsd` имеет доступ
к FairPlay-клиентской службе; сам по себе он не доказывает, что Aerial-медиа
защищено FairPlay или что macOS-видео загружается без защиты. Ключи и обмен не
проверялись — DRM по одному имени entitlement не утверждается.

**Постер на tvOS 27.2.** Aerial на tvOS больше не один проигрыватель:
`Applications/IdleScreen.app/Extensions/AerialPoster.appex` — провайдер
PosterKit (`com.apple.posterkit.provider`, роль `PRPosterRoleAmbient`), имя
сервиса `poster.aerial`, XPC `com.apple.idleassetsd.ambient.xpc`, доступ только
на чтение к `/Library/Caches/com.apple.idleassetsd/`. В `PosterInfo` есть
boolean `supportsSound`; в бинарном интерфейсе нет подтверждённого значения,
и entitlement `com.apple.QuartzCore.secure-mode` не следует интерпретировать
как настройку звука. Модель `IdlePosterKit`:

- `PosterInfo` — `posterState`, `shouldHideInSwitcher`, `availableCompositions`,
  `supportsSound`, описание, `needsMoreAssets`;
- `Composition` — `id`, `assetGroups`, необязательная `configuration`;
- `AssetGroup` — `id`, `pScore`, `paGroup`;
- `RecencyTracker.Entity` — `currentRelevance` и `beginning` (дата).

Вызовы в бинарнике: `downloadDatesOfPlayableAssets(in:)`, `makeCompositions(in:)`;
сообщения: «Creating composition with p-score: %f, r-score: %f», «No playable
assets. Returning default composition.», «Unexpected snapshot type for
poster.aerial». Это статический признак пути, который строит composition с
p-score/r-score и recency, а не доказательство точного алгоритма сортировки,
выбранной сцены или живого воспроизведения. Поля `assets`, `dateDownloaded`, `localAssetURL`
поступают расширению от службы, а не из JSON. Отдельный bundled macOS movie
`/System/Library/Wallpapers/.default/Golden Gate.mov` подтверждает наличие
локального default-видео в этом профиле, но не формат transition-анимаций.

**Видео и анимации — разные понятия; отдельного типа «анимация» здесь не найдено.** Все 164 URL в bundled macOS manifest ведут на `.mov` и имеют единственный ключ `url-4K-SDR-240FPS`; запись Asset указывает на видеофайл. POI содержат числовые ключи и ID точек; что они маркируют моменты/кадры внутри ролика и используются для смены временной/солнечной фазы — гипотеза по данным и именам, точное runtime-поведение не снято. Динамическая подкатегория помечена `combineVariants=true` и содержит четыре appearance/orientation-варианта; точная семантика объединения и способ композитинга по manifest и строкам не подтверждены. В бинарнике есть строки `Attempting to download %ld missing combined variant(s)` и `Failed to download missing combined variant`, что подтверждает background-путь дозагрузки объединённых вариантов, но не порядок отображения и не сам алгоритм композиции. Символы `WeakVideoWallpaper`, `videoGravity`, `VariantSignature` и `combinedVariantRegistry` подтверждают в macOS отдельные понятия видео и объединённых вариантов, не формат рендеринга.

На tvOS `AerialPoster` содержит `makeCompositions(in:)`, `downloadDatesOfPlayableAssets(in:)` и модели групп/композиций; это статический признак пути выбора/представления playable assets, не замер работающего проигрывателя и не Core Data/manifest entity типа Animation. `TVScreenSaverStyleCascade`, `KenBurns`, `Origami`, `Snapshots` и прочие стили относятся к photo screensaver app и не доказывают анимационный формат Aerial. В этом наборе нет подтверждённой отдельной схемы «анимаций Aerial»; анимации перехода, если они есть, надо проверять на устройстве отдельно от декодирования `.mov`.

**Что это меняет у нас.** Читатель `Wallpaper/aerials/catalog.rs`
(`pick_variant`) перебирает только `url-1080-H264`, `url-1080-SDR`,
`url-4K-SDR`, `url-4K-H264`, `url-1080-HDR`, `url-4K-HDR`; ключа
`url-4K-SDR-240FPS` там нет, поэтому каждая запись манифеста 27.2
отбрасывается и разбор заканчивается ошибкой «catalog has no playable
entries». При этом `docs/REFERENCES.md` и `docs/ARCHITECTURE.md` уже называют
это поле для macOS 14/15/26 — расхождение документации с кодом, а не с
поведением Apple. Категорий, подкатегорий, `includeInShuffle`, `showInTopLevel`,
`variant` и `pointsOfInterest` читатель не разбирает вовсе, поэтому выбор сцен
по ним невозможен. Запись закрывает вопрос о схеме каталога и модели, но не
закрывает U-09: сетевой обмен, длительности, переходы и DRM не проверены.

**Статус:** схема bundled-каталога подтверждена по артефакту macOS 27.2
(26B123); Core Data-модель, связи и история миграций — по модели tvOS 27.2
(24K122). Swift-модель macOS установлена только по символам и coding-key
строкам. Enum shuffle, названия cache buckets и категории policy-отказов —
признаки из строк бинарника, не runtime-наблюдения. Адрес и override — статические строки, сеть не снималась;
FairPlay и композиции — признаки из прав, символов и журналов, без прогона.
Слой, в котором вообще может жить композитинг и переход, уточнён в R-20:
в расширении его нет.

### R-20 — Расширение Aerial не декодирует и не выводит видео: граница «расширение / WallpaperExtensionKit / агент» (уточняет R-18, D-07)

Срез: macOS 27.2, `26B123`, `WallpaperAerialsExtension` `313.1.14.401`,
extension point `com.apple.wallpaper`. Подробности и таблицы —
[AERIAL-MACOS27-LIFECYCLE](AERIAL-MACOS27-LIFECYCLE-20261203.md).

- В трёх срезах (`x86_64`, два `arm64e`) по 40 dylib-команд: 22
  `LC_LOAD_DYLIB` и 18 `LC_LOAD_WEAK_DYLIB` (`LC_LAZY_LOAD_DYLIB` нет ни
  одной — проверено разбором load commands). AVFoundation, VideoToolbox,
  CoreMedia и их оверлеев нет ни в одной из двух групп; AppKit и SwiftUI —
  тоже. В 228 импортируемых символах (на срез) нет `AVPlayer*`, `AVSampleBuffer*`,
  `CMVideo*`, `CVPixelBuffer*`, `VTDecompression*`, `CALayer`, `CAContext`,
  `IOSurface`, `NSView`/`NSWindow`, `NSNotificationCenter`/`addObserver`. То
  есть код расширения не ссылается на декодирование, вывод или снимок
  поверхности, а передаёт фреймворку список файлов.
- Слабая часть — только Swift-оверлеи (`QuartzCore`, `Metal`, `MetalKit`,
  `SceneKit`, `SpriteKit`, `ModelIO`, `CoreImage`, `GLKit`, `Accelerate`,
  `Spatial`, `simd`, `IOKit`, `OSLog`, `CoreAudio`, `ObjectiveC`,
  `UniformTypeIdentifiers`, `CoreFoundation`, `_Builtin_float`). Поэтому
  «в зависимостях есть `libswiftQuartzCore`» верно только для слабо
  слинкованной группы, и о рендеринге это не говорит ничего: autolink
  добавляет оверлей по упоминанию типа в сигнатурах, даже без вызовов.
- Воспроизведение принадлежит `WallpaperExtensionKit`: `VideoWallpaper.request(_:host:shouldLoop:)`
  и `setVideos(_:)`, а также `Video.Configuration(videos:).encode()`. Расширение
  отдаёт список `Video`, а не кадры.
- Ротация описана контрактом `ShuffleWallpaper.request(request:host:cyclerFactory:items:trigger:shuffler:shouldPersistAndRestoreOrder:loader:backgroundColor:make:)`:
  `ShuffleTrigger.onContentEnd` либо `.afterDuration(Duration)`,
  `RandomItemShuffler`, сохранение порядка, `ShuffleItemLoader.load(for:allowsNetworkAccess:)`.
- Lifecycle приходит параметрами: `destination`, `presentationMode`,
  `activityState` есть в `WallpaperCreationRequest` и в
  `ShuffleWallpaper.Environment`. В импортах нет `NSNotificationCenter`,
  `CGDisplay*`/`CGS*`, `IOPM*`, `NSWorkspace`, собственных `Timer` и
  `DispatchSource`. Это отсутствие символов, а не доказательство: опрос мог бы
  идти через сам фреймворк.
- Категория `dynamic-aerials` содержит ровно четыре ассета
  (light/dark × landscape/portrait) с `combineVariants: true`. У них
  **единственные** оси варианта — `appearance` и `orientation`; ключа
  `selectableVariantDimensions` в bundled-файле нет, `variant` и
  `videoGravity` есть только у этих четырёх из 164.
- Про `solar` точнее: в bundled-манифесте 27.2 полей `solar`/`altitude`/
  `azimuth` нет (0 вхождений), **но формат их поддерживает** — в бинарнике есть
  coding-keys `solar`, `altitude`, `azimuth`, `selectableVariantDimensions` и
  тип `Video.SolarPosition`. Скачиваемый манифест не наблюдался.
- Из этого **не** следует, что Aerial не выбирает сцену по времени суток:
  `GG_A_SUNSET/DAY/EVENING/NIGHT` — четыре независимых ассета без связи в
  манифесте; ручной или вычисляемый у них выбор — не установлено.

**Что это меняет.** Утверждение R-18 «анимации перехода надо проверять на
устройстве» остаётся верным, но причина теперь точная: реализации перехода в
расширении нет вообще. Слой, в котором живёт композитинг, — приватный
`WallpaperExtensionKit`; его бинарник в системном томе этого образа
отсутствует (он в dyld shared cache, а каталога кэша в образе нет).
`WallpaperAgent` при этом извлечён и разобран отдельно — см. R-22. Поэтому
crossfade, кривая перехода и стоп-кадр из этого набора по-прежнему не
выводятся, хотя общая схема агента (два живых экземпляра обоев,
мультиплексор слоёв, пауза пересчёта desktop effects) уже известна.
`WallpaperDestination` (desktop/screenSaver) подтверждает, что оба режима —
один механизм, но не порядок смены поверхностей. Строки агента описывают,
**что** анимация при смене содержимого есть
(`Updating shared wallpaper for content change using animation`), но не её
длительность, кривую и то, кто её исполняет.

### R-21 — Какие поля wire-spec код не читает и что об этом скажет трасса (уточняет R-16…R-20 по границам)

Срез кода: ветка `research/device-observations`, `0e7dd90` плюс правки
3 декабря 2026 (трасса, `sessionUUID`). Таблицы и приоритеты —
[AIRPLAY-FIELD-GAP](AIRPLAY-FIELD-GAP-20261203.md). Только чтение кода.

- Initial SETUP: читаются `timingProtocol`, `timingPort`,
  `isRemoteControlOnly`, `ekey`/`eiv` (только под `mirroring`), `groupUUID`,
  `timingPeerInfo`, `streams`. С 3 декабря 2026 читаются и `sessionUUID` с
  `isScreenMirroringSession`: SETUP с тем же UUID с того же адреса
  присоединяется к сессии (получает `id` владельца), чужой адрес с тем же
  UUID отклоняется; назначение хранится явно и перекрывает вывод из типов
  потоков. Не читаются `isGroupLeader`, `groupContainsGroupLeader`,
  `isMultiSelectAirPlay`, `timingPeerList`, `deviceID`/`macAddress`/`name`/
  `model`, `sourceVersion`/`osName`/`osVersion`/`osBuildVersion`.
- Дескрипторы: `ct`, `ss`, `sr`, `spf`, `ch`, `shk`, `type`; для видео —
  `streamConnectionID`. Не читаются `audioFormat` (отдельное от `ct`
  пространство), входящие `latencyMax`/`latencyMin`, `usingScreen`.
- Конверт: `CSeq` копируется в ответ, но не проверяется на монотонность и
  повторы; `Session` не читается вовсе, состояние живёт в TCP-соединении,
  поэтому повторный `SETUP` без `ANNOUNCE` даёт 400. `User-Agent`,
  `X-Apple-ProtocolVersion`, `Active-Remote`, `DACP-ID` не читаются;
  `X-Apple-HKP` проверяется только на наличие.
- Трасса: заголовки из `HIDDEN` не пишутся совсем, неизвестные — как
  `present`, пока в записи меньше 16 полей. Тело с 3 декабря 2026 пишется
  составом: `bk.<ключ>` = тип и длина, ключи отсортированы, для
  `ekey`/`eiv`/`shk` — только `len:<n>` ([WIRE-TRACE-FORMAT](WIRE-TRACE-FORMAT.md)).
  Поэтому отчёт показывает, **прислал ли** отправитель поле, но не **что** в
  нём; для SDP (не словарь) остаётся отпечаток. Наличие `X-Apple-Session-ID`
  по-прежнему не видно — оно в `HIDDEN`.
- Профиль: собственный `_airplay._tcp` объявляет `fex`, `pk`, `protovers`,
  `vv`, `fv`, `osvers`, `acl`, но discovery читает у других только `features`,
  `flags`, `srcvers`, `model`, `at` и идентификаторы. Свои расширенные
  возможности мы объявляем, чужие — не разбираем.

**Статус:** проверка кода, не поведения. Ни один пункт не подтверждает, что
реальный отправитель пришлёт эти поля или отреагирует на их отсутствие.
`sessionUUID` и `isScreenMirroringSession` проверены **только
синтетическими** SETUP в `session_tests` (`services/media/src/rx.rs`):
реальный отправитель их не присылал, и что он делает при расхождении
объявленного назначения с типами потоков — неизвестно.

### R-22 — WallpaperAgent извлечён: режимы и границы цикла (уточняет R-20)

Срез: macOS 27.2, `26B123`. Из расшифрованного APFS-тома извлечены
`WallpaperAgent` (5 222 224 байта, `CFBundleVersion 313.1.14.401`),
`Wallpaper.appex` и `wallpaperexportd`; строки, импорты и полный разбор —
`devices/apple/macos/27.2-26B123` (`extracted-wallpaper/`, `strings/`,
`symbols/`, `WALLPAPER-LIFECYCLE.md`). Бинарников `WallpaperExtensionKit`,
`Wallpaper`, `WallpaperTypes` и `WallpaperFoundation` на системном томе нет —
лежит только `Info.plist`, поэтому реализация `VideoWallpaper` недоступна.

По классам и строкам агента (без исполнения) lifecycle такой: режимы
`default`/`locked`/`idle` разрешает он (`GlobalPresentationModeResolver`,
`PresentationModeObserver`), обновление идёт diff'ом полей
(`needsWallpaperUpdate: …`), смена содержимого не снимает старый экземпляр
сразу (`SharedWallpaper`, `SharedWallpaperRemovalScheduler`), слой расширения
он подставляет себе (`LayerMultiplexer`), а пересчёт desktop effects на время
анимации выключает и возвращает по таймеру
(`_SLSTransactionSetDesktopEffectsCalculationIsEnabled`). Заставка — отдельная
ветка (`ScreenSaverWallpaper`, `WallpaperScreenSaverWindow`), экспорт для окна
входа — `ExportedWallpaperController` → `wallpaperexportd`. Детали и строки —
в `WALLPAPER-LIFECYCLE.md`; в AERIAL-документе оставлено только то, что нужно
для границы «расширение / агент».

**Что меняется.** Снято утверждение R-20, что `WallpaperAgent` в срезе
отсутствует. Уточнение про `snapshot`: хук (`WallpaperProxy.snapshot`,
`snapshotAllSpaces`) был и раньше, отсутствовала реализация фреймворка.
Главное не меняется: декодирование и переход между клипами Aerial — вне
расширения.

**Границы.** Длительность, кривая и субъект анимации не установлены
(дизассемблирование не выполнялось); «две поверхности» не наблюдались — в
строках только два живых объекта; реакция расширения на `presentationMode =
locked` не проверялась; отсутствие строк про заморозку стола перед заставкой
её не отрицает. Открытые вопросы — `WALLPAPER-LIFECYCLE.md` §9.

## Неизвестные данные по направлениям

| ID | Область | Вопрос | Что нужно для проверки |
| --- | --- | --- | --- |
| U-01 | Discovery | Значения всех feature/status bits, `featuresEx`, взаимное влияние TXT и `/info`; 32-битные части маски и неизвестные биты не терять. | Тесты с одной изменяемой возможностью и наблюдением переговоров на нескольких версиях. См. R-05. |
| U-02 | Audio/video | Профиль-зависимые порядок SETUP/RECORD, типы потоков, кодеки, ключевые поля и обработка ошибок. | Векторы и проверка отправитель↔приёмник по отдельным профилям; ответ 200 сам по себе не подтверждает воспроизведение. |
| U-03 | PTP/NTP | Выбор источника часов, grandmaster, домены, задержка пути, коррекция частоты и переход после потери участника. | Временные метки, пакеты, дрейф и фактическое аудиовыведение; NTP и PTP не считать взаимозаменяемыми. |
| U-04 | FairPlay | Граница `/fp-setup`, pair-setup/verify, ключей сеанса и защищённого контента; различия v2/v3/mode. | Независимые корректные и отрицательные векторы для конкретного профиля; не приравнивать совпадение длины к успешной авторизации. |
| U-05 | MRP | Полные значения полей protobuf, framing, корреляция ответов, now-playing, очереди, групповое состояние и восстановление после разрыва. | Векторы с неизвестными/повторёнными полями, разные версии и реальные команды. |
| U-06 | Companion | Объявление `_companion-link._tcp`, OPACK, состояние pair-verify, ограничения пульта и взаимодействие с MRP. | Независимые векторы и устройства; имя сервиса само не раскрывает формат. |
| U-07 | AirDrop | Обнаружение, согласие, каналы, аутентификация и передача файлов. | Отдельный профиль и сценарии отправки/приёма; не считать AirDrop частью AirPlay. См. R-13. |
| U-08 | Clipboard/Handoff | Транспорт канала `useractivityd` (Rapport, BLE плюс Wi-Fi, IDS), кодировка сообщений announce/deny/fault, формат sharing-токена и сроки. | Снять XPC между `pasted` и `useractivityd`, затем сетевой обмен; проверить Bluetooth и Wi-Fi по отдельности. См. R-14, R-19, R-15. |
| U-09 | Aerial | Сетевой обмен каталога, внутренние типы `remoteURLs`/`pointsOfInterest`, единицы POI, длительности сцен, переходы, выбор между вариантами и совместимость с защищённым медиа. Схема каталога macOS и Core Data-граф tvOS разобраны; граница «расширение / WallpaperExtensionKit» установлена. | Получить runtime downloaded manifest и сопоставить с bundled fallback, изучить secure-unarchive values из базы, снять длительности и переходы, подтвердить или снять признак FairPlay. См. R-16, R-17, R-18, R-20, R-22; не утверждать DRM по одному имени службы. |
| U-10 | Windows | Раздельные устройства аудио/видео, таймстемпы, выбор сетевого интерфейса, переносимость библиотек и длительные сессии. | Тестовая матрица ОС/сети/кодеков, деградация сети и несколько устройств. |

## Минимальный формат новой записи

1. Точное утверждение, его границы и значение в байтах/типах.
2. Состояние: гипотеза, подтверждено одним профилем, подтверждено несколькими профилями или опровергнуто.
3. Версия и роли участников, условия и ожидаемое поведение.
4. Воспроизводимый тест или вектор без личных данных, ключей и временных URL.
5. Ссылки на соответствующие страницы документации и затронутый код; конфликтующие трактовки хранить рядом до разрешения.

## Уточнения для отдельных профилей

Следующие записи содержат конкретные имена и поля, но не заменяют описания сетевого обмена. Профиль и сборка ограничивают область применимости записи; похожие имена в другой системе не доказывают идентичность поведения.

| ID | Профиль | Уточнение | Что остаётся неизвестным |
| --- | --- | --- | --- |
| D-01 | tvOS 27.2 / audioOS 27.2, 24K122 | Для синхронизации присутствует служба `clocksyncd`; её реализации в двух указанных профилях идентичны побайтно. Встречаются имена `TSDgPTPClock`, `GrandmasterID`, `IOTimeSyncUnicastUDPv4PtPPort`, `IOTimeSyncUnicastUDPv6PtPPort`. | Применяемые в каждом типе AirPlay-сессии параметры, формат и порядок пакетов, путь задержки и отклонение часов. Идентичность одного компонента не доказывает идентичность остальной системы. |
| D-02 | iOS 27.2 / 24B119 | В `airplayd` присутствует идентификатор `com.apple.timesync.ptp.manager`. | Какая ветка сеанса обращается к нему, каким интерфейсом и всегда ли она требуется. |
| D-03 | iOS 27.2 / 24B119 | В `pasted` присутствуют имена операций `ContinuityPasteboard` и сообщения о запросе типов и данных удалённого буфера. | Формат межустройственного запроса, правила доступа, активация в фоне и совместимость со сторонним узлом. Локальный идентификатор не является сетевым endpoint. Уточнено в R-14; владелец канала — `useractivityd`, см. R-19. |
| D-04 | macOS 27.2 / 26B123 | `mediaremoted` настроен на локальные службы `com.apple.mediaremoted.xpc`, `com.apple.mediacontrol.xpc` и уведомления изменения громкости DACP/AirPlay. | Сопоставление этих локальных событий с MRP/DACP-командами на сети и конкретными состояниями воспроизведения. |
| D-05 | tvOS 27.2 / 24K122 | В `rapportd` присутствуют `_companion-link._tcp` и имена операций PairVerify. | Точное объявление TXT, версия OPACK, порядок сообщений и условия авторизации; наличие имён не доказывает успешное сопряжение. |
| D-06 | tvOS 27.2 / 24K122 | Core Data-модель Aerial содержит `Asset`, `Category`, `Subcategory`, `User`; `remoteURLs`/`pointsOfInterest` — optional Transformable с `NSSecureUnarchiveFromData`, связаны отношения `Asset↔Category↔Subcategory` и персональный выбор `User`. Разобрано в R-17; формат JSON — R-16. | Внутренний class/value и mapping transformable values к JSON; runtime-содержимое пользовательской базы. |
| D-07 | macOS 27.2 / 26B123 | Компонент Aerial содержит `AerialAssetManifestManager`, `AerialBackgroundDownloadPolicy`, manifest URL override, `manifestStorageURL`/`manifestThumbnailStorageURL`/`manifestVideoStorageURL`, `ShuffleItemLoader`. Разобраны bundled schema и имена слоёв кэша в R-16/R-18. | Содержимое скачанного config/manifest, runtime-выбор и cache lifetime, длительности сцен и типы переходов. |
| D-08 | iOS 27.2 / 24B119 | Имеются компоненты `airplayd`, `sharingd`, `rapportd`, `companiond`, `mediaremoted`, `pasted`, `clocksyncd` и `fairplayd.H2`. | Распределение обязанностей между ними и библиотеками, конкретные сценарии отправителя и границы использования защищённого контента. |

### Как пополнять

Для каждого нового поля или бита указывать конкретное значение и профиль, затем отдельно — что проверено функционально. Если известен лишь идентификатор, сохранять статус **признак**; не превращать его название в описание сетевого формата. Исправление старого утверждения должно указывать его место в текущей документации и точную замену. При изменении кода привязывать запись к тесту и версии проекта.
