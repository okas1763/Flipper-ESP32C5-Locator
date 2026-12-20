# Wi-Fi Files (`wifi_files`)

Беспроводной файловый менеджер SD-карты Flipper Zero через модуль **ESP32-C5 SuperMini** (5 ГГц или 2.4 ГГц). Модуль поднимает изолированную точку доступа WPA2 с веб-интерфейсом `http://192.168.4.1`, позволяя просматривать папки, скачивать, загружать, переименовывать и удалять файлы на SD-карте с телефона или ноутбука без проводов.

- Категория в меню Flipper: **Apps → GPIO → Wi-Fi Files**
- Идентификатор приложения (`appid`): `wifi_files`

## Сборка `.fap` под любую прошивку Flipper Zero (`ufbt`)

Если ваша прошивка Flipper Zero отличается по версии API от сборок в разделе **Releases** (`API Version Mismatch`), соберите приложение напрямую под свою прошивку:

```bash
python3 -m pip install --upgrade ufbt
cd apps/wifi_files

# Официальная прошивка Flipper Zero:
ufbt update --channel release
ufbt

# Прошивка Momentum:
ufbt update --index-url https://up.momentum-fw.dev/firmware/directory.json --channel release
ufbt
```

Собранный файл `apps/wifi_files/dist/wifi_files.fap` скопируйте на SD-карту Flipper в `apps/GPIO/wifi_files.fap`.

> **Свой пароль точки доступа:** перед сборкой вы можете изменить макросы `WF_AP_SSID` (`"Flipper-C5"`) и `WF_AP_PASS` (`"12345678"`) в начале файла [`wifi_files.c`](wifi_files.c).

## Использование

1. Установите плату ESP32-C5 на пины 1–8 Flipper Zero и откройте **Apps → GPIO → Wi-Fi Files**.
2. На экране Flipper отобразятся SSID, пароль, диапазон, IP-адрес и число подключённых клиентов.
3. Подключитесь к сети `Flipper-C5` (по умолчанию **5 ГГц**, канал 36) и откройте в браузере `http://192.168.4.1`.
4. Управление на самом Flipper:
   - **Влево / Вправо** — переключение диапазона точки доступа между **5 ГГц** (канал 36) и **2.4 ГГц** (канал 6).
   - **OK** — временная остановка / запуск точки доступа.
   - **Back** — выход из приложения с полным отключением точки доступа и снятием питания `5V` с GPIO.
