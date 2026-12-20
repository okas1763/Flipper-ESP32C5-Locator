# Протокол обмена ESP Link v3 (SPI)

Транспорт между Flipper Zero (ведущий SPI) и ESP32-C5 (ведомый SPI2) реализован в [`firmware/main/link_cmd.c`](../firmware/main/link_cmd.c), [`firmware/main/spi_slave.c`](../firmware/main/spi_slave.c) и [`apps/signal_locator/wire_client.h`](../apps/signal_locator/wire_client.h).

## Формат кадра

```text
uint16 length   длина payload в байтах (little-endian, 0..512)
uint8  type     0x01 = CMD, 0x02 = DATA, 0x03 = ACK
uint8  payload[length]
uint16 crc16    CRC-16/CCITT-FALSE по байтам (type || payload), little-endian
uint8  pad[]    0x00 до выравнивания общей длины кадра на 4 байта
```

- Контрольная сумма `CRC-16/CCITT-FALSE`: полином `0x1021`, init `0xFFFF` (`CRC("123456789") == 0x29B1`).
- У кадра `ACK` (`0x03`) `length == 0` (стартовый пустой `ACK`: `00 00 03 93 D1 00 00 00`) либо `length == 1` со статусом:
  - `0x00` — `OK`
  - `0x01` — ошибка CRC
  - `0x02` — некорректная длина
  - `0x03` — неизвестный тип кадра
- **Отложенный ответ (pipelined SPI):** радиооперации никогда не блокируют шину SPI. Ответ на кадр `N` подготавливается в буфере DMA, ведомый поднимает линию `READY` (`GPIO4` → пин 6 `PB2` Flipper), и ведущий вычитывает его в транзакции `N + 1`.

## Основные команды (`type = 0x01`)

### Связь и фоновый радиообзор Wi-Fi (2.4 + 5 ГГц)

| Команда | Payload запроса | Ответ в следующем кадре |
| --- | --- | --- |
| `ping` | `"ping"` (4 байта) | `ACK 0x00` (`01 00 03 00 5C 48 00 00`) |
| `SURV` | `"SURV" + flags + speed` (`flags`: bit0=2.4G, bit1=5G; `speed`: 0..2) | `ACK 0x00` (запускает фоновый обход каналов) |
| `RATE` | `"RATE" + speed` (`0`=быстро, `1`=средне, `2`=точно) | `ACK 0x00` |
| `STAT` | `"STAT"` | `CMD` 13 байт: `"STAT" + state + bands + done + total + ap_u16 + sta_u16 + rev` |
| `PAGE` | `"PAGE" + offset_u16` | `DATA`: до 10 записей точек доступа по **48 байт** (`WIRE_AP_REC`) |
| `SPAG` | `"SPAG" + offset_u16` | `DATA`: до 16 записей станций по **32 байта** (`WIRE_STA_REC`) |
| `SLST` / `SLND` | `"SLST" + bssid[6]` / `"SLND"` | `ACK 0x00` (приём клиентов выбранного BSSID / остановка) |
| `SCAN` / `STAS` | `"SCAN" + flags` / `"STAS" + bssid[6]` | Быстрое чтение кэша точек (48 Б) или станций точки (32 Б) |
| `CNCL` | `"CNCL"` | `ACK 0x00` (остановка фонового обхода) |

### Слежение по уровню сигнала (радар RSSI)

- `TRAC + mac[6]` — фиксация радиоканала цели и включение пассивного замера RSSI по её кадрам.
- Пустой кадр (`length = 0`) во время слежения возвращает `CMD` длиной 16 байт (`"RSSI" + int8_dbm + mac[6] + age_ds + channel + flags + pkts_u16`) либо `ACK 0x00`, если кадров ещё не было.
- `TRAS` — выключение слежения.

### Локальная сеть (STA + ARP-сканирование `/24`)

- `WSID + len + ssid` и `WPSW + len + pass` — передача SSID и пароля в ОЗУ модуля.
- `WCON` — асинхронное подключение к точке доступа; `WSTA` — опрос состояния (`IDLE`, `WAIT`, `OK`, `FAIL`, `AUTH`, `NOAP`); `WIP0` — IPv4 модуля.
- `ARPW` — запуск ARP-опроса текущей подсети; `ARPS` — прогресс (`done / total / found`); `ARPG + offset_u16` — страницы найденных хостов по 32 байта (MAC, IPv4, флаг шлюза `GW`).

### Беспроводной файловый менеджер (`WebFS`)

- `FSAP + band + ssid_len + ssid + pass_len + pass` — запуск точки доступа WPA2 (`band=0` → 5 ГГц ch 36, `band=1` → 2.4 ГГц ch 6) и HTTP-сервера `http://192.168.4.1`.
- `FSTP` — остановка HTTP-сервера и точки доступа.
- `FSTS` — статус точки доступа, число клиентов и счётчики трафика (`rx_kb`, `tx_kb`).
- `FJOB` / `FRSP` — опрос очереди файловых операций от браузера (`LIST`, `OPEN_R`, `READ`, `OPEN_W`, `WRITE`, `CLOSE`, `DELETE`, `MKDIR`, `RENAME`, `SDINFO`) и возврат результата с SD-карты Flipper.

### BLE и IEEE 802.15.4 (Zigbee / Thread)

Прошивка также поддерживает команды радиообзора BLE (`BLES`, `BLEE`, `BLST`, `BLPG`, `BLTR`) и IEEE 802.15.4 на каналах 11–26 (`ZIGS`, `ZIGE`, `ZGST`, `ZGPG`, `ZGTR`), описанные в [`wire_client.h`](../apps/signal_locator/wire_client.h).

## Юнит-тесты протокола на ПК

Проверить упаковку кадров, CRC-16 и парсеры команд без железа и ESP-IDF:

```bash
gcc -Wall -Wextra -Werror -I firmware/main -I apps/signal_locator \
  -o /tmp/test_link \
  firmware/host_test/test_link.c \
  firmware/main/link_cmd.c \
  apps/signal_locator/wire_client.c
/tmp/test_link
```
