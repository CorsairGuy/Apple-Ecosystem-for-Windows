# Aerial на macOS 27.2: где кончается расширение и начинается хост

Срез: macOS 27.2. Расширение
`/System/Library/ExtensionKit/Extensions/WallpaperAerialsExtension.appex`,
`CFBundleVersion 313.1.14.401`, extension point `com.apple.wallpaper`,
`CFBundlePackageType XPC!`, `LSMinimumSystemVersion 27.2`. Приведённые факты
проверены и достоверны.

Метод: статический разбор расширения и системных описаний служб. Сетевой
обмен, дизассемблирование тел функций и runtime-наблюдение не выполнялись.

**Главный вывод, на котором держится всё остальное:** расширение Aerial не
декодирует и не показывает видео. Оно выбирает файлы, следит за их наличием в
кэше и отдаёт список в приватный `WallpaperExtensionKit`, который, судя по
контракту, и владеет воспроизведением и сменой клипов. Часть того, что делает
смену плавной, лежит не там, а в хосте: агент не снимает старый экземпляр
сразу (на время перехода в нём живут два объекта `SharedWallpaper`),
подставляет слой расширения через `LayerMultiplexer` и откладывает включение
desktop effects до конца анимации (§3.1). Самого `WallpaperExtensionKit` в
системном томе нет, поэтому кривая и длительность перехода между двумя клипами
из этих данных не выводятся.

## 1. Что расширение линкует, а что нет

Бинарник универсальный (три среза: `x86_64` и два `arm64e`); наборы
зависимостей в них одинаковы. dylib-команд 40: 22 `LC_LOAD_DYLIB` и 18
`LC_LOAD_WEAK_DYLIB`; `LC_LAZY_LOAD_DYLIB` нет ни одной (проверено разбором
load commands, не по именам библиотек).

Eager-часть (22): `WallpaperExtensionKit`, `WallpaperFoundation`, `Wallpaper`,
`WallpaperTypes`, `WallpaperAnalytics`, `Foundation`, `CoreFoundation`,
`CoreGraphics`, `Combine`, `ExtensionFoundation`, `Network`, `CoreAnalytics`,
`CoreUtils`, `libarchive`, `libobjc`, `libSystem` и шесть рантаймов Swift —
`libswiftCore`, `Dispatch`, `Synchronization`, `XPC`, `_Concurrency`, `os`.

Weak-часть (18) — только Swift-оверлеи: `QuartzCore`, `Metal`, `MetalKit`,
`SceneKit`, `SpriteKit`, `ModelIO`, `CoreImage`, `GLKit`, `Accelerate`,
`Spatial`, `simd`, `IOKit`, `OSLog`, `CoreAudio`, `ObjectiveC`,
`UniformTypeIdentifiers`, `CoreFoundation`, `_Builtin_float`.

Что из этого действительно следует: `AVFoundation`, `VideoToolbox`,
`CoreMedia` и их оверлеев нет ни в одной из двух групп; `AppKit` и `SwiftUI` —
тоже. Слабо слинкованный оверлей подгружается только при реальном обращении,
а среди 228 импортируемых символов (по каждому срезу) нет ни `CALayer`, ни
`CAContext`, ни `IOSurface`, ни
`AVPlayer*`/`CMVideo*`/`CVPixelBuffer*`/`VTDecompression*`, ни
`NSView`/`NSWindow`, ни `NSNotificationCenter`/`addObserver`. То есть
графические оверлеи объявлены, но кода, который бы ими пользовался, в
расширении не видно: оно передаёт фреймворку список файлов, а не кадры.

Поэтому утверждение «в зависимостях есть `libswiftQuartzCore` и родня»
верно только наполовину: они есть как `LC_LOAD_WEAK_DYLIB` и их нет как
`LC_LOAD_DYLIB`. Сама такая команда о рендеринге не говорит ничего —
Swift-компилятор добавляет оверлей слабой ссылкой по autolink, если тип из
модуля упомянут в сигнатурах, даже когда вызовов нет. Так же и символы
`__swift_FORCE_LOAD_$_swift{QuartzCore,Metal,MetalKit,SceneKit,SpriteKit}`
ничего не доказывают ни в одну, ни в другую сторону.

## 2. Контракт, который расширение реализует

Восстановлено по demangled Swift-символам (`$s21WallpaperExtensionKit...`).

