# Маршрутизация, очередь HomePod и стереопары

Срез: iOS 27.2 и HomePod mini audioOS 27.2. **Достоверная информация** в этом документе ограничена указанными связями и наличием интерфейсов. Названия методов сами по себе не определяют формат сетевых сообщений и не доказывают, что вызываются в каждом сценарии.

## Кнопка в карточке воспроизведения

Обработчик `MRUNowPlayingViewController.didSelectRoutingButton:` передаёт управление `presentRoutingControlsFromSourceView:`. У контроллера есть отдельный `createRoutingViewController`; `MRURoutingViewController` получает события выбора строк, изменений доступных и выбранных маршрутов и изменений сессии группы. В нём отдельно хранятся отображаемый endpoint, доступные маршруты, выбранные маршруты, ожидающие выбора маршруты и сгруппированные элементы.

`MRUOutputDeviceRoutingDataSource` содержит endpoint и discovery-сессии, флаги `supportsMultipleSelection`, `supportsQueueHandoff`, `detachesRoutesToGroup`, а также операции `addRouteToGroup:completion:`, `removeRouteFromGroup:completion:`, `addRoutesToGroup:completion:` и `createGroupFromOutputDevices:queue:completion:`. Наличие отдельных pending/optimistic и подтверждённых состояний означает, что интерфейс может обновляться до окончательного результата операции; точные условия требуют дополнительной проверки.

Это не доказывает, что нажатие само запускает аудиопоток: оно открывает управление маршрутами; выбор, изменение топологии и фактический транспорт — отдельные действия. Наличие кнопки и её условия видимости по этим интерфейсам не восстановлены.

### Добавление выбранных маршрутов

В `addRoutesToGroup:completion:` сначала вызывается `outputDevicesForRoutes:`. При положительном результате `_shouldAddPredictedDeviceToOuputDevices:` в список дополнительно включается `predictedDevice`. Затем проверяется `supportsQueueHandoff`: если он включён, выбирается `migrateToOrAddOutputDevices:initiator:withReplyQueue:completion:`. Если выключен, дополнительно проверяется `activeActivityExistsForBundle:` для приложения, показывающего карточку: при положительном результате выбирается та же операция, иначе — `addOutputDevices:initiator:withReplyQueue:completion:`. Обе операции получают `initiator`, очередь ответа и completion.

`createGroupFromOutputDevices:queue:completion:` обращается к `createEndpointWithOutputDeviceUIDs:queue:completion:`. Эти ветви относятся к управлению маршрутизацией; из них нельзя вывести формат передачи аудио, содержимое команды устройству или гарантию сохранения очереди при миграции.

### Поля описания устройства

В `DeviceInfoMessage` установлены номера protobuf-полей: `supportsSharedQueue` **14**, `sharedQueueVersion` **17**, `logicalDeviceCount` **22**, `tightlySyncedGroup` **23**, `groupUID` **26**, `groupName` **27**, повторяемый `groupedDevices` **28**, `isGroupLeader` **29**, `clusterID` **35**, `clusterLeaderID` **36**, `airPlayGroupID` **42** и `configuredClusterSize` **51**. Значения и обязательность этих полей для разных устройств и состояний не установлены.

В отдельном `AVOutputDeviceDescriptor` подтверждены `isGroupable` **9**, `isDeviceGroupable` **19**, `canRelayCommunicationChannel` **20** и `groupContainsGroupLeader` **28**. Номера относятся к разным сообщениям: например, **28** в `DeviceInfoMessage` — список устройств, а **28** в дескрипторе — булево поле. `canRelayCommunicationChannel` не следует автоматически трактовать как возможность ретрансляции аудио.

В текущей реализации проекта `device_info` выставляет `logicalDeviceCount=1`, `supportsSharedQueue=false`; `topology` выставляет `isGroupable=false` и `canRelayCommunicationChannel=false`. Это установленные значения реализации проекта, а не проверенная причина отсутствия кнопки или инструкция изменить флаги без реализации соответствующего поведения.

## Группы и маршрутизация на HomePod

В `mediaremoted` существуют:

- `MRDAVRoutingServer._prepareGroupForPlaybackWithOutputDeviceUIDs:playerPath:timeout:requestIdentifier:intentCreationDate:originatingBundleID:completion:` и `_predictGroupLeaderForOutputDeviceIDs:options:details:`;
- `MRDCreateRemoteHostedEndpointRequest.createRemoteHostedEndpointWithGroupLeaderOutputDeviceUID:withOutputDeviceUIDs:timeout:details:completion:`;
- `MRDAVOutputContextExternalDevice.modifyTopologyWithRequest:withReplyQueue:completion:` и `removeFromParentGroup:queue:completion:`;
- `MRDAVRemoteControlClusterOutputDevice._createStereoPairRepresentationFrom:`.

