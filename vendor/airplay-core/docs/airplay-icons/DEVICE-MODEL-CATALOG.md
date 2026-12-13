# Каталог иконок по моделям и сочетаниям

Для каждой строки сохранены исходные значения `model` и `at`; показаны системные изображения, а не уменьшенные иллюстрации интерфейса. Символы модельного реестра — возможный результат разрешения модели, а не подтверждение идентичности отображаемому изображению при любых настройках. Приоритеты выбора и ограничения описаны в [разборе](SELECTION-AND-COVERAGE.md).

**Уровень данных:** «тип маршрута» — ветвь iOS 27.2; «реестр iOS» — имя модели или её родителя в iOS; «реестр macOS» — соответствие на macOS, применимость к iOS не подтверждена; «не установлено» — пока не найдено надёжное соответствие. Состояние группы, модель и другие поля могут менять результат.

`at` числовой; `нет` означает отсутствие поля в соответствующей записи.

## Телевизоры и приставки

| Системный символ | `model` | `at` | Статус и условия |
|---|---|---:|---|
| ![tv](picker-symbols/tv.svg-ad808daa5aaa9945.png) `tv` | `AppleTV3,2` | 1 | Тип маршрута iOS; при отсутствии более приоритетных условий. |
| ![tv.and.mediabox](picker-symbols/tv.and.mediabox.svg-c463a61084d9dee6.png) `tv.and.mediabox` | `AppleTV3,2` | 2 | Тип маршрута iOS; при отсутствии более приоритетных условий. |
| ![mediastick](picker-symbols/mediastick.svg-8e133011f8b8461e.png) `mediastick` | `AppleTV3,2` | 3 | Тип маршрута iOS; при отсутствии более приоритетных условий. |
| ![appletv.fill](picker-symbols/appletv.fill.svg-3c18f427e41294d9.png) `appletv.fill` | `AppleTV3,2` | нет | Префикс даёт класс Apple TV в iOS; `appletv` указан для этого класса в реестре macOS. Конечный символ iOS не подтверждён. |

## Колонки

| Системный символ | `model` | `at` | Статус и условия |
|---|---|---:|---|
| ![homepod.fill](picker-symbols/homepod.fill.svg-ea4e9f584b516253.png) `homepod.fill` | `AudioAccessory1,1` | нет | Префикс даёт класс HomePod в iOS; `homepod` указан для этого класса в реестре macOS. Конечный символ iOS не подтверждён. |
| ![homepodmini.fill](picker-symbols/homepod.mini.fill.svg-3c13b8d3851f3e54.png) `homepodmini.fill` | `AudioAccessory5,1` | нет | Реестр iOS; конечный вариант и условия отображения требуют проверки. |
| ![beats.pill.fill](picker-symbols/beats.pill.fill.svg-f26e12bd61fd06a0.png) `beats.pill.fill` | `Device1,8218` | 4 | Реестр iOS; конечный вариант и условия отображения требуют проверки. |

## Наушники

| Системный символ | `model` | `at` | Статус и условия |
|---|---|---:|---|
| ![airpods](picker-symbols/airpods.svg-0404bb83aece4801.png) `airpods` | `AirPods1,1` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |
| ![airpods.pro.gen1](picker-symbols/airpods.pro.gen1.svg-144d590632955aac.png) `airpods.pro.gen1` | `AirPodsPro1,1` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |
| ![airpodsmax](picker-symbols/airpods.max.svg-6529a32ecbb21745.png) `airpodsmax` | `AirPodsMax1,1` | 5 | Реестр macOS; результат пикера iOS не подтверждён. |
| ![beats.fit.pro](picker-symbols/beats.fitpro.svg-180a430640468a75.png) `beats.fit.pro` | `BeatsFitPro1,1` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |
| ![beats.headphones](picker-symbols/beats.headphones.svg-851fa7f8b8e7d54b.png) `beats.headphones` | `BeatsSolo3,1` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |
| ![beats.studiobuds](picker-symbols/beats.studiobuds.svg-f785908e7c382943.png) `beats.studiobuds` | `BeatsStudioBuds1,1` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |
| ![beats.earphones](picker-symbols/beats.earphones.svg-bb935f0a09ff3497.png) `beats.earphones` | `BeatsX1,1` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |
| ![beats.powerbeats3](picker-symbols/beats.powerbeats3.svg-786fd17db0c14745.png) `beats.powerbeats3` | `PowerBeats3,1` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |
| ![beats.powerbeats](picker-symbols/beats.powerbeats.svg-6a5df52359a12b5b.png) `beats.powerbeats` | `PowerBeats4,1` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |

## iPhone и телефон

