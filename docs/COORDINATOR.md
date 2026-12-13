# Координатор проекта: Apple Ecosystem for Windows

Документ для того, кто продолжит работу. Всё ниже проверено по репозиторию
`Apple-Ecosystem-for-Windows`. Если чего-то в репозитории нет, это сказано прямо.

Дата проверки: 10.12.2026. Версия в HEAD: `1a9021c`.

---

## 1. Что за проект

Одно приложение в системном трее Windows. Оно делает две вещи:

- **AirPlay-приёмник.** iPhone и iPad видят его как Apple TV (имя `DEXP`).
  Работает зеркалирование экрана, фото и видео по HLS.
- **Живые обои и заставка.** Обои — видео Apple Aerial на рабочем столе.
  Заставка — то же видео на весь экран с часами из стекла (дата сверху,
  крупное время под ней).

Состав по папкам:

| Папка | Что внутри |
| --- | --- |
| `app/` | Трей, меню, окно настроек, запуск AirPlay и хоста обоев |
| `wallpaper/` | Окна обоев и заставки, C-слой устройств, `.scr`-обёртка |
| `airplay/` | Windows-часть приёмника и три C-помощника (плеер, видео, фото) |
| `vendor/rust-glass/` | Движок стеклянных часов (отдельный workspace, не входит в сборку основного) |
| `build/` | Тестовые клипы и скриншоты (не отслеживается git) |

На чём написано:

- Rust, workspace из трёх пакетов `wallpaper`, `app`, `airplay`
  (`Cargo.toml`, `resolver = "2"`, издание 2021, `rust-version = "1.75"`).
- C — слой устройств: `wallpaper/native/` (GStreamer, WIC, WinHTTP, часы) и
  `airplay/native/` (плеер и окна).
- Win32 API через пакет `windows` 0.52, декодирование через GStreamer 1.0,
  часы через D3D11, окно настроек нарисовано на GDI.

Две части ядра не лежат в этом репозитории. Они подключены git-зависимостями с
закреплёнными `rev`:

- `wallpaper-core` — `github.com/CorsairGuy/Wallpaper`, `rev = "e590e0e"`;
- `runtime`, `media`, `sessions`, `device`, `audio_stream`, `mirror`, `video`,
  `hls` — `github.com/CorsairGuy/AirPlay`, `rev = "aee4aca"`.

Важно: `wallpaper/Cargo.toml` зависит от локального пути
`../vendor/rust-glass/crates/rust-glass`, а папка `vendor/rust-glass/` сейчас
**не в git** (`git status` показывает её как `??`). Чистый клон без этой папки
не соберётся. Не удаляйте её и не делайте `git clean -xdf`.

---

## 2. Как подготовить машину

На машине сборки сейчас стоит:

- Rust toolchain `stable-x86_64-pc-windows-gnu` и `stable-x86_64-pc-windows-msvc`
  (MSVC — по умолчанию). Собирать нужно **GNU**-toolchain.
- MSYS2 в `C:\msys64`, окружение UCRT64 (`/c/msys64/ucrt64/bin` существует).
- Целевая папка установки уже создана (см. раздел 7).

Что нужно, по README и `build.rs`:

1. **Rust** с целью `x86_64-pc-windows-gnu`:
   `rustup toolchain install stable-x86_64-pc-windows-gnu`.
2. **MSYS2 UCRT64**: `gcc` (для `airplay/native/build.sh`), `pkg-config`,
   `clang`/`libclang` (для `bindgen` в зависимостях).
3. **GStreamer 1.0 development** в MSYS2 (пакеты `mingw-w64-ucrt-x86_64-gstreamer`
   и dev-пакеты). `wallpaper/build.rs` требует через `pkg-config` ровно эти
   пять пакетов: `gstreamer-1.0`, `gstreamer-app-1.0`, `gstreamer-video-1.0`,
   `gstreamer-d3d11-1.0`, `glib-2.0`. Без `gstreamer-d3d11-1.0` сборка падает
   на `pkg-config --cflags`.
4. **Версии GStreamer** в репозитории не закреплены. В комментариях
   `build.rs` сказано, что API D3D11 стабилен на практике с 1.22. Ставьте
   свежий UCRT64-пакет и не меняйте его без причины.

Переменные окружения для сборки (из README и `tools/install.ps1`):

