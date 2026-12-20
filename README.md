# Flipper Zero + ESP32-C5 Suite (2.4 & 5 GHz Wi-Fi Locator + Wireless SD File Manager)

[![Build Firmware & Flipper Apps](https://github.com/okas1763/Flipper-ESP32C5-Locator/actions/workflows/build.yml/badge.svg)](https://github.com/okas1763/Flipper-ESP32C5-Locator/actions/workflows/build.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

Открытый аппаратно-программный комплект для **Flipper Zero** на базе двухдиапазонного модуля **ESP32-C5 SuperMini** (`Wi-Fi 2.4 / 5 ГГц`, `BLE`, `IEEE 802.15.4`): исходный код прошивки ESP-IDF, исходный код приложений Flipper Zero (`.fap`), чертежи платы-переходника и автоматическая сборка релизов в GitHub Actions.

---

## Состав монорепозитория

| Каталог | Описание |
| --- | --- |
| [`firmware/`](firmware/) | Исходный код прошивки **ESP32-C5** на базе ESP-IDF (`v6.0+`) и хост-тесты протокола `ESP Link v3` |
| [`apps/signal_locator/`](apps/signal_locator/) | Приложение **Wi-Fi Locator** (`signal_locator.fap`): скан сетей и клиентов 2.4/5 ГГц, ARP-обзор своей подсети, RSSI-радар |
| [`apps/wifi_files/`](apps/wifi_files/) | Приложение **Wi-Fi Files** (`wifi_files.fap`): беспроводной доступ к SD-карте Flipper в браузере по Wi-Fi 5 / 2.4 ГГц |
| [`hardware/`](hardware/) | Заводские **Gerber-файлы 2-слойной платы** (полигон `GND` + `C1 10 мкФ` по `5V`) и шаблоны односторонней платы под ЛУТ |
| [`docs/`](docs/) | Техническая документация: [`WIRING.md`](docs/WIRING.md), [`PROTOCOL.md`](docs/PROTOCOL.md), [`SECURITY.md`](docs/SECURITY.md) |

> **Бинарные файлы не хранятся в истории Git.** Готовые образы прошивки `esp32c5_suite.bin` и пакеты `.fap` (отдельно для **Official** и **Momentum** прошивок Flipper Zero) автоматически собираются из исходников через GitHub Actions и публикуются в разделе [**GitHub Releases**](https://github.com/okas1763/Flipper-ESP32C5-Locator/releases).

---

## Безопасность и прозрачность

Подробный разбор архитектуры безопасности приведён в [`docs/SECURITY.md`](docs/SECURITY.md):

- **Открытый код и воспроизводимая сборка:** все `.bin` и `.fap` в релизах собираются публичным workflow [`.github/workflows/build.yml`](.github/workflows/build.yml) с публикацией `SHA256SUMS.txt`.
- **Пароль Wi-Fi только в ОЗУ:** при использовании опционального ARP-сканера своей сети пароль помещается только в оперативную память ESP32-C5 ([`wifi_conn.c`](firmware/main/wifi_conn.c)), не пишется во флеш или логи и стирается при выходе из приложения (снятии `5V` с GPIO). Модуль не делает никаких запросов в интернет.
- **Контролируемый доступ к SD-карте и случайный пароль WPA2:** у ESP32-C5 нет прямого доступа к SD-карте. Веб-менеджер `Wi-Fi Files` при каждом запуске генерирует случайный 10-символьный WPA2-пароль на аппаратном TRNG Flipper Zero (`furi_hal_random_fill_buf`), поднимает локальную точку (`http://192.168.4.1`) и проксирует операции через SPI только пока приложение открыто на экране Flipper. При выходе точка доступа и питание модуля сразу отключаются.

---

## Аппаратная часть и распиновка

Используется модуль **ESP32-C5 SuperMini** (`ESP32-C5HF4`, 4 МБ Flash, 2×9 пинов, `27,9 × 17,8 мм`). Модули ESP32-C3 / ESP32-C6 SuperMini имеют другую цоколёвку и не поддерживают Wi-Fi 5 ГГц.

Плата устанавливается в левую группу верхнего ряда GPIO Flipper Zero (**пины 1–8**):

| ESP32-C5 | Flipper Zero | Сигнал |
| --- | --- | --- |
| `5V` | Пин 1 (`5V`) | Питание модуля (включается приложением автоматически) |
| `IO0` | Пин 2 (`PA7`) | SPI `MOSI` |
| `IO1` | Пин 3 (`PA6`) | SPI `MISO` |
| `IO2` | Пин 4 (`PA4`) | SPI `CS` |
| `IO3` | Пин 5 (`PB3`) | SPI `SCK` (2 МГц) |
| `IO4` | Пин 6 (`PB2`) | `READY` (готовность кадра ведомого) |
| `GND` | Пин 8 (`GND`) | Общая земля |

*(Пин 7 и линия `3V3` не подключаются. **Не подключайте USB-C к модулю, пока он вставлен в Flipper Zero!**)*

### Варианты изготовления платы ([`hardware/`](hardware/))

- **Заказ двухсторонней заводской платы (рекомендуется):** готовый архив [`hardware/gerber_esp32c5_flipper_2layer.zip`](hardware/gerber_esp32c5_flipper_2layer.zip) для JLCPCB / PCBWay / Резонит — металлизированные отверстия, сплошной полигон `GND` на обоих слоях, вырез меди под антенной 2.4/5 ГГц и площадка под блокировочный конденсатор `C1` (`0805`, `10 мкФ`) по линии `5V`.
- **Односторонний прототип под ЛУТ:** шаблоны `lut_print_*.svg/.png` в [`hardware/`](hardware/).
  > ⚠️ **Нюанс пайки колодки `1×8` на плате ЛУТ без металлизации:** медные пятаки находятся снизу (со стороны Flipper). Не прижимайте пластиковую обойму штыревой гребёнки `PLS-8` вплотную к меди снизу до пайки — иначе пластик перекроет пятаки. Оставьте зазор **1,5–2 мм** (или наденьте пластиковую обойму со стороны верха платы), чтобы свободно пропаять штыри к медным дорожкам. Подробнее — в [`hardware/README.md`](hardware/README.md).

![Превью 2-слойной платы](hardware/preview_2layer_pcb.svg)

---

## Быстрый старт (из готового релиза)

1. Скачайте архив или файлы из последнего релиза в разделе [**Releases**](https://github.com/okas1763/Flipper-ESP32C5-Locator/releases):
   - `esp32c5_suite.bin` — прошивка ESP32-C5 (запись с адреса `0x0`).
   - `signal_locator_official.fap` и `wifi_files_official.fap` — для **официальной прошивки** Flipper Zero.
   - `signal_locator_momentum.fap` и `wifi_files_momentum.fap` — для прошивки **Momentum**.
2. **Снимите модуль ESP32-C5 с Flipper Zero**, подключите его по USB-C к компьютеру и прошейте:
   ```bash
   python3 -m pip install --user esptool
   python3 -m esptool --chip esp32c5 --port /dev/cu.usbmodem1101 --baud 460800 \
     --before default-reset --after hard-reset write-flash \
     --flash-mode dio --flash-freq 80m --flash-size 4MB \
     0x0 esp32c5_suite.bin
   ```
   *(На Windows замените порт на `COMx`, на Linux — на `/dev/ttyACM0`.)*
3. Переименуйте выбранные `.fap`-файлы в `signal_locator.fap` и `wifi_files.fap` и скопируйте их через **qFlipper** на SD-карту в каталог `SD Card/apps/GPIO/`.
4. Отключите USB-C, установите модуль на пины 1–8 Flipper Zero и запустите приложение из меню **Apps → GPIO**.

---

## Самостоятельная сборка из исходников

### 1. Приложения Flipper Zero (`.fap`) — решение `API Version Mismatch`

Если у вас установлена прошивка Flipper Zero другой версии API (например, более старый релиз, dev-сборка, Unleashed или свежий Momentum), соберите `.fap` под свой API одной командой через [`ufbt`](https://pypi.org/project/ufbt/):

```bash
python3 -m pip install --upgrade ufbt

# Выберите SDK вашей прошивки (один раз):
ufbt update --channel release
# ИЛИ для Momentum:
# ufbt update --index-url https://up.momentum-fw.dev/firmware/directory.json --channel release

# Сборка обоих приложений:
(cd apps/signal_locator && ufbt)
(cd apps/wifi_files && ufbt)
```

Готовые файлы появятся в `apps/signal_locator/dist/signal_locator.fap` и `apps/wifi_files/dist/wifi_files.fap`.

### 2. Прошивка ESP32-C5 (`ESP-IDF v6.0+`)

```bash
. "$HOME/esp/esp-idf/export.sh"
cd firmware
idf.py set-target esp32c5
idf.py build
```

Подробнее — в [`firmware/README.md`](firmware/README.md).

### 3. Юнит-тесты протокола на ПК

```bash
gcc -Wall -Wextra -Werror -I firmware/main -I apps/signal_locator \
  -o /tmp/test_link \
  firmware/host_test/test_link.c \
  firmware/main/link_cmd.c \
  apps/signal_locator/wire_client.c && /tmp/test_link
```

---

## Лицензия

Проект распространяется под лицензией [MIT](LICENSE). Встроенный кириллический шрифт `u8g2_font_haxrcorp4089_t_cyrillic.c` взят из проекта `olikraus/u8g2` (2-Clause BSD).
