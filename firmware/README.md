# Прошивка ESP32-C5 (`ESP-IDF`)

Единая прошивка модуля **ESP32-C5 SuperMini** для работы с Flipper Zero по шине SPI (`ESP Link v3`): двухдиапазонный обзор Wi-Fi **2.4 + 5 ГГц**, пассивный мониторинг клиентских устройств, RSSI-радар, локальный ARP-сканер своей подсети, веб-сервер доступа к SD-карте Flipper (`WebFS`), а также драйверы обзора BLE и IEEE 802.15.4 (Zigbee).

## Требования для сборки

- **ESP-IDF v6.0+** (проверено на `v6.0.1`) с поддержкой цели `esp32c5`.
- Модуль **ESP32-C5 SuperMini** (4 МБ Flash).

> **Важно:** перед подключением кабеля USB-C обязательно снимите плату с GPIO Flipper Zero, чтобы не объединять `VBUS` компьютера и линию `5V` Flipper.

## Сборка и прошивка из исходников

```bash
. "$HOME/esp/esp-idf/export.sh"
cd firmware
idf.py set-target esp32c5
idf.py build
idf.py -p /dev/cu.usbmodem1101 flash monitor
```

*(На Linux используйте `/dev/ttyACM0`, на Windows — `COMx`. Выход из монитора: `Ctrl+]`.)*

## Сборка единого образа (`0x0`) для `esptool`

Чтобы получить один объединённый файл `esp32c5_suite.bin` (загрузчик + таблица разделов + приложение) для прошивки с адреса `0x0` — точно так же, как это делает GitHub Actions:

```bash
cd firmware/build
python3 -m esptool --chip esp32c5 merge-bin -o esp32c5_suite.bin @flash_args
```

Запись готового образа в модуль:

```bash
python3 -m esptool --chip esp32c5 --port /dev/cu.usbmodem1101 --baud 460800 \
  --before default-reset --after hard-reset write-flash \
  --flash-mode dio --flash-freq 80m --flash-size 4MB \
  0x0 esp32c5_suite.bin
```

Если модуль не переходит в режим загрузки автоматически: зажмите **BOOT**, коротко нажмите **RST**, отпустите **BOOT** и повторите команду.

## Структура модулей (`firmware/main/`)

| Файл | Назначение |
| --- | --- |
| `main.c` | Точка входа `app_main`, инициализация радиостеков, WebFS и SPI-ведомого |
| `spi_slave.c` / `.h` | Драйвер SPI2 Slave (2 МГц, DMA) и управление пином готовности `READY` (`GPIO4`) |
| `link_cmd.c` / `.h` | Кадрирование `ESP Link v3`, проверка `CRC-16/CCITT-FALSE` и диспетчер команд |
| `wifi_scan.c` / `.h` | Обзор каналов 2.4 и 5 ГГц, кэш точек доступа и пассивный сбор MAC клиентов |
| `rssi_tracker.c` / `.h` | Отслеживание RSSI выбранной цели в реальном времени |
| `wifi_conn.c` / `.h` | Подключение STA (учётные данные только в ОЗУ) и ARP-сканирование локальной `/24` сети |
| `webfs_server.c` / `.h` | Точка доступа WPA2 (5 ГГц / 2.4 ГГц) и HTTP-сервер файлового менеджера SD-карты |
| `ble_scan.c` / `.h` | Пассивный NimBLE Observer-сканер |
| `zigbee_scan.c` / `.h` | Пассивный IEEE 802.15.4 приёмник (каналы 11–26) |
| `../host_test/test_link.c` | Автономные хост-тесты протокола и сериализации кадров на обычном ПК (`gcc`) |
