# bridge — ESP32-WROOM-32: raw TCP ⇄ UART + web UI

Мост `tcp://<ip>:6638` ⟷ `UART1 115200 8N1` к радио ESP32-H2, плюс локальный
веб-интерфейс для настройки Wi-Fi и IP. Пароли и сетевые параметры хранятся в
NVS и задаются на странице устройства — в `sdkconfig` их больше нет.

## Что внутри

| Файл | Роль |
|---|---|
| `main/app_main.c` | инициализация, статус-лог раз в 60 с |
| `main/settings.c` | конфиг в NVS: SSID, пароль, DHCP/статика |
| `main/wifi_mgr.c` | STA, авто-reconnect, provisioning SoftAP, сканирование, DHCP-проба |
| `main/web_ui.c` | HTTP-сервер :80, JSON API, отдача встроенных файлов |
| `main/web/` | `index.html`, `style.css`, `app.js` — только локальные, без CDN |
| `main/dns_hijack.c` | captive-DNS для SoftAP (всё → `192.168.4.1`) |
| `main/tcp_bridge.c` | TCP-сервер :6638, один клиент, `TCP_NODELAY`, keepalive |
| `main/uart_link.c` | UART1 8N1, RX-задача, счётчики байт |
| `main/Kconfig.projbuild` | порт, пины, baud, hostname, канал AP |

Потоки данных:

- UART RX task (core 1) → `tcp_bridge_send()` → клиент;
- TCP recv (core 0) → `uart_link_write()` → радио.

Если клиента нет, UART продолжает вычитываться, а байты считаются в
`dropped` — радио не встаёт в overflow, Z2M после подключения сам
синхронизируется (NCP-запросы/бэкап).

## Первый запуск

1. Прошить bridge (см. «Сборка»).
2. Пока Wi-Fi не настроен, устройство поднимает открытую точку доступа
   **`zigbee-bridge-XXXX`** (XXXX — последние байты MAC). В логе:
   ```
   W (xxx) wifi: no Wi-Fi network configured, starting provisioning AP
   W (xxx) wifi: provisioning AP "zigbee-bridge-4E8D" is up, open http://192.168.4.1/
   I (xxx) web: web UI on http://<device-ip>/ (11 routes)
   ```
3. Подключиться к этой точке доступа и открыть **http://192.168.4.1/**.
   На телефоне captive-portal обычно открывается сам.
4. На вкладке «Настройки сети»: выбрать сеть (кнопка «Сканировать»), ввести
   пароль, выбрать DHCP или статический IP, сохранить.

Смена настроек перезагружает устройство (~2–3 с). Если подключиться к новой
сети не удалось, через ~30–45 с снова поднимется точка доступа настройки.

## Статический IP без угадывания подсети

В режиме «Статический» есть кнопка **«Получить по DHCP»**: устройство
подключается к указанной сети по DHCP и подставляет реальные IP, маску, шлюз и
DNS. Дальше значения можно поправить и сохранить как статику.

- Если устройство уже в этой сети по DHCP — вернётся текущий lease без
  переподключения.
- Если сеть другая, станция на время проверки переключится на неё; при
  настройке через SoftAP связь с UI не теряется.

## Пины

| Сигнал | GPIO | Куда |
|---|---|---|
| UART1 TX | **25** | H2 `GPIO23` (NCP RX) |
| UART1 RX | **26** | H2 `GPIO22` (NCP TX) |
| GND | — | общий |
| 5V | — | общий (см. `docs/wiring.md`) |

Пины и baud меняются в `idf.py menuconfig` → **Zigbee bridge**.

## HTTP API

| Метод | Путь | Назначение |
|---|---|---|
| GET | `/api/status` | состояние Wi-Fi, IP, RSSI, TCP, UART, heap, uptime |
| GET | `/api/config` | сохранённый SSID и IP-режим (без пароля) |
| POST | `/api/config` | сохранить настройки и перезагрузиться |
| GET | `/api/scan` | список сетей 2.4 ГГц |
| POST | `/api/lease` | DHCP-проба: `ssid`, `password` (или `password_keep=1`) |
| POST | `/api/restart` | перезагрузка |
| POST | `/api/factory-reset` | стереть NVS и перезагрузиться |

Конфиг принимается как `application/x-www-form-urlencoded`.
`password_keep=1` означает «оставить сохранённый пароль».

## Сборка

Окружение (IDF 6.1.1 в `C:\esp\v6.1.1\esp-idf`, tools в `C:\Espressif`):

```powershell
$env:IDF_TOOLS_PATH="C:\Espressif"
. C:\esp\v6.1.1\esp-idf\export.ps1
```

```bat
cd bridge
idf.py set-target esp32
idf.py build
idf.py -p COMx flash monitor
```

Образ приложения — 1.5 MB (`CONFIG_PARTITION_TABLE_SINGLE_APP_LARGE`), flash
4 MB. Первый запуск после смены partition table лучше делать с `erase-flash`.

## Проверка

1. `nc <ip> 6638` (или `Test-NetConnection <ip> -Port 6638`) — порт открыт.
2. Нажать `RST` на радио — в TCP должны прийти 7 байт
   `DE AD 05 00 06 01 8F`.
3. Z2M:

```yaml
serial:
  port: tcp://<ip>:6638
  adapter: zboss
```

## Ограничения и безопасность

- Один TCP-клиент; второй ждёт в backlog.
- Нет OTA — прошивка по USB.
- Web UI без авторизации и работает по HTTP: только доверенная LAN, не
  выставлять порт 80 в интернет.
- Provisioning SoftAP — открытая (`zigbee-bridge-XXXX`). После успешного
  сохранения Wi-Fi она не поднимается до следующей неудачи/сброса.
- Пароль Wi-Fi лежит в NVS в открытом виде (так требует supplicant); NVS не
  шифруется.
- Нет mDNS: открывайте UI по IP из статуса/роутера или по `192.168.4.1` в
  режиме настройки.