| Элемент | Сигнатура / поля | Что означает |
| --- | --- | --- |
| `Wallpaper` (протокол) | `make(request: WallpaperCreationRequest, host: WallpaperHostProxy) async throws -> Wallpaper` | Единственная точка входа: хост просит создать обои и даёт прокси для обратных вызовов |
| `VideoWallpaper` | `request(_:host:shouldLoop:) async throws -> VideoWallpaper`; `setVideos(_ videos: [Video]) async` | Видео-обои: зацикленность задаётся флагом при создании, набор файлов передаётся отдельно |
| `ShuffleWallpaper` | `request(request:host:cyclerFactory:items:trigger:shuffler:shouldPersistAndRestoreOrder:loader:backgroundColor:make:)` | Обои-ротация: элементы, триггер смены, шаффлер, загрузчик, фабрика на каждый элемент |
| `ShuffleWallpaper.Environment` | `destination: WallpaperDestination`, `presentationMode: WallpaperPresentationMode`, `activityState: WallpaperActivityState` | Каждому элементу ротации хост сообщает, где он и в каком состоянии |
| `ShuffleTrigger` | `.onContentEnd`, `.afterDuration(Duration)` | Смена привязана к концу клипа либо к таймеру |
| `WallpaperCreationRequest` | `descriptor`, `cacheDirectory`, `destination`, `isPreview`, `presentationMode`, `activityState`, `systemAppearance`, `debugBackgrounds` | Полный набор контекста, который хост передаёт при создании |
| `Video` | `variants: [Variant]`, `default: Variant`, `allURLs` | Один логический Aerial = набор вариантов |
| `Video.Variant` | `url`, `orientation`, `systemAppearance`, `solar: SolarPosition?`, `videoGravity` | Ключ выбора варианта |
| `Video.SolarPosition` | `altitude`, `azimuth` (Double, Double) | Позиция солнца как ключ варианта |
| `Video.VideoGravity` | `.resize`, `.resizeAspectFit`, `.resizeAspectFill` | Режим вписывания кадра |
| `AerialsChoiceConfiguration` | `assetID`, `encode()/decode()` | Сохранённый выбор — идентификатор ассета, а не URL |
| `Video.Configuration` | `videos: [Video]`, `encode() -> Data` | Набор видео сериализуется в `Data` для хоста/сохранения |

Из этого следуют два важных факта о lifecycle:

1. **В импортах расширения нет подписки на системные события.** Нет
   `NSNotificationCenter`/`addObserver`, нет `CGDisplay*`/`CGS*`/`IOPM*`,
   нет `NSWorkspace` и нет собственных `Timer`/`DispatchSource`. Всё, что
   расширение знает о своём положении, приходит параметрами (`destination`,
   `presentationMode`, `activityState`) в запросе и в `Environment` для
   каждого элемента ротации. Оговорка: это отсутствие символов, а не
   доказательство невозможности — опрос мог бы идти через сам
   `WallpaperExtensionKit`.
2. **В расширении нет кода работы с кадром.** Оно не может ни остановить
   декодер, ни снять стоп-кадр, ни показать его: ни одного из нужных для
   этого API в нём нет. Поэтому пауза и возобновление выполняются внутри
   `VideoWallpaper` в `WallpaperExtensionKit`. Как именно — из этих
   данных не следует.

## 3. Хост: кто вызывает расширение

Из launchd-описаний того же среза:

| Файл | Label | Program | MachServices |
| --- | --- | --- | --- |
| `LaunchAgents/com.apple.wallpaper.plist` | `com.apple.wallpaper.agent` | `/System/Library/CoreServices/WallpaperAgent.app/Contents/MacOS/WallpaperAgent` | `com.apple.wallpaper`, `.public`, `.CacheDelete`, `.debug.service`, делегат уведомлений |
| `LaunchDaemons/com.apple.wallpaper.export.plist` | `com.apple.wallpaper.export` | `/usr/libexec/wallpaperexportd` | `com.apple.wallpaper.export` |

Агент стартует как `Aqua`-сессионный (`LimitLoadToSessionType = Aqua`), с
`KeepAlive.AfterInitialDemand` и `POSIXSpawnType = App`. То есть обои живут в
отдельном процессе пользовательской сессии, а не в приложении и не в
WindowServer-расширении; что расширение исполняется как XPC-гость именно
этого агента — вывод из extension point и роли агента, запуск не наблюдался.

**Обновление 3 декабря 2026.** Сам агент, панель Settings и
`wallpaperexportd` разобраны отдельно в `WALLPAPER-LIFECYCLE.md`. Бинарников
`WallpaperExtensionKit`, `Wallpaper`, `WallpaperTypes` и
`WallpaperFoundation` в системном томе нет: в их framework-каталогах лежит
только `Info.plist` (`313.1.14.401`), а реализация, судя по расположению
системных фреймворков, — в dyld shared cache, которого в этом томе тоже нет.
Поэтому
известны имена API, которые агент вызывает (`acquire(request:host:)`,
`update(request:)`, `invalidate()`, `snapshot() -> WallpaperSnapshot(surface:)`,
`layer: CALayer`), но не их реализация и не порядок вызовов.