Эти интерфейсы различают конечную точку, идентификаторы устройств, лидера и изменение топологии. Имена не доказывают формат запроса, алгоритм выбора лидера, способ распределения аудиопакетов или наличие конкретной сетевой команды при нажатии кнопки.

Отдельные `MRDGroupSession` и `MRDGroupSessionManager` содержат лидера, участников, ожидающих участников, методы approve/deny и уведомления начала, окончания, присоединения и выхода. Нельзя считать эту модель тождественной любой AirPlay-группе или постоянной HomePod-стереопаре только по совпадению названий.

## Очередь собственного источника

`MRDNowPlayingPlayerClient` хранит `playbackQueue`, `playbackQueueCapabilities`, подписки и методы обновления очереди и отдельных элементов. `MRDNowPlayingPlaybackQueueServer` содержит `handlePlaybackQueueRequest:fromClient:`, `relayPlaybackQueueRequest:withMessage:toNowPlayingClient:backToXpcClient:completion:` и отдельный запрос обложек. `MRDNowPlayingServer` объявляет обработчики установки очереди и уведомления об изменениях, включая отдельные события состава, обложек и возможностей.

`MRDPlaybackQueue` предоставляет `createPlaybackQueueForRequest:cachingPolicy:playerPath:partiallyCachedItems:capabilities:` и `updatePlaybackQueueWithContentItems:fromRequest:`; обложки хранятся в отдельном `MRDPlaybackQueueArtworkCache`, который умеет находить подходящий размер и очищать записи. Это подтверждает раздельные запросы содержимого и изображений в данной модели; правила наполнения и размера запрашиваемого окна ещё не установлены.

Это показывает модель: плеер и его очередь представлены отдельно от клиентского интерфейса; запросы и уведомления проходят через сервер управления воспроизведением. По наличию методов нельзя заключить, что iPhone всегда владеет очередью или что HomePod всегда получает полный список разом. Форматы сообщений, обработка следующего трека, источники контента и разрешения остаются открытыми.

## Стереопара и временная группа

