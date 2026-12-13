# Каталог иконок AirPlay

**[Единый список моделей, иконок и групп с полями и уровнем подтверждения](UNIFIED-PICKER-CATALOG.md)** — основная таблица для выбора профиля.

Основной каталог описывает системные символы выбора маршрута iOS 27.2: 29 имён, непосредственно возвращаемых обработчиком отдельных устройств и групп. Для каждого показан исходный растровый вариант; ещё два размера находятся в [папке символов](picker-symbols/). Отдельно приведены известные соответствия моделей. Этот список не исчерпывает динамические и фотореалистичные изображения.

Отдельная [таблица всех моделей из прежнего списка](DEVICE-MODEL-CATALOG.md) связывает каждую строку с найденными системными изображениями и уровнем подтверждения.

Правила ниже имеют приоритет над [архивом прежних наблюдений](LEGACY-OBSERVATIONS.md), где могли быть ошибки. Различайте объявленную модель, внутренний тип устройства и конечный символ: модель и состав группы могут изменить результат. Значок не доказывает совместимость AirPlay.

## Поле `at` для одного маршрута

| TXT `at` | Системная классификация | Основная ветвь значка |
|---:|---|---|
| 1 | Телевизор стороннего производителя | `tv` |
| 2 | Приставка стороннего производителя | `tv.and.mediabox` |
| 3 | ТВ-стик стороннего производителя | `mediastick` |
| 4 | Mac | Символ модели, иначе `macbook` |
| 5 | Устройство iOS | Символ модели или категории устройства |
| 6 | Устройство visionOS | Символ модели, иначе `vision.pro.fill` |
| 7 | Домашний аксессуар | Символ модели и состава группы |

Если `at` отсутствует или не распознан, учитываются префиксы `model`, затем биты `features` 26, 51 и 49. Приоритеты и исключения приведены в [разборе выбора](SELECTION-AND-COVERAGE.md).

## Группы и приоритет

Вначале для одиночного устройства проверяются символы модели и продукта. Для групп раньше общих категорий обрабатываются специальные составы домашних аксессуаров, затем обозначения группы колонок и телевизора с колонкой. Далее проверяются сочетания HomePod/Hi-Fi/Apple TV и только после них — отдельные категории. Пикер использует готовые символы сочетаний, а не произвольное наложение значков.

| Состав | Системный символ | Изображение |
|---|---|---|
| Группа колонок | `hifispeaker.2` | ![hifispeaker.2](picker-symbols/hifispeaker.2.svg-0eb039ddd9c1301d.png) |
| Телевизор с колонкой | `tv.and.hifispeaker.fill` | ![tv.and.hifispeaker.fill](picker-symbols/tv.and.hifispeaker.fill.svg-fc54101ed72ae8d2.png) |
| Apple TV + Hi-Fi | `hifispeaker.and.appletv.fill` | ![hifispeaker.and.appletv.fill](picker-symbols/hifispeaker.and.appletv.fill.svg-3c1a2be23153dbf5.png) |
| HomePod + Hi-Fi | `hifispeaker.and.homepod.fill` | ![hifispeaker.and.homepod.fill](picker-symbols/hifispeaker.and.homepod.fill.svg-c81ef33b9e42482d.png) |
| HomePod mini + Hi-Fi | `hifispeaker.and.homepodmini.fill` | ![hifispeaker.and.homepodmini.fill](picker-symbols/hifispeaker.and.homepod.mini.fill.svg-cd7c500592d73cea.png) |
| Две или более Hi-Fi колонок | `hifispeaker.2.fill` | ![hifispeaker.2.fill](picker-symbols/hifispeaker.2.fill.svg-07a528b6b0169870.png) |
| Одна Hi-Fi колонка | `hifispeaker.fill` | ![hifispeaker.fill](picker-symbols/hifispeaker.fill.svg-e4068b3476a964b6.png) |
| Более одной пары наушников | `person.2.fill` | ![person.2.fill](picker-symbols/person.2.fill.svg-207c92f8642d8330.png) |

Для HomePod и домашних аксессуаров существуют дополнительные ветви с разрешением типа и варианта; не все их конечные имена и условия уже расшифрованы.