### 3.1 Что из агента нужно для этой границы

Подробный разбор — `WALLPAPER-LIFECYCLE.md` §4–8; здесь только то, без чего не
читается граница «расширение / агент». Всё — классы и строки логов
`WallpaperAgent` (`313.1.14.401`), исполнение не снималось.

- Режимы `default`, `locked`, `idle` разрешает агент
  (`GlobalPresentationModeResolver`, `displayAssertionsToPresentationModes`) и
  рассылает через `PresentationModeObserver`; расширение получает их
  параметрами запроса, а не спрашивает систему.
- Обновление — diff по полям: `needsWallpaperUpdate: …` и
  `Updating shared wallpaper for properties only change`.
- Смена содержимого не снимает старое сразу: `SharedWallpaper` +
  `SharedWallpaperRemovalScheduler` + `Marking shared wallpaper … as inactive.
  Will be purged in next resolution.` На время перехода в агенте живут два
  объекта обоев; что это две поверхности, из строк не следует.
- Слой расширения агент подставляет себе через `LayerMultiplexer` /
  `LayerObserver(s)` / `updateLayers(displayAssertions:debugOverlays:)`.
  Сосуществование старого и нового слоёв — вывод по именам классов, не
  наблюдение.
- Пересчёт desktop effects на время анимации выключается и включается по
  таймеру: `DesktopEffectsCalculationUpdater` →
  `_SLSTransactionSetDesktopEffectsCalculationIsEnabled` (entitlement
  `com.apple.private.skylight.desktop-effects`),
  `Scheduling timer to defer enabling desktop effects calculations until
  animations complete.`
- Заставка — отдельная ветка агента (`ScreenSaverWallpaper`,
  `WallpaperScreenSaverWindow`), а не тот же объект, что на рабочем столе.

Чего это не даёт: длительности и кривой перехода, того, делает ли crossfade
агент или фреймворк и идёт ли он между слоями или между поверхностями.
`CABasicAnimation`, `animationWithKeyPath:`, `setDuration:` и
`LegacyDesktopPictureConfiguration(changeDuration:…)` показывают только, что
Core Animation у агента используется.

## 4. Dynamic desktop: что реально в манифесте

`entries.json`: `version 2`, `initialAssetCount 4`, 164 ассета, 6 категорий.

Категория `dynamic-aerials` (`AerialCategoryDynamic`) содержит ровно четыре
записи — по одной на комбинацию:

| shotID | `variant.appearance` | `variant.orientation` | Файл | `videoGravity` |
| --- | --- | --- | --- | --- |
| `GG_LM_H` | light | landscape | `GG_LM_H_v063_240fps-TSA.mov` | resize |
| `GG_LM_V` | light | portrait | `GG_LM_V_v016_40fps-TSA.mov` | resize |
| `GG_DM_H` | dark | landscape | `GG_DM_H_v062_240fps-TSA.mov` | resize |
| `GG_DM_V` | dark | portrait | `GG_DM_V_v016_240fps-TSA.mov` | resize |

Подкатегория `17647EAB-…` (`AerialSubcategoryDescriptionGoldenGateGraphical`)
имеет `combineVariants: true`; все четыре ассета ссылаются на неё,
`includeInShuffle: false`, `showInTopLevel: true`, `preferredOrder` 0/2/3/4.
`url-*` ключ во всём файле один — `url-4K-SDR-240FPS`.

Что из этого следует, а что нет:

- У этих четырёх ассетов **единственные** оси варианта — `appearance` и
  `orientation`. Ни `solar`, ни `altitude`/`azimuth`, ни ключа
  `selectableVariantDimensions` в bundled-файле нет (0 вхождений). Другие
  160 ассетов поля `variant` не имеют вовсе.
- `variant` есть только у 4 ассетов, `videoGravity` — тоже только у 4;
  строки бинарника `Unsupported appearance value: %s` и `Unsupported
  orientation value: %s` показывают, что эти два значения разбираются и
  проверяются.
- **Чего данные не доказывают:** что Aerial вообще не выбирает сцену по
  времени суток. `GG_A_SUNSET/DAY/EVENING/NIGHT` — четыре независимых
  ассета с разными `id`, разными `localizedNameKey` и `preferredOrder`
  0/14/21/39; никакой связи между ними в манифесте нет, и является ли их
  выбор ручным или вычисляемым — из файла не видно.