```bash
export PATH=/c/msys64/ucrt64/bin:$PATH
export PKG_CONFIG_PATH=C:/msys64/ucrt64/lib/pkgconfig
export LIBCLANG_PATH=C:/msys64/ucrt64/bin
export CARGO_TARGET_DIR=$PWD/../apple-ecosystem-target
```

Замечание: в текущей оболочке `pkg-config`, `gcc` и `clang` в `PATH` не видны,
пока не выполнен первый `export PATH`. Поэтому начинайте каждую сессию с него.

Для запуска GStreamer-DLL должны быть в `PATH` процесса:

- приложение добавляет `C:\msys64\ucrt64\bin` в `PATH` дочернего плеера само;
- при ручном запуске задайте `APPLE_GST_BIN` (по умолчанию
  `C:\msys64\ucrt64\bin`) и добавьте его в `PATH`;
- установленная копия запускается через `Start Apple Ecosystem.vbs`, который
  ставит `APPLE_GST_BIN` сам.

Требуемых абсолютных версий MSVC/GStreamer в репозитории нет. Не выдумывайте их.

---

## 3. Как собрать

Все команды — из корня `Apple-Ecosystem-for-Windows`.

**Debug (вся сборка):**

```bash
export PATH=/c/msys64/ucrt64/bin:$PATH
export PKG_CONFIG_PATH=C:/msys64/ucrt64/lib/pkgconfig
export LIBCLANG_PATH=C:/msys64/ucrt64/bin
export CARGO_TARGET_DIR=$PWD/../apple-ecosystem-target
rustup run stable-x86_64-pc-windows-gnu cargo build --workspace
bash airplay/native/build.sh
```

**Release (то, что ставится хозяину):**

```bash
export PATH=/c/msys64/ucrt64/bin:$PATH
export PKG_CONFIG_PATH=C:/msys64/ucrt64/lib/pkgconfig
export LIBCLANG_PATH=C:/msys64/ucrt64/bin
export CARGO_TARGET_DIR=$PWD/../apple-ecosystem-target
rustup run stable-x86_64-pc-windows-gnu cargo build --release -p apple-ecosystem
```

Профиль release: `lto = true`, `codegen-units = 1` (из корневого `Cargo.toml`).
Сборка release поэтому заметно дольше debug.

Куда попадают файлы:

- `$CARGO_TARGET_DIR/debug/apple-ecosystem.exe` и `.../debug/saver.exe`;
- `$CARGO_TARGET_DIR/release/apple-ecosystem.exe`;
- `airplay/bin/dexp-gst-player.exe`, `video-viewer.exe`, `photo-viewer.exe`
  (после `bash airplay/native/build.sh`; эта папка в `.gitignore`).

Если `CARGO_TARGET_DIR` не задан, cargo пишет в `./target`. Но
`tools/install.ps1` по умолчанию ищет release в `../agent-gnu-app-target`.
Чтобы не путаться, всегда задавайте `CARGO_TARGET_DIR` явно — либо
`../apple-ecosystem-target` (как в README), либо `../agent-gnu-app-target`
(как в скрипте установки). Двух разных значений одновременно быть не должно.

---

## 4. Как запустить

Из исходников (debug):

```bash
cd Apple-Ecosystem-for-Windows
export APPLE_GST_BIN=C:/msys64/ucrt64/bin
export PATH=$APPLE_GST_BIN:$PATH
"$CARGO_TARGET_DIR/debug/apple-ecosystem.exe"
```

Release-сборка собрана как оконное приложение без консоли
(`windows_subsystem = "windows"` в `app/src/main.rs`), поэтому вывода в
терминале не будет: смотрите журналы.

Какие окна появляются (классы Win32):

- `WallpaperTray` — скрытое окно трея, заголовок `Apple Ecosystem`.
  Второй экземпляр не создаётся: он открывает настройки уже работающей копии.
- `WallpaperSurface` — окно обоев на каждом мониторе и отдельное скрытое окно
  заставки (заголовок `Saver surface`) с тем же классом.
- `WallpaperNotify` — служебное окно хоста, заголовок `Wallpaper host`.
- `WallpaperSettings` — окно настроек. Открывается само при первом запуске
  (когда нет `wallpaper.ini`), дальше — двойным щелчком по иконке в трее или
  пунктом «Настройки…».

Окна обоев и заставки не забирают фокус (`WS_EX_NOACTIVATE`,
`WS_EX_TOOLWINDOW`).

