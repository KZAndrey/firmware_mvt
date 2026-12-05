# GPIO_v2 — Detection Sensor с подтверждением сохранения

Рабочая версия и ветка: **GPIO_v2**. Только GPIO LED, nRF52840 Pro Micro DIY TCXO (`nrf52_promicro_diy_tcxo`). Не прошивка WSS/Heltec; WiFi-Gateway/GTW не обновляется.

## Зачем

Старый текстовый отчёт не содержал времени события, номера GPIO и подтверждения приёма порталом. Потеря радиопакета могла остаться незамеченной. Новая версия добавляет ограниченную повторную доставку. Это не гарантия доставки при отключённой сети и не система аварийной защиты.

## Настройка

Основной публичный канал остаётся прежним. Нужен включённый канал **gpio** (регистр имени неважен), с явным PSK 16 или 32 байта; этот же ключ на MQTT-шлюзе и в комнате. Слот канала не фиксирован. Без подходящего канала отправка отключается, перехода на публичный канал нет.
Настройки Detection Sensor по-прежнему задаются родным приложением: GPIO22, оба перехода с активным HIGH, минимум 15 секунд, периодический отчёт 900 секунд. Значения не зашиты в бинарник. GPIO22 нельзя одновременно использовать в Remote Hardware. GPIO8/24 — выходы LED, GPIO20 — вход TOUCH. Remote Hardware не изменён.

## Доставка и ограничения

- Событие передаётся через gpio на порту 10 в двоичном формате MDS2. Портал сохраняет его и только после успешного сохранения отправляет адресный MDS2 ACK.
- ACK связан с ID исходной ноды, случайной сессией загрузки, номером события и его MAC. Чужой, изменённый и старый ACK не удаляет другое событие.
- Очередь только в RAM: четыре события. Максимум три передачи каждого события; повтор через 10 минут, срок жизни 30 минут. Между любыми передачами минимум 15 секунд. При переполнении удаляется самое старое, счётчик потерь включается в новые отчёты. Перезапуск теряет очередь.
- У каждого повтора новый mesh packet ID, но прежний ID события. Портал не дублирует журнал и уведомление; повтор может получить новый ACK (не чаще раза в 15 секунд).
- Журнал: 24 часа, максимум 2000 записей на комнату. Последнее состояние хранится отдельно. Восемь предыдущих сессий сохраняются для защиты от запоздавших повторов; это ограниченная дедупликация, не вечная защита от replay.
- Время события берётся только из синхронизированных часов ноды. Если его нет, портал показывает **Event time unavailable**. Received — время приёма порталом, не время срабатывания.
- Если периодический отчёт не пришёл за два интервала плюс 10 минут, интерфейс показывает No recent reports. При неизвестном/нулевом интервале — Freshness unknown. Старый Inactive не доказывает отсутствие движения сейчас.
- Минимальный интервал штатного модуля может пропускать короткие переходы. Очередь не устраняет это ограничение.

## Безопасность и совместимость

HMAC-SHA256 (первые 16 байт) добавлен внутри существующего шифрованного канала. Любой обладатель gpio PSK входит в общую область доверия; это не PKI и не доказательство личности конкретного портала. HMAC защищает MDS2 от изменения посторонними, но не исправляет протокол Remote Hardware.
Промежуточные ноды ретранслируют пакеты без модуля Detection Sensor. MQTT-шлюзу нужны gpio и uplink/downlink, не включение самого датчика. Родное приложение может настраивать модуль, но **не отображает новые бинарные MDS2 события как штатный текстовый журнал**. Старые текстовые сообщения портал продолжает принимать без application ACK и времени события. Новая обработка сейчас относится к линии MQTT; Map Reporting не добавлялся.
Другие платы без MOVETAIN_DETECTION_GPIO_CHANNEL сохраняют прежнее поведение.

## Формат MDS2

