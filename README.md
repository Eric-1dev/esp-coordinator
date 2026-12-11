# esp-coordinator

Zigbee-координатор на базе ESP32 с ZBOSS NCP, заточенный под **Zigbee2MQTT** (`adapter: zboss`), плюс Wi-Fi-мост и веб-интерфейс на ESP32-WROOM-32.

Проект состоит из трёх самостоятельных прошивок (каждая — отдельный ESP-IDF проект со своей сборкой):

## Состав репозитория

| Каталог | Платформа | Назначение |
|---|---|---|
| [`radio/`](radio/) | ESP32-C6 / C5 / H2 | Прошивка радиомодуля: ZBOSS NCP coordinator (USB-Serial/JTAG и/или UART, 115200 8N1). Говорит по протоколу ZBOSS NCP Serial Protocol с хостом (Zigbee2MQTT). Поддерживает до 200 прямых узлов, +20 dBm TX, нативный backup/restore сети (гибридный `coordinator_backup.json`: структурированный JSON Alliance + сырой NVRAM-блоб). |
| [`bridge/`](bridge/) | ESP32-WROOM-32 | Wi-Fi↔UART мост: пробрасывает `tcp://<ip>:6638` на UART1 к ESP32-H2 (радиомодулю), веб-UI на :80 (настройка Wi-Fi/IP, OTA, перезагрузка радио). |
| [`recovery/`](recovery/) | ESP32-WROOM-32 | Минимальное recovery-приложение: живёт в отдельном разделе `recovery_app` (в `bridge/partitions.csv`), запускается загрузчиком при удержании кнопки на GPIO32 ≥3 с при подаче питания. Даёт статус и OTA-прошивку через собственную веб-страницу — спасение, когда основная прошивка сломана. |

Документация: [`docs/wiring.md`](docs/wiring.md) (распиновка, `docs/wiring.svg`), [`docs/troubleshooting.md`](docs/troubleshooting.md), [`radio/README.md`](radio/README.md) (подробно про координатор), [`radio/ZIGBEE2MQTT.md`](radio/ZIGBEE2MQTT.md) (интеграция с Z2M), [`bridge/README.md`](bridge/README.md) (мост и web UI, HTTP API).

## Архитектура

```
[ Zigbee-устройства ]
        │ 802.15.4
┌───────┴────────┐
│  ESP32-H2/C6   │  radio/ — ZBOSS NCP coordinator
└───────┬────────┘
        │ UART1 115200 8N1 (или USB-Serial/JTAG напрямую)
┌───────┴────────┐
│ ESP32-WROOM-32 │  bridge/ — TCP:6638 ⇄ UART, web UI :80, OTA
└───────┬────────┘
        │ Wi-Fi / TCP
   [ хост с Zigbee2MQTT, adapter: zboss ]
```

Радио-прошивку можно использовать и напрямую по USB, без моста.

## Сборка

Нужен [ESP-IDF](https://docs.espressif.com/projects/esp-idf/) (версия — см. `dependencies.lock` и CI в `radio/.github`). В каждом подпроекте:

```sh
cd radio    # или bridge/, recovery/
idf.py set-target <esp32c6|esp32h2|esp32>   # см. README подпроекта
idf.py build
idf.py flash monitor
```

`bridge/` и `recovery/` уже содержат `build/` с локальной конфигурацией; для bridge не забудьте при смене настроек бутлоадера (кнопка recovery на GPIO32) перепрошить и бутлоадер: `idf.py flash` (не только `app-flash`).

## Быстрый старт

1. Прошить radio (ESP32-H2/C6) и bridge (ESP32), соединить UART (распиновка — `bridge/README.md`, `docs/wiring.md`).
2. Bridge при отсутствии настроек Wi-Fi поднимает provisioning AP `zigbee-bridge-XXXX` (пароль открыт, captive portal на `http://192.168.4.1/`).
3. Указать Wi-Fi/статику в веб-UI, перезагрузиться.
4. На хосте подключить Zigbee2MQTT к `tcp://<ip-bridge>:6638` с `adapter: zboss` (или напрямую к USB-порту radio).
5. Бэкап сети: вкладка flasher-страницы (`radio/html/`) или Z2M; восстановление на новую плату — без перепаривания устройств.

## Web UI

- **bridge** (`http://<ip>/`): статус (Wi-Fi, RSSI, TCP/UART, heap), график нагрузки (`/api/history`, кольцевой буфер 24 ч в `main/stats.c`, вкладка «Нагрузка»), конфигурация Wi-Fi/IP, скан сетей, OTA (`build/zigbee-bridge.bin`), перезагрузка радио (NCP_RESET), factory reset. HTTP API описан в `bridge/README.md`.
- **recovery** (`http://<ip>/` в recovery-режиме): только статус и OTA.
- **flasher** (`radio/html/index.html`, открывается с ПК): WebSerial-прошивка radio, идентификация (версия, IEEE, число спаренных устройств), backup/restore `coordinator_backup.json`.

Списка спаренных Zigbee-устройств в web UI нет — управление устройствами делается через Zigbee2MQTT.