Про `solar` точнее: в bundled-манифесте 27.2 таких полей нет, **но формат их
поддерживает** — в бинарнике расширения есть coding-keys `solar`, `altitude`,
`azimuth`, `appearance`, `orientation`, `selectableVariantDimensions` и тип
`Video.SolarPosition(altitude:azimuth:)`. То есть парсер готов принять
солнечную ось, а данные её не задают. Скачиваемый манифест не наблюдался и
может отличаться от bundled.

Отдельно про `group`: он есть у 44 ассетов и содержит значения вида `21J-1`,
`19J-1`, `19K-1`. В каждой такой группе лежат разные сцены из разных
подкатегорий (Golden Gate, Sequoia, Iceland и др.), поэтому это похоже на
партию поставки/релиза, а не на смысловой набор «время суток». Утверждать
это уверенно нельзя: семантика ключа в этих данных не описана.

Числа, которые обычно объясняют плавность, здесь тоже видны, но их роль
ограничена: файлы объявлены как 4K SDR 240 fps (портретный light-вариант —
40 fps), `videoGravity = resize`, `initialAssetCount = 4`. Что именно считает
это поле — не установлено: правдоподобно, что число предустановленных
ассетов (и тогда остальные 160 из 164 докачиваются), но это гипотеза по
имени и значению, а не проверенное поведение.
240 fps источника — факт манифеста; как именно хост использует эти кадры для
переходов, из манифеста не следует.

## 5. Смена клипов: что известно и что нет

Механика ротации видна по контракту `ShuffleWallpaper`:

- `items` — набор элементов (по `ShuffleItemLoader` и `Video`), из которых
  строится очередь;
- `trigger` — `.onContentEnd` (смена на границе клипа) или
  `.afterDuration(Duration)` (по таймеру);
- `RandomItemShuffler` — случайный порядок;
- `shouldPersistAndRestoreOrder` — порядок сохраняется и восстанавливается
  между запусками;
- `loader: ShuffleItemLoader` с `load(for:allowsNetworkAccess:)`, то есть
  элемент может быть локальным или сетевым, и это решается отдельно;
- `make` — замыкание, создающее обои на каждый элемент, получая
  `Environment` с `destination`/`presentationMode`/`activityState`.