В этих ветвях системные графические варианты используют маски `0x2` (`fill`), `0x400000` (`homepod`), `0x800000` (`homepodmini`) и `0x1000000` (`appletv`). Например, Apple TV + HomePod запрашивает тип Apple TV с вариантом `homepod` и заполнением. Эти маски относятся к выбору изображения и не передаются в TXT как `at` или `features`.

## Системные символы маршрутов и групп

Ниже — имена, которые возвращает механизм выбора символов iOS 27.2. Указано основное условие ветви; ранние проверки и состав всей группы могут иметь приоритет. Эти изображения не подтверждают возможность соединения или совместимость конкретной модели. Для каждого доступного имени сохранены три растровых варианта масштаба 3.

| Имя символа | Основное условие | Оригинальный растровый вариант |
|---|---|---|
| `hifispeaker.2` | Обнаружена группа колонок (`speakerGroupCount > 0`). | ![hifispeaker.2](picker-symbols/hifispeaker.2.svg-0eb039ddd9c1301d.png) |
| `tv.and.hifispeaker.fill` | Телевизор с колонкой (`tvAndSpeakerCount > 0`). | ![tv.and.hifispeaker.fill](picker-symbols/tv.and.hifispeaker.fill.svg-fc54101ed72ae8d2.png) |
| `hifispeaker.and.appletv.fill` | Apple TV и Hi-Fi колонка. | ![hifispeaker.and.appletv.fill](picker-symbols/hifispeaker.and.appletv.fill.svg-3c1a2be23153dbf5.png) |
| `hifispeaker.and.homepod.fill` | HomePod и Hi-Fi колонка. | ![hifispeaker.and.homepod.fill](picker-symbols/hifispeaker.and.homepod.fill.svg-c81ef33b9e42482d.png) |
| `hifispeaker.and.homepodmini.fill` | HomePod mini и Hi-Fi колонка. | ![hifispeaker.and.homepodmini.fill](picker-symbols/hifispeaker.and.homepod.mini.fill.svg-cd7c500592d73cea.png) |
| `hifispeaker.2.fill` | Две или более Hi-Fi колонок. | ![hifispeaker.2.fill](picker-symbols/hifispeaker.2.fill.svg-07a528b6b0169870.png) |
| `hifispeaker.fill` | Одна или более Hi-Fi колонок. | ![hifispeaker.fill](picker-symbols/hifispeaker.fill.svg-e4068b3476a964b6.png) |
| `tv.and.mediabox` | Приставка (`setTopCount > 0`, в частности тип `at=2`). | ![tv.and.mediabox](picker-symbols/tv.and.mediabox.svg-c463a61084d9dee6.png) |
| `mediastick` | TV stick (`tvStickCount > 0`, в частности `at=3`). | ![mediastick](picker-symbols/mediastick.svg-8e133011f8b8461e.png) |
| `tv` | Телевизор (`tvCount > 0`, в частности `at=1`). | ![tv](picker-symbols/tv.svg-ad808daa5aaa9945.png) |
| `macbook` | Mac без разрешённого индивидуального символа. | ![macbook](picker-symbols/macbook.svg-9268a062b8f1048e.png) |
| `person.2.fill` | Более одной пары наушников. | ![person.2.fill](picker-symbols/person.2.fill.svg-207c92f8642d8330.png) |
| `headphones` | Наушники. | ![headphones](picker-symbols/headphones.svg-0450766f19f8383e.png) |
| `speaker.bluetooth.fill` | Bluetooth-колонка. | ![speaker.bluetooth.fill](picker-symbols/speaker.bluetooth.fill.svg-c89478df0ee838c0.png) |
| `carplay` | CarPlay. | ![carplay](picker-symbols/carplay.svg-65c9037f26baea2c.png) |
| `car.fill` | Автомобиль. | ![car.fill](picker-symbols/car.fill.svg-78d4b219b5af997b.png) |
| `beatslogo` | Устаревший тип Beats; актуальное имя ресурса `beats.logo`. | ![beatslogo](picker-symbols/beats.logo.svg-e5cbc9dfc41e5717.png) |
| `vision.pro.fill` | Vision без разрешённого индивидуального символа. | ![vision.pro.fill](picker-symbols/vision.pro.fill.svg-8c0028c19f9c9c2f.png) |
| `display` | Дисплей. | ![display](picker-symbols/display.svg-557c1621055eff4d.png) |
| `hearingdevice.ear` | Слуховой аппарат. | ![hearingdevice.ear](picker-symbols/hearingdevice.ear.svg-5840266434bbea54.png) |
| `earpods` | EarPods. | ![earpods](picker-symbols/earpods.svg-ac2965c4feb8162d.png) |
| `smartphone` | Телефон. | ![smartphone](picker-symbols/smartphone.svg-4ec170f10f20ee15.png) |
| `ipad` | Планшет. | ![ipad](picker-symbols/ipad.svg-4be2b9e9690495b0.png) |
| `watchface.applewatch.case` | Носимое устройство. | ![watchface.applewatch.case](picker-symbols/watchface.applewatch.case.svg-1abf180b867c79a6.png) |
| `desktopcomputer` | Настольный компьютер. | ![desktopcomputer](picker-symbols/desktopcomputer.svg-d9ae5e87360fe2e5.png) |
| `laptopcomputer` | Ноутбук. | ![laptopcomputer](picker-symbols/laptopcomputer.svg-0c927120a7cdab49.png) |
| `gamecontroller.fill` | Игровая консоль. | ![gamecontroller.fill](picker-symbols/gamecontroller.fill.svg-0ae1584f5f88ad06.png) |
| `globe.fill` | Веб-маршрут. | ![globe.fill](picker-symbols/globe.fill.svg-f6657c29e1f84c8d.png) |
| `speaker.wave.2.fill` | Запасной символ, когда конкретное имя не получено. | ![speaker.wave.2.fill](picker-symbols/speaker.wave.2.fill.svg-90ecef7bfa3f0e03.png) |

