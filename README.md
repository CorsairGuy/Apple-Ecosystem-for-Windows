# Apple Ecosystem for Windows — обои и заставка

Windows-оболочка для Rust-ядра [`CorsairGuy/Wallpaper`](https://github.com/CorsairGuy/Wallpaper).
Ядро подключено git-зависимостью (`wallpaper-core`, закреплённый `rev`): состояния,
сценарии, каталоги, кэш и планировщик живут там и здесь не повторяются.

## Раскладка

```
wallpaper/            Windows-интеграция (библиотека + .scr)
  native/             C-слой устройств из прототипа: video.c, still.c, http.c
  src/devices.rs      безопасные обёртки над C (GStreamer, WIC, WinHTTP)
  src/desktop.rs      мониторы, слой WorkerW/Progman, окна, ввод, часы
  src/host.rs         цикл ядра: команды → окна/декодеры, события → ядро
  src/transport.rs    транспорт ядра поверх WinHTTP-слоя
  src/bin/saver.rs    .scr: просит хост войти в заставку и ждёт выхода
app/                  трей и настройки
  src/config.rs       ini-конфигурация → EngineConfig
  src/settings.rs     небольшое окно настроек и статус
  src/main.rs         трей, меню, жизненный цикл хоста
```

`native/` — это устройства, а не логика: композитор GStreamer с двумя слотами и
PTS-пробой, WIC-смешивание кадров, WinHTTP-загрузка с сертификатной политикой
прототипа. Ни одно решение о том, что показывать, в C не принимается.

## Сборка

Нужны MSYS2 UCRT64, GStreamer 1.0 (development), `pkg-config` и GNU-toolchain Rust.

```bash
export PATH=/c/msys64/ucrt64/bin:$PATH
export PKG_CONFIG_PATH=C:/msys64/ucrt64/lib/pkgconfig
rustup run stable-x86_64-pc-windows-gnu cargo build --workspace
```

`build.rs` вызывает `pkg-config` для `gstreamer-1.0`, `gstreamer-video-1.0`,
`glib-2.0` и линкует Win32-библиотеки. Готовые файлы:
`target/debug/apple-ecosystem-windows.exe` и `target/debug/saver.exe`.

При запуске `gstreamer-1.0/bin` должен быть в `PATH` (или рядом с `.exe`).

## Запуск

1. `apple-ecosystem-windows.exe` — иконка в трее. Меню: настройки, пауза,
   заставка, перезапуск ядра, выход.
2. Настройки пишутся в `%LOCALAPPDATA%\AppleEcosystem\wallpaper\wallpaper.ini`
   (переопределяется `APPLE_ECOSYSTEM_CONFIG`). Ключи: `item`, `saver_item`,
   `mode` (`live`/`static`/`saver`), `idle_seconds`, `catalog`, `day_manifest`,
   `state_dir`, `cache_dir`, `cache_limit_mb`, `prefetch`, `primary_only`,
   `offline`. Состав настроек предварительный и подлежит согласованию.
3. Заставка: скопируйте `saver.exe` как `wallpaper.scr` и выберите его в
   параметрах экрана. `.scr` не рисует сам — он поднимает событие
   `Local\WallpaperEnterSaver`, ждёт `Local\WallpaperSaverActive` и выходит,
   когда хост вернулся на рабочий стол.

`state.ini` и кэш лежат в `state_dir`; журнал хоста — `host.log` там же.

## Как связаны хост и ядро

* Хост отдаёт ядру `HostState`: простой (`GetLastInputInfo`), полный экран по
  правилу 98%, локальные минуты, PTS и длительность текущего кадра.
* Ядро возвращает очередь `Command`: `Open`, `Seek`, `Play`, `Pause`, `Rate`,
  `Alpha`, `Crossfade`, `Show/Hide`, `Place`, `Cursor`, `Still`,
  `StillWeight`, `SaveStore`, `Shutdown`.
* Хост возвращает события: `Opened`, `FirstFrame`, `Eos`, `Failed`,
  `Suspend/Resume`, `SessionLocked/Unlocked`, `Displays`, `Input`.
* `WM_POWERBROADCAST`, `WM_WTSSESSION_CHANGE` и `WTSRegisterSessionNotification`
  дают сон и блокировку сеанса; после сна ядро продолжает с сохранённого кадра.
* Раз в 1,5 с хост проверяет окна и слой: если Explorer перезапустился, окна
  пересоздаются, элемент открывается с последнего PTS, кадры суток
  восстанавливаются; смена раскладки мониторов уходит в ядро как `Displays`.

## Проверено

* `cargo build --workspace` (GNU-toolchain, GStreamer из MSYS2).
* `cargo test --workspace`: 4 теста конфигурации (значения по умолчанию,
  круговой ini-обмен, отсутствующий файл, отображение режимов).
* `saver.exe /s` без запущенного хоста завершается с кодом 0, не открывая окна.

## Не проверено

Сеанс Windows на машине сборки заблокирован, поэтому визуальные сценарии не
подтверждены: живое видео на рабочем столе, плавность замедления и перехода в
заставку, стоп-кадр, Dynamic Desktop, кросс-фейд каталога, несколько мониторов,
сон/пробуждение, блокировка сеанса, HDR и восстановление после перезапуска
Explorer. Компиляция и линковка не заменяют такую проверку.
