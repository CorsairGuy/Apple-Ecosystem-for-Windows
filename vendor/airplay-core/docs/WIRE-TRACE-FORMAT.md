# Формат трассы обмена (JSONL)

Срез: 3 декабря 2026. Одна строка — одно событие. Формат пишут ядро
(`services/media/src/wire.rs`) и Windows-приложение (`airplay/src/wire.rs`);
строку-фикстуру проверяют оба теста, поэтому расхождение ловится сборкой, а
не глазами.

Включается переменной окружения `AIRPLAY_TRACE=<путь>`; без неё вызовы — no-op.
Файл открывается на дозапись, поэтому прогоны можно накапливать, а `seq`
начинается с нуля в каждом процессе.

## Строка

```json
{"v":1,"seq":0,"ts":1764752400123,"up_ms":12.500,"src":"core","ev":"rtsp.request","sess":null,"f":{"method":"GET","path":"/info","peer":"127.0.0.1","body_len":0,"body":"cbf29ce484222325"}}
```

| Ключ | Тип | Значение |
| --- | --- | --- |
| `v` | число | версия формата, сейчас `1` |
| `seq` | число | порядковый номер в процессе, с нуля |
| `ts` | число | миллисекунды эпохи UTC; форматирование оставлено потребителю |
| `up_ms` | число | миллисекунды от старта процесса, три знака |
| `src` | строка | `core` — ядро, `win` — Windows-приложение |
| `ev` | строка | вид события, см. ниже |
| `sess` | число или `null` | идентификатор медиасессии ядра |
| `f` | объект | поля события; порядок ключей сохраняется |

Тело-словарь описывается составом, а не отпечатком:

```json
{"v":1,"seq":4,"ts":1764752401044,"up_ms":44.100,"src":"core","ev":"rtsp.request","sess":null,"f":{"method":"SETUP","path":"/streams","peer":"192.168.1.20","h.content-type":"application/x-apple-binary-plist","body_len":812,"bk.acl":"array:2","bk.deviceID":"data:6","bk.ekey":"len:72","bk.sessionUUID":"string:36","bk.shk":"len:32","bk.streams":"array:1","bk.timingPort":"integer"}}
```

## События

| `ev` | Кто пишет | Поля |
| --- | --- | --- |
| `rtsp.request` | ядро | `method`, `path`, `peer`, `h.*`, `body_len`, состав тела `bk.*`/`bk_skipped` либо отпечаток `body` |
| `rtsp.response` | ядро | `method`, `path`, `status`, `dur_us`, `h.*`, `body_len`, состав тела `bk.*`/`bk_skipped` либо отпечаток `body` |
| `info.card` | ядро | `features`, `features_txt`, `status_flags`, `model`, `srcvers`, `accessory_type` |
| `session.state` | ядро | `from`, `to`, `reason` |
| `timing.anchor` | ядро | `rate`, `rtp`, `network_ns`, `timeline`, `playing`, `rtp_from_request` |
| `media.group` | ядро | `peers`, `grouped` |
| `app.receiver` | Windows | `state`, `port`, `model`, `features`, `status_flags`, `srcvers` |
| `app.lifecycle` | Windows | `component`, `action` |
| `app.viewer` | Windows | `state`, `pid` |

## Тела

| Поле | Когда пишется | Значение |
| --- | --- | --- |
| `body_len` | всегда | длина тела в байтах |
| `bk.<ключ>` | тело разобралось как plist-словарь | тип и длина значения, ключи отсортированы по имени |
| `bk.ekey`, `bk.eiv`, `bk.shk` | там же | только `len:<n>` — ни типа, ни значения |
| `bk_skipped` | в словаре больше 64 ключей | сколько ключей не попало в строку |
| `body` | тело не словарь: SDP, бинарь, пустое | 16 hex FNV-1a 64 |

Типы в `bk.*`: `string:<байты>`, `data:<байты>`, `array:<элементы>`,
`dictionary:<элементы>`, а также `integer`, `real`, `boolean`, `date`, `uid`
(длины у них нет) и `other` — на случай новой варианты в `plist::Value`.

