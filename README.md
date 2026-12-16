# Wi-Fi Локатор (2.4 + 5 ГГц) — Flipper Zero + ESP32-C5

## Файлы в папке
- `flipper/signal_locator.fap` — приложение для Flipper Zero
- `firmware/esp32c5_locator_v2.bin` — прошивка для ESP32-C5
- `pcb/lut_print_A4.png` (и `.svg`) — лист A4 для печати под ЛУТ (6 копий)
- `pcb/lut_print_single.png` (и `.svg`) — одна плата для ЛУТ
- `pcb/preview_bottom_copper_flipper_side.png` — как должна выглядеть готовая медь снизу (со стороны Flipper)

---

## 1. Какой ESP нужен
Нужна плата **ESP32-C5 SuperMini (NiceMCU / Maker Go, чип ESP32-C5HF4)**:
- размер **27,9 × 17,8 мм**, разъём USB-C;
- **2 ряда по 9 пинов**;
- поддержка **Wi-Fi 2.4 и 5 ГГц**.

*(ESP32-C3 и ESP32-C6 SuperMini не подходят — другой размер и нет 5 ГГц.)*

---

## 2. Подключение пинов ESP32-C5 → Flipper Zero

Подключается только к **пинам 1–8** Flipper Zero (левая секция, ближе к ИК-окну):

| ESP32-C5 | → | Flipper Zero |
| :--- | :-: | :--- |
| **5V** | → | **Пин 1** (`5V`) |
| **IO0** | → | **Пин 2** (`PA7 / MOSI`) |
| **IO1** | → | **Пин 3** (`PA6 / MISO`) |
| **IO2** | → | **Пин 4** (`PA4 / CS`) |
| **IO3** | → | **Пин 5** (`PB3 / SCK`) |
| **IO4** | → | **Пин 6** (`PB2`) |
| **GND** | → | **Пин 8** (`GND`) |

- **Пин 7 (`PC3`)** на Flipper и **3V3** на ESP — **не подключать**.
- Питание идёт только с пина 1. **5 В нужно обязательно включить в приложении GPIO** (`GPIO → 5V on GPIO → ON`). Пока этот пункт выключен, модуль не питается и устройство не заработает.
- **Не вставляйте USB-C в ESP**, пока на Flipper включено `5V on GPIO`.

---

## 3. Печатная плата (ЛУТ, дорожки снизу со стороны Flipper)

Шаблон уже отражён правильно под перенос утюгом (тонером к меди), чтобы дорожки оказались **снизу под ESP32-C5 со стороны Flipper Zero**.

1. Распечатайте **`pcb/lut_print_A4.png`** (или **`pcb/lut_print_A4.svg`**) в масштабе **100%**, **без «Вписать в страницу»** и **без зеркалирования** в настройках принтера.
2. Проверьте линейкой шкалу **`10`** — она должна быть ровно **10 мм**.
3. Приложите бумагу **тонером к меди** и проутюжьте. После переноса рисунок на меди должен совпадать с `pcb/preview_bottom_copper_flipper_side.png` (надписи на меди зеркальные — это правильно).
4. Вытравите, обрежьте по рамке (**27,9 × 17,8 мм**), просверлите сверлом **1,0 мм**.
5. Переверните плату **дорожками вниз (к Flipper)**:
   - снизу припаяйте гнездо **1×8** (метка `1` — это пин 1 Flipper);
   - сверху припаяйте **ESP32-C5** (антенной к метке `1`, USB-C к метке `8`).

**Шаблон для печати (`pcb/lut_print_single.png`):**

![Шаблон под ЛУТ](pcb/lut_print_single.png)

**Готовая медь снизу со стороны Flipper (`pcb/preview_bottom_copper_flipper_side.png`):**

![Вид меди снизу](pcb/preview_bottom_copper_flipper_side.png)

---

## 4. Прошивка ESP32-C5

*(Перед подключением к ПК снимите ESP с Flipper Zero!)*

### macOS (MacBook)
1. Установите `esptool`:
   ```bash
   pip3 install --user esptool
   ```
   *(или `brew install esptool`)*
2. Подключите ESP32-C5 по USB-C и посмотрите порт:
   ```bash
   ls /dev/cu.usbmodem*
   ```
3. Из папки проекта прошейте (подставьте свой порт вместо `/dev/cu.usbmodem1101`):
   ```bash
   python3 -m esptool --chip esp32c5 --port /dev/cu.usbmodem1101 --baud 460800 \
     --before default-reset --after hard-reset write-flash \
     --flash-mode dio --flash-freq 80m --flash-size 4MB \
     0x0 firmware/esp32c5_locator_v2.bin
   ```

### Windows
1. Установите Python 3 (`python.org`, поставьте галочку **Add Python to PATH**).
2. В **PowerShell** или **CMD** установите `esptool`:
   ```powershell
   py -m pip install esptool
   ```
3. Подключите ESP32-C5 и посмотрите порт в **Диспетчере устройств → Порты (COM и LPT)** (например, `COM5`).
4. Перейдите в папку `Flipper-ESP32C5-Locator` и прошейте (подставьте свой порт вместо `COM5`):
   ```powershell
   py -m esptool --chip esp32c5 --port COM5 --baud 460800 --before default-reset --after hard-reset write-flash --flash-mode dio --flash-freq 80m --flash-size 4MB 0x0 firmware\esp32c5_locator_v2.bin
   ```

*Если не шьётся: зажмите **BOOT**, коротко нажмите **RST**, отпустите **BOOT** и повторите команду.*

---

## 5. Установка приложения на Flipper Zero (через qFlipper)

1. Установите **qFlipper** (на MacBook: `brew install --cask qflipper`, либо с `https://flipperzero.one/update`).
2. Подключите Flipper Zero к ПК и откройте **qFlipper → File Manager (папка слева)**.
3. Откройте на Flipper путь:
   ```text
   SD Card / apps / GPIO
   ```
   *(Если папки `GPIO` нет — создайте её.)*
4. Перетащите туда файл **`flipper/signal_locator.fap`**.

**Команды для MacBook** (из папки проекта):
```bash
# Открыть папку с .fap в Finder (чтобы перетащить в qFlipper)
open flipper

# Или скопировать напрямую на SD-карту, если она вставлена в MacBook
cp flipper/signal_locator.fap "/Volumes/ИМЯ_КАРТЫ/apps/GPIO/"
```

### Запуск на Flipper Zero
1. Снимите USB-C с ESP32-C5 и подключите плату к пинам **1–8** Flipper.
2. Откройте приложение **GPIO** и включите **`5V on GPIO → ON`**. Это обязательно: без 5 В на пине 1 устройство не заработает.
3. Откройте: **`Приложения → GPIO → signal_locator`**.