Little endian. Событие: magic MDS2 (4), type=1 (1), source ID (4), boot stream (8), sequence (4), UTC seconds или 0 (4), период отчёта в секундах (4), dropped (2), pin (1), level (1), detection/state (1), длина имени (1), имя (1–20), MAC (16).
ACK: magic (4), type=2 (1), portal ID (4), target ID (4), stream (8), sequence (4), MAC исходного события (16), MAC ACK (16). Ключ HMAC — полный gpio PSK.

## Проверки, сборка, установка

`python tests/test_sensor_delivery.py <C++ compiler> [args]` компилирует реальные методы прошивки и библиотеку Crypto. Проверяет канал/ключ, подделанные ACK, ограничение повторов, переполнение, истечение, переполнение millis и сверяет HMAC независимым Python hashlib.
`python tests/test_detection_gpio_channel.py` — совместимый вход в тот же тест (требуются аргументы компилятора).
`pio run -e nrf52_promicro_diy_tcxo`; локально detection-local.ini содержит пути пакетов и не публикуется. `version.properties: custom = GPIO_v2`.
Перед установкой сохранить конфигурацию, проверить ID !b7418dc7 и модель. Использовать UF2 без factory erase. После — прочитать версию и сравнить RF-настройки, каналы/отпечатки ключей и модули. Не коммитить UF2/ZIP, логи, ключи и резервные копии. Бинарник публикуется release asset, исходники/тесты/документация — в Git.


## USB diagnostic logging and event clocks (2026-11-15)

Live COM27 retest: logging off gave two complete configuration snapshots without protobuf errors. Logging on gave 2, 2 and 3 decode errors, only one config section and no module sections despite config-complete. Original settings were restored byte-for-byte. `StreamAPI::emitLogRecord` reused `PhoneAPI::fromRadioScratch` and `txBuf` during response construction (including logging after encoding). The fix gives each log its own message and encoded buffer, and bounds newline trimming by actual stored length. The host regression executes the actual logging method with response sentinels, empty/long/newline messages and encoder failure. A new on-device retest is required after flashing this build.

All sensor trigger modes call the same `queueEvent`, which stores `getValidTime(RTCQualityFromNet)`. Unknown time remains zero; retries retain the original timestamp. Do not invent event time from receipt time. The USB wizard provides an explicit standard admin `set_time_only` command using computer UTC seconds, separately from configuration writes. ACK confirms command handling, not clock accuracy or persistence across power loss. Computer, node and server clocks can differ. Live HIGH test after synchronization displayed event timestamps; local telemetry was within two seconds of computer time. The computer was about 3–4 seconds ahead of server HTTP Date, explaining Event time one second later than Received. Historical records are not rewritten.

Live verification after UF2 installation (SHA-256 `0781694ecc3beaf485d4131b1761e191420bc04e32f1e84f2d4189e83ec1edd4`): all three debug-enabled sessions decoded without errors and returned all 10 config sections, 13 module sections and 8 channels. The sessions received 81, 155 and 83 log records respectively. Debug was verified enabled during each session, then restored off; configuration, modules, channels and security matched the pre-test snapshots byte-for-byte. The version remains GPIO_v2. This records installation on the test node; it does not claim publication of a new signed download catalog.

The same tested UF2 was subsequently published through the portal owner console as signed generation 2, release ID `gpio-v2-usb-logfix`, retaining the name `GPIO_v2`. Independent public download verification confirmed its GPIO signature and exact SHA-256 above. The manifest identifies source commit `2289d08cd88223990d776eb5876e7506435fe9c6`. WSS catalog was unchanged. After final USB logging restoration, the wizard clock command received an ACK; node telemetry differed from the computer by one second. Portal implementation is `ac5e7cb` plus canonical-template correction `eba14a2`, CI run `43636056357` passed all jobs.


## Explicit clock correction follow-up