Значения не пишутся никогда: ни для обычных ключей, ни для `ekey`, `eiv`,
`shk`. Отсортированный состав отвечает на вопрос «какие поля прислал
отправитель», но не на вопрос «что в них». Для разобранного словаря отпечаток
не пишется: его заменяет состав. Отпечаток остаётся только там, где больше
ничего сказать нельзя, — иначе одинаковые тела перестали бы склеиваться.

Разбор идёт тем же парсером с ограничением вложенности, что и в приёмнике
(`rtsp::plist::parse`), поэтому раздутое тело не снимает стек и в трассе.
Предел — 64 ключа на строку: тело приходит из сети и не должно раздувать лог.

## Что в трассу не попадает

- Значения полей тела: только имена ключей, типы и длины; для `ekey`, `eiv`
  и `shk` — только длина.
- Значения заголовков сопряжения и идентичности: `Authorization`,
  `Apple-Challenge`, `Apple-Response`, `X-Apple-HKP`, `X-Apple-CloudKX`,
  `X-Apple-Session-ID`, `X-Apple-StreamID`, `X-Apple-Device-ID`, cookies.
- Значения прочих заголовков: для них пишется `present`, значение — только
  для белого списка (`Content-Type`, `Content-Length`, `CSeq`,
  `ProtocolVersion`, `X-Apple-ProtocolVersion`, `X-Apple-ET`,
  `Audio-Latency`, `Public`, `Server`, `RTP-Info`).

## Какой прогон что проверяет

| Вопрос реестра | Что смотреть в трассе |
| --- | --- |
| R-04: набор методов и путей | `rtsp.request` / `rtsp.response`: пары `method path` и статусы; отчёт сравнивает их со списками HomePod и LG |
| C-01: открытый и шифрованный AP1 | `ANNOUNCE` и его статус: 200 — открытый принят, 501 — шифрованный отклонён |
| C-03, C-04, U-01: объявленные биты | `info.card`: `features`, `features_txt`, `status_flags`; отчёт раскладывает биты 15/16/17/27 |
| R-06: состояния сессии | `session.state` и `pair.complete` |
| R-08: якорь и часы | `timing.anchor`: `rate`, `rtp`, `network_ns`, `timeline` |
| Состав полей, которые прислал отправитель | `bk.*` у `SETUP` и `ANNOUNCE`: ключи с типами и длинами; отчёт печатает их секцией `bodies` |
| Группа | `media.group`: `peers`, `grouped` |
| Windows-сторона | события `src=win`: что именно запущено и на каком порту |

Трасса показывает, что произошло в этом прогоне. Она не доказывает
совместимость: ответ 200 означает, что приёмник ответил, а не что отправитель
принял результат.

## Прогон

```bash
# независимый клиент без сторонних пакетов
python tools/interop.py

# тот же прогон с pyatv: pip install "pyatv==0.14.5" "srptools==1.0.1"
python tools/interop.py --client pyatv

# отчёт по уже снятой трассе
python tools/wire_report.py /tmp/airplay-interop-1234.jsonl
python tools/wire_report.py trace.jsonl --require GET /info
```

Отчёт печатает состав тел отдельной секцией; одинаковые тела одного метода и
пути склеиваются (`x2`):

```
bodies:
  request  ANNOUNCE rtsp://x/1  len=214
    digest: cbf29ce484222325 (body is not a plist dictionary)
  request  SETUP /streams  len=812  x2
    keys: acl=array:2 deviceID=data:6 ekey=len:72 sessionUUID=string:36 shk=len:32 streams=array:1 timingPort=integer
```

Значений здесь нет ни одного: секция показывает ровно то, что записала трасса.

На этой машине `cargo` по умолчанию собран под MSVC, а ядро собирается
GNU-инструментарием MSYS2:

```bash
export PATH="/c/msys64/ucrt64/bin:$PATH"
export INTEROP_CARGO="rustup run stable-x86_64-pc-windows-gnu cargo"
```

`python tools/interop.py` возвращает 0, только если клиент получил успешные
ответы, трасса разобралась и `--require` выполнены.
