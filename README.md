# Apple Ecosystem for Windows — AirPlay и обои

Одно приложение в трее: приёмник AirPlay для iPhone/iPad и обои-заставка.
Протоколы, приёмник, HLS-обмен и обои подключены git-зависимостями
[`CorsairGuy/AirPlay`](https://github.com/CorsairGuy/AirPlay) и
[`CorsairGuy/Wallpaper`](https://github.com/CorsairGuy/Wallpaper) с
закреплёнными `rev`; в этом репозитории — только Windows-часть.

## Раскладка

```
airplay/                Windows-адаптер AirPlay (crate apple-airplay)
  src/receiver.rs       профиль DEXP и запуск приёмника
  src/video.rs          MRV1 → video-viewer.exe для зеркалирования
  src/photo.rs          фото → photo-viewer.exe
  src/player.rs         параметры HLS-плеера и показ его окна
  player/               dexp-gst-player.c — полноэкранный HLS-плеер
  native/               video-viewer.c (MRV1), photo-viewer.c (WIC), build.sh
  docs/                 заметки по HLS и диагностике
  bin/                  собранные .exe (не коммитятся)
wallpaper/              Windows-интеграция обоев (библиотека + .scr)
  native/               C-слой устройств: video.c, still.c, http.c
  src/devices.rs        безопасные обёртки над C (GStreamer, WIC, WinHTTP)
  src/desktop.rs        мониторы, слой WorkerW/Progman, окна, ввод, часы
  src/host.rs           цикл ядра: команды → окна/декодеры, события → ядро
  src/transport.rs      транспорт ядра поверх WinHTTP-слоя
  src/bin/saver.rs      .scr: просит хост войти в заставку и ждёт выхода
app/                    трей, настройки, запуск AirPlay
  src/config.rs         ini-конфигурация → EngineConfig
  src/settings.rs       небольшое окно настроек и статус
  src/main.rs           трей, меню, жизненный цикл AirPlay и хоста обоев
```

`native/` — это устройства, а не логика: композитор GStreamer с двумя слотами и
PTS-пробой, WIC-смешивание кадров, WinHTTP-загрузка с сертификатной политикой
прототипа. Ни одно решение о том, что показывать, в C не принимается.

## Сборка

Нужны MSYS2 UCRT64, GStreamer 1.0 (development), `pkg-config` и GNU-toolchain Rust.

```bash
export PATH=/c/msys64/ucrt64/bin:$PATH
export PKG_CONFIG_PATH=C:/msys64/ucrt64/lib/pkgconfig
export LIBCLANG_PATH=C:/msys64/ucrt64/bin
export CARGO_TARGET_DIR=$PWD/../apple-ecosystem-target
rustup run stable-x86_64-pc-windows-gnu cargo build --workspace
bash airplay/native/build.sh
```

`build.rs` вызывает `pkg-config` для `gstreamer-1.0`, `gstreamer-video-1.0`,
`glib-2.0` и линкует Win32-библиотеки. `airplay/native/build.sh` собирает
`airplay/bin/dexp-gst-player.exe`, `video-viewer.exe` и `photo-viewer.exe`;
эти файлы не коммитятся, но должны лежать рядом с приложением или в
`airplay/bin/` в дереве исходников.

Готовые файлы: `target/debug/apple-ecosystem.exe` и `target/debug/saver.exe`.

При запуске `gstreamer-1.0/bin` должен быть в `PATH` (или в `APPLE_GST_BIN`).
Приложение само добавляет `C:\msys64\ucrt64\bin` в PATH дочернего плеера.

## Установка

Одна копия на пользователя, одна запись в автозапуске:

```bash
install.cmd            # свежая сборка (если устарела), установка, запуск
install.cmd -Build     # пересобрать перед установкой
install.cmd -NoLaunch  # установить и не запускать
```

Скрипт кладёт приложение в `%LOCALAPPDATA%\Programs\Apple Ecosystem`, там же
`version.txt` с закоммиченной ревизией, останавливает запущенную копию через
её меню «Выход», заменяет файлы и снова запускает приложение. Ярлык в папке
`Startup` (`Apple Ecosystem.lnk`) указывает на `Start Apple Ecosystem.vbs` в
этой же папке, поэтому консоль при входе не мелькает. Второй запуск
`apple-ecosystem.exe` не создаёт второй экземпляр: он открывает настройки уже
работающего и выходит.

## Запуск

1. `apple-ecosystem.exe` — иконка в трее. Меню: состояние AirPlay,
   настройки, перезапуск AirPlay, перезапуск обоев, пауза/заставка обоев,
   выход.
2. Настройки пишутся в `%LOCALAPPDATA%\AppleEcosystem\wallpaper\wallpaper.ini`
   (переопределяется `APPLE_ECOSYSTEM_CONFIG`). Ключи обоев: `item`, `saver_item`,
   `mode` (`live`/`static`/`saver`), `idle_seconds`, `catalog`, `day_manifest`,
   `state_dir`, `cache_dir`, `cache_limit_mb`, `prefetch`, `primary_only`,
   `offline`. Ключи AirPlay: `airplay_enabled`, `airplay_port`,
   `airplay_audio` (WASAPI device id или `default`).

   Если `item`, `catalog` и `day_manifest` пусты, обои берут ролики Apple
   (`https://sylvan.apple.com/Aerials/resources-16.tar`, каталог tvOS 16).
   Клип скачивается целиком в оперативную память и отдаётся декодеру через
   локальный HTTP-сервер с поддержкой `Range`, поэтому на диск не попадает
   ничего, кроме манифеста (~2 МБ), а воспроизведение читает данные со
   скоростью памяти, а не канала. Декодер открывается только после полной
   загрузки клипа; следующее видео качается уже во время текущего. В памяти
   держится до трёх клипов (текущий, входящий кросс-фейдом и следующий).
   Манифест берётся по HTTPS с проверкой издателя Apple; загрузчик ходит
   через системный прокси Windows (`HKCU\...\Internet Settings`), если он
   включён. Свои каталоги по-прежнему скачиваются в кэш и проверяются по
   SHA-256; локальный `item` перекрывает каталог.

   Скорость здесь важна: один аэриал 1080p — это 172–288 МБ, поэтому при
   канале 5 Мбит/с первая картинка появится через несколько минут, а не
   сразу. Дальше клипы идут подряд, пока идёт загрузка следующего.
3. Заставка: скопируйте `saver.exe` как `wallpaper.scr` и выберите его в
   параметрах экрана. `.scr` не рисует сам — он поднимает событие
   `Local\WallpaperEnterSaver`, ждёт `Local\WallpaperSaverActive` и выходит,
   когда хост вернулся на рабочий стол.

`state.ini` и кэш лежат в `state_dir`; журнал хоста — `host.log` там же,
журнал AirPlay — `%LOCALAPPDATA%\AppleEcosystem\logs\airplay.log`.

### Профиль AirPlay

Зашит рабочий профиль: имя `DEXP`, модель `OLED55C4RLA.DRUQLJP`,
`features=0x8100527FFEE7`, accessory type `1`, PIN `1111`, source version
`550.10`. Это та связка, при которой iPhone показывает ТВ-иконку и работает
зеркалирование; менять её из настроек нельзя. Порт и звуковое устройство —
можно. Бит PTP (`1 << 41`) снят: приёмник не поднимает PTP-службу, и
отправитель не должен ждать неотвечающие часы; buffered audio (`1 << 40`)
оставлен, потому что тип 103 реализован. При включённом HLS ядро добавляет
бит `0x10`, поэтому в `/info` приходит `0x8100527FFEF7` — без него YouTube не
открывает reverse-канал.

Проверка приёмника без iPhone:

```bash
./apple-ecosystem.exe --airplay-self-test
```

Команда поднимает приёмник на 7124, читает `/info` и `/server-info` и
проверяет модель, имя и карточку видео. Собранное приложение — оконное, без
консоли, поэтому отчёт пишется в
`%LOCALAPPDATA%\AppleEcosystem\logs\self-test.log` (в debug-сборке ещё и в
терминал). Проверка плеера на локальных фикстурах:
`dexp-gst-player.exe <master.m3u8> --check`.

### Сертификат Apple и GStreamer

В системном хранилище этой машины нет корневого сертификата Apple
(`Apple Root CA`), поэтому https с `sylvan.apple.com` не проверить обычным
путём. Приложение пишет рядом с состоянием бандл `gst-ca.pem`: публичные корни
GStreamer плюс корень Apple и промежуточный `Apple Server Authentication CA`,
и передаёт его через `APPLE_GST_CA_FILE`. На сигнале `source-setup` источник
получает `ssl-ca-file` и `ssl-strict=true`; без бандла остаётся строгий режим
GStreamer, а не отключение проверки. Загрузка клипов идёт через WinHTTP: там
подпись листа проверяется по закреплённому промежуточному CA Apple, сроки
действия обоих сертификатов тоже, и только для хостов `*.apple.com`. Редирект
не выполняется молча — он возвращается вызывающему с адресом, чтобы поток с
непроверенного хоста не считался доверенным.

## Как связаны хост и ядро

* Хост отдаёт ядру `HostState`: простой (`GetLastInputInfo`), полный экран по
  правилу 98%, локальные минуты, PTS и длительность текущего кадра.
* Ядро возвращает очередь `Command`: `Open`, `Seek`, `Play`, `Pause`,
  `Alpha`, `Crossfade`, `Show/Hide`, `Place`, `Cursor`, `Still`,
  `StillWeight`, `SaveStore`, `Shutdown`. Скорости воспроизведения в протоколе
  нет: замедление строит хост, продвигая по одному декодированному кадру с
  интервалом из частоты самого ролика.
* Хост возвращает события: `Opened`, `FirstFrame`, `Eos`, `Failed`,
  `Suspend/Resume`, `SessionLocked/Unlocked`, `Displays`, `Input`.
* `WM_POWERBROADCAST`, `WM_WTSSESSION_CHANGE` и `WTSRegisterSessionNotification`
  дают сон и блокировку сеанса; после сна ядро продолжает с сохранённого кадра.
* Раз в 1,5 с хост проверяет окна и слой: если Explorer перезапустился, окна
  пересоздаются, элемент открывается с последнего PTS, кадры суток
  восстанавливаются; смена раскладки мониторов уходит в ядро как `Displays`.

## Проверено

* `cargo check -p apple-ecosystem` и `cargo build -p apple-ecosystem`
  (GNU-toolchain, GStreamer из MSYS2, отдельный `CARGO_TARGET_DIR`).
* `cargo test --workspace`: 4 теста конфигурации (значения по умолчанию,
  круговой ini-обмен, отсутствующий файл, отображение режимов).
* `saver.exe /s` без запущенного хоста завершается с кодом 0, не открывая окна.
* `apple-ecosystem.exe --airplay-self-test`: `/info` и `/server-info` отдают
  `DEXP`, `OLED55C4RLA.DRUQLJP` и карточку 639.
* `photo-viewer.exe --check`: WIC декодирует JPEG и печатает размеры.
* `dexp-gst-player.exe <fixture>/master-audio.m3u8 --check`: `READY`,
  `STREAMS audio=2 video=1`, `DURATION`, `POSITION` растёт.

Не проверено без iPhone: зеркалирование и фото с устройства, YouTube и
Shorts, пауза/перемотка/громкость с iPhone, ТВ-иконка. DRM/FairPlay не
поддерживается: ядро отвечает `415` и показывает карточку, а не видео.

## Не проверено

Сеанс Windows на машине сборки заблокирован, поэтому визуальные сценарии не
подтверждены: живое видео на рабочем столе, плавность замедления и перехода в
заставку, стоп-кадр, Dynamic Desktop, кросс-фейд каталога, несколько мониторов,
сон/пробуждение, блокировка сеанса, HDR и восстановление после перезапуска
Explorer. Компиляция и линковка не заменяют такую проверку.