Меню трея (правый клик): строка состояния AirPlay, «Настройки…»,
«Перезапустить AirPlay», «Перезапустить обои», «Обои: пауза / продолжить»,
«Обои: заставка», «Выход».

Где журналы:

| Файл | Что внутри |
| --- | --- |
| `%LOCALAPPDATA%\AppleEcosystem\wallpaper\host.log` | Обои: `READY …`, `FRAME …`, `VIDEO …`, `SAVER enter/leave/show/hide`, `DOWNLOAD failed`, `STATE saved` |
| `%LOCALAPPDATA%\AppleEcosystem\logs\airplay.log` | AirPlay, фильтр по `APPLE_LOG` (по умолчанию `info`) |
| `%LOCALAPPDATA%\AppleEcosystem\logs\self-test.log` | Отчёт `--airplay-self-test` |
| `%TEMP%\wallpaper-cycle\host.log` | Журнал стенда `cycle` |

Как читать `host.log`:

- `READY monitors=… playing=…` — ядро стартовало и готово.
- `VIDEO … presented=N saver=N surface=1920x1080 present_error=none` — счётчики
  кадров; `presented` должен расти.
- `SAVER enter reason=idle|…` и `SAVER leave reason=input` — вход и выход из
  заставки.
- `SAVER show cycle=… wait_ms=…` и `SAVER hide …` пишутся только в
  debug-режиме (`APPLE_WALLPAPER_DEBUG=1`).
- `SLOW N ms <команда>` — команда ядра выполнялась дольше 250 мс. Это первый
  признак подтормаживания.
- `DOWNLOAD failed <url>: <причина>` — не скачался клип.

Проверка приёмника без iPhone:

```bash
"$CARGO_TARGET_DIR/debug/apple-ecosystem.exe" --airplay-self-test
```

Отчёт всегда пишется в `logs\self-test.log`, в debug ещё и в консоль.

---

## 5. Тестовый билд и стенд `cycle`

`cycle` — бинарник `wallpaper/src/bin/cycle.rs`. Он сам поднимает хост обоев,
входит в заставку и выходит из неё заданное число раз и проверяет, что фокус не
менялся и кадры шли.

Точная команда (из корня, при заданных переменных из раздела 3):

```bash
rustup run stable-x86_64-pc-windows-gnu cargo run --release -p wallpaper --bin cycle -- build/clip-a.mp4 4
```

Первый аргумент — локальный клип, второй — число циклов. Без аргументов стенд
берёт `assets/test-a.mp4` (такого файла в репозитории нет) и 20 циклов, поэтому
клип указывайте всегда. Клип должен быть локальным: стенд не должен мерить сеть.
Готовые клипы лежат в `build/clip-a.mp4` и `build/clip-b.mp4`.

Ожидаемый результат — код выхода `0` и такие строки в конце:

```
cycles: 4 completed=4 missing=0
activation changes: 0
enter to visible: avg … ms, max … ms
saver preroll: avg … ms, max … ms
leave to hidden: avg … ms, max … ms
final foreground: <та же строка, что baseline foreground>
log: C:\Users\<вы>\AppData\Local\Temp\wallpaper-cycle\host.log
```

Что считается провалом (из кода `cycle.rs`):

- `missing > 0`: заставка не показалась, не ушла, кадры встали
  (`presented` не вырос на 90 и больше, меньше трёх отсчётов, шаг меньше 15),
  или заставка вышла сама по вводу;
- `activation changes > 0`: фокус сменился при входе или выходе;
- `final foreground` не равен `baseline foreground`;
- `the wallpaper never became ready` и выход `1`: за 20 с в журнале не появился
  `READY`.

Условия запуска: нужен разблокированный интерактивный рабочий стол, потому что
стенд реально показывает полноэкранную заставку. Стенд по умолчанию игнорирует
настоящий ввод; `APPLE_CYCLE_REAL_INPUT=1` включает его, и тогда тест может
упасть, если вы двигаете мышью.

Я этот стенд на машине не запускал: не было интерактивного сеанса для просмотра
заставки. В README проект сам отмечает, что визуальные сценарии на машине
сборки не подтверждены.

---

## 6. Где делается интерфейс