`set_time_only` previously called `perhapsSetRTC(..., false)`, so a second local command could receive an ACK while the 12-hour NTP gate ignored it. GPIO builds now pass `forceUpdate=true` only for explicit local (`mp.from == 0`) admin time commands. Remote and non-GPIO behavior is unchanged; RTC epoch validity checks still run. `tests/test_local_clock.py` executes the actual handler for local/remote commands with and without the GPIO compile flag. The portal now samples its server clock and verifies the result using local telemetry rather than trusting ACK or computer time. This is a manual bounded operation, not periodic querying.

### Generation 3 installation and publication evidence

On 2026-11-15, the signed `gpio-v2-clock` release (GPIO_v2, generation 3) was installed on the test node and published through the owner console. Source: `802d454025e066320dd39c46a0465898489ac137`. UF2 SHA-256: `8c2ad297ad05a46ad4a06d9f33f647307442a93b98ce0f270308aa1ed5920236`. Independent public download verified the signature and exact image hash. Configuration, modules, channels and security matched the pre-installation snapshots byte-for-byte; Sensor remains HIGH on GPIO20 and debug logging remains off.

The portal server reported UTC and NTP synchronization enabled. Two live calls through the actual wizard core verified the node clock against server time, including a repeated correction: estimated differences were -0.786 and -0.931 seconds, within the measured uncertainty of about 1.17 seconds. These are whole-second telemetry timestamps, not a claim of subsecond clock accuracy. Historical event timestamps remain unchanged.

Readback correlates the actual protobuf fixed32 request ID. The wizard respects the existing 10-second local telemetry rate limit with an 11-second manual retry cooldown; it does not add an automatic polling or retry loop. Portal commit `8a219b96d074db18f7a70a454623d3fbda76d27a` passed CI run `43638865908` and was confirmed by the production health endpoint. Local unit/browser regressions and the firmware host clock-handler test passed before publication.

## GPIO_v3.5.12 · Impulse

Для Pro Micro с профилем `nrf52_promicro_diy_tcxo` добавлен один независимый выход Impulse. Штатный Remote Hardware по-прежнему обслуживает свои разрешённые пины. На испытательной плате GPIO8 управляет синим LED через Impulse, GPIO24 остаётся выходом Remote Hardware, GPIO20 принадлежит Detection Sensor.

Выберите свободный пин и активный уровень в USB-мастере. В Equipment комнаты MQTT или Direct WSS задайте обычную длительность от `00:00:01` до `12:00:00`. В карточке можно изменить длительность одного запуска. Команда действует на одну ноду в приватном канале `gpio`. После старта отсчёт ведёт сама плата, включая периоды без связи. При перезагрузке прошивка инициализирует выход в неактивном уровне. Ручное ON или OFF отменяет таймер.

Нода подтверждает запуск и завершение с установленным логическим уровнем. Запрос состояния по ID команды возвращает фазу и оставшееся время в миллисекундах. Повтор команды с тем же подтверждённым идентификатором не меняет выход и дедлайн. Наличие физического напряжения на нагрузке требует отдельной обратной связи. При потере ответов портал показывает неопределённое состояние.

Параметр Impulse хранится в поле 60 DeviceConfig. Ноль отключает модуль, остальные значения кодируют номер GPIO и активный уровень. Генератор `bin/regen-protos.py` добавляет поле во временную копию схемы upstream. Тест `tests/impulse_output.cpp` собирается обычным компилятором C++17 и проверяет локальный автомат, включая переход через переполнение millis.

## GPIO_v3.5.12.2 · два выхода Impulse

Мастер позволяет назначить до двух разных GPIO и выбрать активный уровень отдельно для каждого. Первый выход сохраняет прежнюю настройку (поле 60), второй хранится в поле 61 и по умолчанию отключён. Каждому выходу соответствуют свой таймер, команды и подтверждения. Ручное выключение одного выхода сохраняет таймер другого. После перезагрузки оба возвращаются в свои неактивные уровни.