Управление через `model`, `at` и `features`, порядок проверок и границы подтверждения описаны в [разборе выбора](SELECTION-AND-COVERAGE.md).

## Символы модельного реестра

Ниже — символы, указанные для моделей в системном реестре iOS 27.2 или у их родительского типа. Для маршрута `at=4` ветвь Mac передаёт `modelID` в разрешение символа одиночного устройства. Файлы ниже — системные растровые варианты соответствующих имён. Таблица **не утверждает**, что именно этот вариант всегда показан: разрешение может учитывать варианты символа, состав маршрута и путь фотореалистичного изображения.

| `model` | Имя в реестре → актуальное имя | Системный вариант |
|---|---|---|
| `AudioAccessory5,1` | `homepodmini` → `homepod.mini` | [PNG](picker-symbols/homepod.mini.fill.svg-3c13b8d3851f3e54.png) |
| `Device1,8218` | `beats.pill.fill` | [PNG](picker-symbols/beats.pill.fill.svg-f26e12bd61fd06a0.png) |
| `iPhone1,2` | `iphone.gen1` | [PNG](picker-symbols/iphone.gen1.svg-e2f9e48573e4e922.png) |
| `iPhone15,2` | `iphone.gen3` | [PNG](picker-symbols/iphone.gen3.svg-632dce284d65ad05.png) |
| `iPad1,1` | `ipad.homebutton` → `ipad.gen1` | [PNG](picker-symbols/ipad.gen1.svg-061ba54a53fadc3d.png) |
| `iPod2,1` | `ipodtouch` → `ipod.touch` | [PNG](picker-symbols/ipod.touch.svg-81cd598890f6f983.png) |
| `Mac16,10`, `Mac16,11` | `macmini.gen3.fill` | [PNG](picker-symbols/macmini.gen3.fill.svg-4dabf57e44206281.png) |
| `Watch1,1` | `applewatch` | [PNG](picker-symbols/applewatch.svg-52ff99654f9a7f90.png) |
| `RealityDevice14,1` | `visionpro` → `vision.pro` | [PNG](picker-symbols/vision.pro.svg-ff0708d94929f260.png) |

В каталоге `picker-symbols` для каждого имени сохранены три варианта масштаба 3. Для остальных моделей из каталога прямое соответствие имени пока не установлено: отсутствие строки в таблице не означает отсутствие символа.