| Файл | Что отвечает |
| --- | --- |
| `app/src/main.rs` | Трей, иконка, меню, команды меню, жизненный цикл, журналы, AirPlay |
| `app/src/settings.rs` | Окно настроек: разделы, карточки, поля, переключатели, «Применить» |
| `app/src/config.rs` | Модель настроек, чтение и запись `wallpaper.ini`, каталог Apple |
| `app/src/icon.rs` | Иконка трея под светлую и тёмную панель задач |
| `app/src/certs.rs` | Бандл корней для GStreamer (`gst-ca.pem`) |
| `wallpaper/src/host.rs` | Окна обоев и заставки, вход/выход в заставку |
| `wallpaper/native/clock.c`, `glass_clock.c`, `glass_v2.c` | Часы заставки (C-часть) |
| `wallpaper/src/clock_engine.rs` | Мост к `rust-glass` для циферблата |
| `airplay/player/dexp-gst-player.c` | Окно HLS-плеера, его карточки и статус |

Как добавить пункт трея:

1. В `app/src/main.rs` в `show_menu()` добавьте
   `AppendMenuW(menu, MF_STRING, <новый id>, w!("Текст"))`. Занятые id: 1
   «Настройки», 2 пауза, 3 заставка, 4 перезапуск обоев, 5 выход, 6 перезапуск
   AirPlay, 10 строка состояния.
2. В `tray_proc`, ветка `WM_COMMAND`, добавьте такую же ветку `<id> => …`.
   Не занимайте id 5: по нему `tools/install.ps1` просит приложение закрыться.

Как добавить настройку (по шагам, так устроены все существующие):

1. `app/src/config.rs`: поле в `struct Config`, значение в `Default`, строку в
   `load()` (match по ключу), строку в `save()`, при необходимости — пересчёт
   в `engine()`.
2. `app/src/settings.rs`: новый `const ID_…`, поле в `struct Ui` и в
   `field()`/`field_mut()`, строка в `groups()` нужного раздела, id в
   `known_ids()`, чтение значения в `apply()`.
3. Если это выключатель — новый вариант в `enum SwitchKind` и его ветки в
   `value()`/`toggle()`.
4. Проверить тесты конфига: `cargo test --workspace` (README: четыре теста
   конфигурации — значения по умолчанию, круговой ini-обмен, отсутствующий файл,
   отображение режимов).

Где настройки на диске:

- `%LOCALAPPDATA%\AppleEcosystem\wallpaper\wallpaper.ini` — настройки
  (переопределяется переменной `APPLE_ECOSYSTEM_CONFIG`);
- `%LOCALAPPDATA%\AppleEcosystem\wallpaper\state.ini` — сохранённая позиция и
  режим;
