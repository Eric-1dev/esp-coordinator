# Troubleshooting

## Bridge циклично ребутится

### `assert failed: tcpip_send_msg_wait_sem ... (Invalid mbox)`

Симптом: после `uart: UART1 ready` плата падает в assert и перезагружается
(`rst:0xc (SW_CPU_RESET)`), цикл повторяется.

Причина: `socket()/bind()/listen()` вызваны до инициализации lwIP.
В первой версии `tcp_bridge_start()` запускал задачу до `esp_netif_init()`.

Исправление (уже в коде): в `app_main()` порядок такой:

```c
esp_netif_init();                  // поднимает lwIP
esp_event_loop_create_default();
uart_link_init(...);
tcp_bridge_start(...);             // теперь socket() безопасен
wifi_mgr_start();                  // STA + provisioning SoftAP из NVS
web_ui_start();                    // HTTP :80 (после Wi-Fi, чтобы AP уже был)
```

`wifi_mgr_start()` не вызывает `esp_netif_init()` /
`esp_event_loop_create_default()` — иначе повторный
`esp_event_loop_create_default()` вернул бы `ESP_ERR_INVALID_STATE`.

## Не открывается web UI

1. Если Wi-Fi ещё не настроен (или не удалось подключиться), устройство
   поднимает открытую точку доступа `zigbee-bridge-XXXX`. Подключитесь к ней и
   откройте `http://192.168.4.1/` (captive-portal на телефоне должен открыться
   сам).
2. В логе ищите строку `web UI on http://<device-ip>/`.
3. IP в режиме STA смотрите в роутере по hostname `zigbee-bridge`
   (`CONFIG_BRIDGE_HOSTNAME`).
4. Порт 80 занят другим устройством в сети? Это не влияет: сервер слушает
   собственный IP.

## Wi-Fi не подключается, хотя пароль верный

- Проверьте, что сеть **2.4 ГГц** (ESP32 не видит 5 ГГц).
- Пароль WPA2 — от 8 до 63 символов; при пустом пароле сеть считается открытой.
- Через ~6 неудачных попыток (~20–30 с) поднимется точка доступа настройки;
  настройки можно исправить на `http://192.168.4.1/`.

## Как снять лог с платы

```powershell
py -m pip install pyserial
py -c "import serial,time,sys; s=serial.Serial('COM4',115200,timeout=0.2); end=time.time()+10; b=b''
while time.time()<end: b+=s.read(8192)
sys.stdout.buffer.write(b)"
```

Или `idf.py -p COM4 monitor`, выход — `Ctrl+]`.

## Плата не входит в download mode

ESP32 DevKitC: зажать `BOOT`, нажать `EN`, отпустить `BOOT`, затем
`idf.py -p COMx flash`.

ESP32-H2 SuperMini (native USB): то же самое, кнопки `BOOT`/`RST`.

## Порт занят (`could not open port`)

Закройте monitor в VS Code / `idf.py monitor`, терминал с открытым COM
или другой экземпляр esptool.