| Системный символ | `model` | `at` | Статус и условия |
|---|---|---:|---|
| — | `OLED55C4RLA.DRUQLJP` | 5 | Не установлено; нужен разбор разрешения модели. |
| ![iphone.gen1](picker-symbols/iphone.gen1.svg-e2f9e48573e4e922.png) `iphone.gen1` | `iPhone1,2` | 4 | Реестр iOS; конечный вариант и условия отображения требуют проверки. |
| ![iphone.gen2](picker-symbols/iphone.gen2.svg-96898d191963f48b.png) `iphone.gen2` | `iPhone10,6` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |
| ![iphone.gen3](picker-symbols/iphone.gen3.svg-632dce284d65ad05.png) `iphone.gen3` | `iPhone15,2` | 4 | Реестр iOS; конечный вариант и условия отображения требуют проверки. |

## iPad и iPod

| Системный символ | `model` | `at` | Статус и условия |
|---|---|---:|---|
| ![ipad.homebutton](picker-symbols/ipad.gen1.svg-061ba54a53fadc3d.png) `ipad.homebutton` | `iPad1,1` | 4 | Реестр iOS; конечный вариант и условия отображения требуют проверки. |
| — | `iPad13,1` | 4 | Не установлено; нужен разбор разрешения модели. |
| ![ipodtouch](picker-symbols/ipod.touch.svg-81cd598890f6f983.png) `ipodtouch` | `iPod2,1` | 4 | Реестр iOS; конечный вариант и условия отображения требуют проверки. |

## Ноутбуки и моноблоки

| Системный символ | `model` | `at` | Статус и условия |
|---|---|---:|---|
| ![macbook.gen2](picker-symbols/macbook.gen2.svg-e6b445141bfaccc9.png) `macbook.gen2` | `MacBookPro18,3` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |
| — | `MacBook10,1` | 4 | Не установлено; нужен разбор разрешения модели. |
| ![desktopcomputer](picker-symbols/desktopcomputer.svg-d9ae5e87360fe2e5.png) `desktopcomputer` | `iMacPro1,1` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |

## Настольные компьютеры

| Системный символ | `model` | `at` | Статус и условия |
|---|---|---:|---|
| ![macstudio.fill](picker-symbols/macstudio.fill.svg-6908b3a2b14c0bed.png) `macstudio.fill` | `Mac13,1` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |
| ![macmini.gen2.fill](picker-symbols/macmini.gen2.fill.svg-0a80b4498f499916.png) `macmini.gen2.fill` | `Mac14,3` | 4 | Визуальный кандидат; точное соответствие модели не подтверждено. |
| ![macmini.gen3.fill](picker-symbols/macmini.gen3.fill.svg-4dabf57e44206281.png) `macmini.gen3.fill` | `Mac16,10`, `Mac16,11` | 4 | Реестр iOS; конечный вариант и условия отображения требуют проверки. |
| ![macpro.gen2](picker-symbols/macpro.gen2.svg-0bccc4c95874c153.png) `macpro.gen2` | `MacPro6,1` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |
| ![macpro.gen3](picker-symbols/macpro.gen3.svg-84e25dec6db6f853.png) `macpro.gen3`<br>![macpro.gen3.server](picker-symbols/macpro.gen3.server.svg-8c140b2f50975bd8.png) `macpro.gen3.server` | `MacPro7,1` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |
| ![macpro.gen1](picker-symbols/macpro.gen1.svg-c6bae73b5a10e056.png) `macpro.gen1` | `ADP2,1` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |

## AirPort

| Системный символ | `model` | `at` | Статус и условия |
|---|---|---:|---|
| ![airport.express](picker-symbols/airport.express.svg-375711b673328b6f.png) `airport.express` | `AirPort4,102` | 4 | Реестр macOS; результат пикера iOS не подтверждён. |
| — | `AirPort10,115` | 4 | Не установлено; нужен разбор разрешения модели. |

## Часы и гарнитуры

| Системный символ | `model` | `at` | Статус и условия |
|---|---|---:|---|
| ![applewatch](picker-symbols/applewatch.svg-52ff99654f9a7f90.png) `applewatch` | `Watch1,1` | 4 | Реестр iOS; конечный вариант и условия отображения требуют проверки. |
| — | `OLED55C4RLA.DRUQLJP` | 6 | Не установлено; нужен разбор разрешения модели. |
| ![visionpro](picker-symbols/vision.pro.svg-ff0708d94929f260.png) `visionpro` | `RealityDevice14,1` | 4 | Реестр iOS; конечный вариант и условия отображения требуют проверки. |

## Сочетания устройств

Ниже — системные символы для известных сочетаний. Более ранние ветви могут иметь приоритет; наличие двух устройств не означает автоматическое создание группы.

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

Подробный порядок проверок приведён в [разборе](SELECTION-AND-COVERAGE.md).