- `%LOCALAPPDATA%\AppleEcosystem\wallpaper\cache\` — кэш своих каталогов;
- `%LOCALAPPDATA%\AppleEcosystem\wallpaper\host.log` — журнал обоев;
- `%LOCALAPPDATA%\AppleEcosystem\logs\` — `airplay.log`, `self-test.log`;
- `%LOCALAPPDATA%\AppleEcosystem\gst-ca.pem` — бандл корней для GStreamer.

Ключи, которые читает текущий `config.rs`: `item`, `saver_item`, `mode`,
`idle_seconds`, `catalog`, `day_manifest`, `state_dir`, `cache_dir`,
`cache_limit_mb`, `prefetch`, `primary_only`, `offline`, `airplay_enabled`,
`airplay_name`, `airplay_port`, `airplay_audio`.

Внимание: в файле на этой машине есть ключи `overlay_clock`, `overlay_date`,
`overlay_locale`, `overlay_opacity` и другие. Текущий `config.rs` их **не
читает и не пишет** — это остатки другой сборки. Правка таких ключей в файле
ничего не меняет.

---

## 7. Как ставить сборку хозяину

Установленная копия: `C:\Users\admin\AppData\Local\Programs\Apple Ecosystem\apple-ecosystem.exe`.
Помощники AirPlay — в подпапке `airplay\`. Ярлык автозапуска —
`Startup\Apple Ecosystem.lnk` → `Start Apple Ecosystem.vbs`.

Штатный путь (из корня, скрипт сам соберёт при необходимости, остановит
запущенную копию, заменит файлы, обновит `version.txt` и запустит приложение):

```bash
install.cmd              # собрать, если сборка устарела; установить; запустить
install.cmd -Build       # пересобрать перед установкой
install.cmd -NoLaunch    # установить и не запускать
```

`tools/install.ps1` копирует только `apple-ecosystem.exe` и `airplay\*.exe`.
Перед установкой он падает с ошибкой, если `airplay\bin\dexp-gst-player.exe`
нет: сначала `bash airplay/native/build.sh`.

Ручная установка (когда скрипт не нужен):

1. `git status` и `git rev-parse --short HEAD` — запомните ревизию.
2. Сделайте бэкап старого exe рядом с ним, с причиной в имени:
   `cp apple-ecosystem.exe apple-ecosystem.exe.before-<короткая-причина>`.
   Так уже лежат `apple-ecosystem.exe.before-clock-fix`,
   `apple-ecosystem.exe.prev` и другие. Сам `install.ps1` бэкапов не делает —
   это ручное правило.
3. Закройте запущенную копию через меню трея «Выход» (команда 5). Скрипт делает
   то же самое: шлёт `WM_COMMAND` с id 5 окну класса `WallpaperTray`, ждёт до
   12 с и только потом убивает процесс.
4. Скопируйте новый `apple-ecosystem.exe` в папку установки. Если файл занят,
   повторите через 0,5 с — Windows держит образ только что закрытого exe.
5. Обновите `version.txt`: одна строка `"<короткая ревизия> <ГГГГ-ММ-ДД ЧЧ:ММ>"`.
   Сейчас там `1a9021c 2026-12-09 13:38`. Эту строку пишет `install.ps1` сам.
6. Запустите через `wscript.exe "Start Apple Ecosystem.vbs"` (без консоли) или
   двойным щелчком по `Start Apple Ecosystem.cmd`.
7. Проверьте: иконка в трее, в `host.log` появился `READY`, в
   `%LOCALAPPDATA%\AppleEcosystem\wallpaper\` обновился `host.log`.

В папке установки лежат ещё `cycle.exe`, `saver.exe`, `surface.exe`,
`content.exe`. Их туда положили вручную: скрипт установки их не копирует.

Отдельная заставка Windows: `saver.exe` копируется как `wallpaper.scr` и
выбирается в параметрах экрана. Сам `.scr` ничего не рисует: он поднимает
событие `Local\WallpaperEnterSaver`, ждёт `Local\WallpaperSaverActive` и
выходит, когда хост вернулся на рабочий стол. Без запущенного хоста
`saver.exe /s` завершается с кодом 0.

---

## 8. Правила работы

1. **Сначала `git status`.** Сейчас дерево грязное: изменены `Cargo.toml`,
   `wallpaper/Cargo.toml`, `wallpaper/build.rs`, `wallpaper/src/*.rs`,
   `wallpaper/native/*`, добавлены `wallpaper/assets/Nunito.ttf`,
   `wallpaper/src/net.rs`, `wallpaper/src/clock_engine.rs`,
   `wallpaper/native/clock_engine.c` и другие. Есть папки вне git:
   `vendor/rust-glass/`, `_ref/`, `liquid-glass-engine/`, `mockup/`, `build/`.
   Не делайте `git checkout -- .`, `git reset --hard`, `git clean -xdf`:
   это уничтожит незакоммиченную работу и ломает сборку (пропадёт
   `vendor/rust-glass`).
2. **Не отключайте проверку TLS.** Проект специально сделан иначе: `app/src/certs.rs`
   пишет бандл `gst-ca.pem` (публичные корни GStreamer + Apple Root CA +
   Apple Server Authentication CA) и передаёт его через `APPLE_GST_CA_FILE`;
   источник получает `ssl-strict=true`. Загрузка клипов в `wallpaper/src/net.rs`
   проверяет цепочку через rustls, а WinHTTP-слой — по закреплённому
   промежуточному CA Apple и только для `*.apple.com`. Редирект на чужой хост
   не считается доверенным. Никаких `ssl-strict=false`, `TLS_VERIFY=0`,
   `--insecure` не добавлять.
3. **Ничего не ставить в хранилище сертификатов Windows.** Корень Apple не
   должен попадать в `certmgr`/`Cert:\LocalMachine`: доверие живёт только в
   файле бандла внутри папки приложения.
4. **Не удалять данные хозяина.** `%LOCALAPPDATA%\AppleEcosystem\` (настройки,
   `state.ini`, кэш, журналы), папка установки и файлы
   `apple-ecosystem.exe.before-*` — его данные и история откатов.
5. Не менять зашитый профиль AirPlay (`DEXP`, `OLED55C4RLA.DRUQLJP`,
   `features=0x8100527FFEE7`, PIN `1111`) без реальной причины: именно эта
   связка проверена.
6. Коммитить только по просьбе хозяина. Ветку, `git push` и деплой — тоже
   только по просьбе.

---

## 9. Частые проблемы

**Не собирается release.**

- Проверьте, что заданы все четыре переменные из раздела 3. Частая ошибка —
  запуск под MSVC-toolchain по умолчанию: нужен именно
  `rustup run stable-x86_64-pc-windows-gnu`.
- Ошибка `pkg-config … failed` — сборка не видит GStreamer: нет
  `PKG_CONFIG_PATH` или не установлен `gstreamer-d3d11-1.0`.
- Ошибка `bindgen`/`libclang` — нет `LIBCLANG_PATH`.
- `install.cmd -Build` падает на «AirPlay helpers are missing» — не выполнен
  `bash airplay/native/build.sh`.
- Release с `lto = true` и `codegen-units = 1` идёт долго. Это нормально, не
  прерывайте сборку на середине.
- Скрипт установки ищет `release\apple-ecosystem.exe` в
  `CARGO_TARGET_DIR` или в `..\agent-gnu-app-target`. Если вы собирали в
  `../apple-ecosystem-target`, задайте `CARGO_TARGET_DIR` и для скрипта.

**Окно не отвечает.**

- Окно настроек одно на процесс: второй экземпляр только показывает уже
  открытое. Если окно не перерисовывается, посмотрите `host.log`: строки
  `SLOW … ms` показывают, какая команда ядра тормозит.
- Закройте приложение через меню трея «Выход», а не через «Завершить процесс»:
  `quit()` останавливает хост и AirPlay и убирает иконку.
- `install.ps1` умеет закрыть зависшую копию: шлёт «Выход» окну
  `WallpaperTray`, ждёт 12 с, потом убивает процесс.
- Меню «Перезапустить обои» / «Перезапустить AirPlay» поднимает только
  соответствующую часть, не трогая вторую.

**Нет картинки из Apple CDN.**

- В `host.log` ищите `DOWNLOAD failed <url>: <причина>`.
- Проверьте TLS-путь отдельно: `cargo run -p wallpaper --bin cdn-check -- --fetch https://sylvan.apple.com/…`
  печатает `FETCH OK` или `FETCH FAILED` с причиной.
- Раздел настроек «Сеть» показывает маршрут последней загрузки (из кэша или из
  сети) и наличие режима «Автономно».
- Прокси берётся из `HKCU\…\Internet Settings` и копируется в `http_proxy` для
  GStreamer. Если прокси включён некорректно, загрузка встанет.
- Один клип 1080p — это 172–288 МБ. На канале 5 Мбит/с первая картинка
  появится через несколько минут. Пустой экран в первые минуты — не ошибка.
- Если `item`, `catalog` и `day_manifest` пусты, источник — каталог Apple
  `https://sylvan.apple.com/Aerials/resources-16.tar` (tvOS 16). Локальный
  `item` перекрывает каталог.
- `offline=1` в настройках запрещает сеть: картинки не будет.

**Заставка тормозит.**

- Смотрите в `host.log` пары `SAVER show cycle=… wait_ms=…` и `SAVER hide`:
  `wait_ms` — сколько ждали готовый кадр.
- Стенд `cycle` даёт цифры: «enter to visible», «saver preroll»,
  «leave to hidden». Растите их и сравнивайте прогоны.
- Медленное кино на источнике с низким FPS выглядит ступенчато:
  интерполяции кадров в проекте нет (это сказано в `AGENT_HANDOFF.md`).
- Первый кадр часов дорогой: движок создаёт устройство и компилирует шейдеры.
  В коде есть прогрев (`clock_engine.rs`), поэтому часы строятся, пока заставка
  ещё закрыта. Если прогрев убрать, заставка будет открываться с задержкой.
- Не заявляйте про 240 FPS, HDR и несколько мониторов без проверки: в README и
  `AGENT_HANDOFF.md` эти сценарии помечены как непроверенные.

---

## Что осталось непроверенным

- Стенд `cycle` и визуальные сценарии (живое видео на рабочем столе, плавность
  замедления, часы, несколько мониторов, сон и блокировка сеанса) на этой
  машине не запускались: нужен разблокированный интерактивный сеанс.
- Реальный приём с iPhone (зеркалирование, фото, YouTube, пауза и громкость)
  не проверялся — устройства нет. DRM/FairPlay не поддерживается: ядро
  отвечает `415` и показывает карточку.
- Версии GStreamer, MSVC и Windows в репозитории не закреплены.