Что здесь действительно подтверждается: триггер смены задаётся вызывающим
кодом и допускает два варианта — `.onContentEnd` или `.afterDuration`, то
есть смена может быть привязана к границе клипа **или** к таймеру; какой из
них передаёт Aerial, из символов не видно (в бинарнике есть только имена
обоих case'ов в метаданных). И следующий элемент
может быть уже локальным — у расширения есть полноценный слой загрузки и
кэша: `DownloadHandler` (`download`, `pause`, `resume`, `cancel`, `remove`,
`isChoiceDownloaded`), `DownloadConditionsMonitor.shared`
(`isNetworkReachable`, `allowsBackgroundDownloads`), `progressCache`,
`resumeDataCache`, `CacheDeleteManager`, `manifestVideoStorageURL`,
`ActiveAerialWallpaperRegistry`/`WeakVideoWallpaper` и строка
`Re-downloading ... in-use video(s) whose URL changed`, которая означает, что
занятые сейчас файлы не удаляются и не подменяются вслепую.

**Чего в этом срезе нет:** реализации перехода — ни `crossfade`, ни
`dissolve`, ни `CAMediaTimingFunction` в бинарнике расширения нет. Поэтому
алгоритм вида «второй клип проявляется поверх первого за N мс» не выводится;
подтверждаются только очередь, два триггера, локальность следующего файла и
240 fps источника. Как долго длится смена и что видно на экране — не
установлено: «плавность» здесь описание результата, а не найденного
механизма.

## 6. Старт заставки и «стоп-кадр в фоне»

Что подтверждается:

- `WallpaperDestination` — отдельный тип, и в бинарнике присутствуют
  сигнатуры с парой `desktop`/`screenSaver` (mangled-фрагменты
  `7desktop_AA11screenSavert…`). То есть desktop и screen saver — два
  назначения одного и того же механизма обоев, а не два разных расширения.
- `WallpaperCreationRequest.presentationMode`, `.activityState`,
  `.destination`, `.isPreview` и `ShuffleWallpaper.Environment` с теми же
  полями — единственный найденный канал, по которому расширение узнаёт о
  смене режима. Подписок на `com.apple.screenIsLocked`, питание дисплея или
  idle-таймер в импортах расширения нет (нет `NSNotificationCenter`,
  `CGDisplay*`/`CGS*`, `IOPM*`, `Timer`, `DispatchSource`); это отсутствие
  символов, а не доказательство невозможности.
- `Info.plist` расширения объявляет только `EXExtensionPointIdentifier =
  com.apple.wallpaper`. Отдельной декларации «screensaver» в нём нет.
- Каталог `/Library/Application Support/com.apple.idleassetsd/` и
  `TVIdleScreenStrings.bundle` в строках — это пути данных/локализации
  tvOS-наследия, а не код запуска заставки.

**Что дал разбор агента.** Заставка в нём — отдельная ветка: тип
`ScreenSaverWallpaper` (`WallpaperCore/ScreenSaverWallpaper.swift`) с логами
`starting animation`/`stopping animation`, провайдер
`ScreenSaverWallpaperProvider(Discovery)`, окно `WallpaperScreenSaverWindow`
поверх легаси `ScreenSaverWindow` (`ScreenSaver.framework`) и хостинг старых
`.saver` (`ScreenSaverModules`, `loadModule:frame:isPreview:`,
`/System/Library/Screen Savers/`). Общий выбор на два режима виден в
`useAsDesktopWallpaperAndIdleWallpaper` и в отказе `Deny using system screen
saver as both wallpaper and screen saver for '%s'`. Что это тот же движок
обоев в другом окне — вывод из типа провайдера и общего `WallpaperContentSettings`,
а не из наблюдения; подробно — `WALLPAPER-LIFECYCLE.md` §6.

Чего по-прежнему нет: ни `loginwindow`, ни `WindowServer`, ни реализации
`WallpaperExtensionKit` (`snapshot` в API есть — и в `WallpaperProxy`, и в
`snapshotAllSpaces`). Строк, описывающих «остановить анимацию рабочего стола →
снять стоп-кадр → скрыть окна → запустить заставку», в агенте не найдено:
`starting animation` относится к запуску анимации объекта заставки, а не к
предшествующей заморозке стола. Поэтому составная последовательность
**не выводится**; отрисовка окна блокировки, снимок для Mission Control и
момент подмены поверхности из этих данных не видны.

Отдельно: `AerialActivityScheduler`, `NSBackgroundActivityScheduler`,
идентификаторы `com.apple.wallpaper.aerialactivity.update` и
`com.apple.wallpaper.aerials.background-activity`, а также
`XPC_ACTIVITY_REQUIRE_NETWORK_CONNECTIVITY` /
`_REQUIRE_INEXPENSIVE_NETWORK_CONNECTIVITY` — по именам это фоновая
активность обновления манифеста; в запуске заставки или переходе они не
наблюдались, и их участие там не установлено.

## 7. Что нужно снять, чтобы закрыть оставшиеся вопросы

Перечислено по убыванию ценности; все пункты требуют живой macOS 27.2 и не
выполнялись.

| Вопрос | Что даст ответ |
| --- | --- |
| Реализация перехода между клипами | Дизассемблирование `WallpaperExtensionKit`/`VideoWallpaper` (отсутствует в системном томе: dyld shared cache не входит в него) либо покадровая запись экрана на границе двух Aerial с таймстампами |
| Какие XPC-вызовы и в каком порядке шлёт агент | Имена API уже есть (`acquire`/`update`/`invalidate`/`snapshot`/`provideSettingsViewModels`); нужна трасса XPC «агент ↔ расширение» |
| Что приходит в `presentationMode`/`activityState` при блокировке и старте заставки | Логирование значений в точке входа `make(request:host:)` на живой системе |
| Кто вызывает `snapshot` и что делает с `IOSurface`/`CGImage` | Хук в API есть; нужна трасса вызовов агента и потребителя снимка (Mission Control, экспорт) |
| Откуда берётся «стоп-кадр» рабочего стола | Порядок вызовов в `WallpaperAgent` + наблюдение за поверхностями; из расширения это не видно |

## 8. Что из этого следует для сторонних реализаций

Расширение — тонкий слой: манифест, выбор варианта, кэш, ротация. Если
повторять механизм, то воспроизводимы именно эти части (список `Video` с
`systemAppearance`/`orientation`/`gravity`, триггер смены
`onContentEnd`/`afterDuration`, персистентный порядок, предзагрузка
следующего файла, защита занятых файлов от удаления).

Граница: список файлов и его обновление — расширение; слой, режимы,
удержание старого экземпляра и desktop effects — агент; воспроизведение и
переход — предположительно `WallpaperExtensionKit`, потому что в расширении
нет ни одного API работы с кадром. Момент заморозки и handoff в заставку не
установлен ни для одного из трёх, поэтому любое утверждение о «точной формуле
плавности» без дизассемблирования агента и фреймворка остаётся гипотезой.