Apple описывает постоянную пару двух HomePod одной модели в одной комнате: создание через «Дом», назначение левого и правого каналов, их обмен и последующее разъединение. В паре только одна колонка отвечает на Siri, воспроизводит будильники и работает как громкая связь. [Инструкция Apple](https://support.apple.com/guide/homepod/set-up-a-homepod-stereo-pair-apd1ed62a52a/homepod).

Временный выбор нескольких выходов воспроизведения в AirPlay — отдельный пользовательский сценарий; Apple позволяет выбрать несколько колонок для синхронного звука. [Инструкция Apple](https://support.apple.com/en-gb/105068). Точные постоянные идентификаторы стереопары, способ сохранения настроек, выбор ведущего после отказа и сетевые поля создания и удаления пары здесь пока не установлены.

### Медиасистема и назначение каналов

В HomeKit стереопара представлена как `HMMediaSystem`: у неё есть UUID, имя, дом и массив компонентов. Каждый `HMMediaSystemComponent` содержит собственный UUID, аксессуар и `HMMediaSystemRole`. Фабрики ролей передают в `initWithRole:` значение **1 для левого** и **2 для правого**. Эти значения относятся к внутренней модели HomeKit; не следует подставлять их без проверки в аудиопакеты или другие протоколы.

`HMMediaSystemBuilderPayload` содержит UUID системы и сессии, имя и настроенное имя, а также **четыре разных идентификатора**: `leftComponentUUID`, `leftAccessoryUUID`, `rightComponentUUID`, `rightAccessoryUUID`. При кодировании компонентов используются отдельные записи для каждой стороны с UUID компонента, ключом `kAccessoryUUID` и вложенной ролью. Это показывает форму модели сообщения, но не устанавливает транспорт, буквальные значения остальных ключей и права для вызова.

Есть и другая модель ролей — `HMMediaGroupProtoMediaSystemRoles`: в её protobuf-сериализации `leftDestinationIdentifier` имеет номер поля **1**, а `rightDestinationIdentifier` — **2**; отсутствующие значения не записываются. Это идентификаторы назначений, а не доказанно те же UUID компонентов или аксессуаров из builder payload. Содержимое строк и способ доставки сообщения пока не установлены.

`HMMediaSystemBuilder` имеет создание с домом или существующей системой, проверку совместимости аксессуаров, установку компонентов и `commitWithCompletionHandler:`. При фиксации выбирается запрос добавления либо обновления медиасистемы; на стороне управления домом объявлены отдельные обработчики add/update/remove. Их наличие не устанавливает порядок всех сетевых подтверждений и не доказывает, что изменение L/R всегда реализовано одним конкретным запросом.

### Процедура создания: установленные шаги

1. `isStereoPairingSupportedForAccessories:` требует **ровно два** элемента. Для каждого проверяет `supportsMediaSystem:`, собирает UUID и, если указан, серийный номер, отклоняя повторяющиеся значения. Маски `supportedStereoPairVersions` двух устройств объединяются побитовым AND; пустое пересечение приводит к отрицательному результату. Это проверка конкретной версии системы; числовые значения самих масок и политика всех моделей остаются открытыми.
2. Для каждой стороны формируется компонент с UUID компонента, UUID аксессуара и ролью. В отдельном представлении builder payload используются ключи `HM.MediaSystemComponentUUID`, `kAccessoryUUID`, `HM.MediaSystemComponentRole`, внутри роли — `HM.MediaSystemRoleType`. Роли L/R имеют значения 1/2. Ключи и значения относятся к этому представлению и не являются готовым пакетом для отправки по сети.
3. `HMMediaSystemBuilder._commitWithCompletionHandler:` не принимает ещё один commit, пока у builder уже задана активная сессия; создаёт идентификатор сессии, формирует полезную нагрузку с `HM.MediaSystemBuilderSessionID`, `HM.MediaSystemUUID`, `HM.MediaSystemConfiguredName` и `HM.MediaSystemComponents`. Каждый компонент сериализуется; отсутствие UUID аксессуара или повтор UUID приводит к ошибке.
4. Если у builder нет существующей медиасистемы, выбирается сообщение **`HM.AddMediaSystemRequest`**, иначе **`HM.UpdateMediaSystemRequest`**. Для удаления существует отдельное имя **`HM.RemoveMediaSystemRequest`**. Эти имена обозначают сообщения системы управления домом и не являются HTTP-путями или AirPlay RTSP-командами.
5. Серверный `HMDHomeMediaSystemControllerMessageHandler` имеет маршрутизацию и локальные обработчики добавления, изменения и удаления; у обработчика дома есть операции построения медиасистемы с `leftUUID`, `leftAccessoryUUID`, `rightUUID`, `rightAccessoryUUID` и сессией builder. В `validatePayload:` отдельно проверяется заданное `configuredName`; нельзя считать этот метод полной проверкой допуска, личности устройств или безопасности.

Система также содержит операции настройки компонентов, сохранения модели, выбора аудионазначения, уведомлений и подписок. Порядок их реального выполнения, удостоверение участника дома, сетевая оболочка HMF, ошибки и транзакционные гарантии пока не восстановлены. Пересечение масок не является подтверждением, что произвольные устройства Windows можно зарегистрировать как HomePod-пару.

У серверной модели `HMDMediaSystem` есть интерфейсы `backingStore`, `backingStoreObjectsForVersion:`, `modelForMediaSystem`, настройки и назначения аудиовыхода. Контроллер `HMDStereoPairSettingsController` содержит операции подписки при добавлении медиасистемы и отписки при удалении, а также `startIfPrimaryResident`/`stopIfPrimaryResidentChange`. Это указывает на постоянную модель и управление подписками относительно основного резидента; порядок записи, репликации и реакция на отказ резидента пока не проверены.

### Как маршрут распознаётся как стереопара

В проверенном варианте `MPAVOutputDeviceRoute.isStereoPair` есть две ветви. Для кластерного маршрута берётся `logicalLeaderOutputDevice` и проверяется `clusterType == 1`. Для другого маршрута требуется больше одного устройства, после чего для каждого проверяется subtype `12`; в схеме проекта subtype 12 назван `HomePod`. Это правило классификации маршрута и его нельзя выдавать за процедуру создания постоянной пары или за проверку, что в списке ровно две колонки.

`MPAVEndpointRoute.isStereoPair` в кластерной ветви аналогично проверяет `effectiveGroupLeader.clusterType == 1`; для остальных маршрутов используется бит 3 результата `_outputDevicesComposition`. Значение этого бита для всех составов не установлено. Для визуальной модели фабрика `homePodMiniStereoPairComposition` задаёт `homePodMiniCount = 2`; само по себе это не настраивает колонки.

## Что проверять дальше

Сопоставить вызовы обработки выбора маршрута с операциями модификации endpoint и фактическими ответами. Для воспроизведения — сравнить переключение источника, запрос очереди, добавление трека, переход к следующему и восстановление после разрыва. Для стереопары — отдельно сравнить создание, смену L/R, перезагрузку одной колонки, разъединение и повторное создание; фиксировать версии и идентификаторы на обоих устройствах. Данных для полного определения полей и алгоритма пока недостаточно.
