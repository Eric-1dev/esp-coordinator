# ESP32 ZBOSS Coordinator

Реализация **ZBOSS NCP Serial** (v1.5) для ESP32-C6 / C5 / H2 — координатор Zigbee под Zigbee2MQTT (`adapter: zboss`). Любая плата ESP32-C6/C5/H2 работает из коробки.

[Спека протокола](https://web.archive.org/web/20250810103623/https://wiki.homed.dev/files/9/95/ZBOSS_NCP_Serial_Protocol.pdf) (DSR, оригинал на wiki.homed.dev умер).

## Возможности

- **200 прямых узлов** (512 КБ SRAM C6 против 8 КБ у CC2531).
- **TX до +20 дБм** — усилитель на кристалле, внешний УМ не нужен.
- **Бэкап/restore NVRAM по проводу**: чанковый сырой дамп (40 КБ, `0x0099`/`0x009A`) + структурированный TLV (`0x009B`/`0x009C`, magic `'ZBSB'`). Z2M-форк собирает из них гибридный `coordinator_backup.json` — замена палки без перепаривания устройств.
- **Транспорт**: USB-Serial/JTAG и параллельно UART1 (по умолчанию TX=GPIO22 / RX=GPIO23, 115200, настраивается в `menuconfig` → `NCP_UART_*`). Активным считается интерфейс, с которого последним пришёл валидный NCP-кадр (защита от порт-проберов). Два говорящих хоста одновременно — не поддерживается.
- **Диагностика без OTA** (кастом-команды, stack-free, работают и в safe mode):
  - `GET_BUILD_INFO` `0x009D` — версия, таргет (0=C6/1=C5/2=H2), маска опций сборки, строка esp_app_desc;
  - `GET_DIAGNOSTICS` `0x009E` — uptime, min free heap, счётчики байт host↔NCP и дропов TX, `esp_reset_reason()`, флаги safe mode / boot-guard / «ZBOSS жив» / «сеть поднята» / «LED включён»;
  - `SET_LED` `0x009F` — включение/выключение статус-LED на ходу: payload `u8` (0=выкл, 1=вкл, 2=дефолт сборки), ответ `u8` — фактическое состояние. Выбор сохраняется в NVS радио и переживает перезагрузку; работает и в safe mode («мигни, чтобы найти палку»).
- **Спек-команды под будущих хостов**: `GET_MAX_CHILDREN` `0x0035`; `ZDO_MGMT_RTG_REQ` `0x0212` (id не опубликован в спеке v1.5 — взята дырка в ZDO-диапазоне, см. `commands_list.h`).
- **Опциональный WS2812 статус-LED** (`NCP_STATUS_LED`, пин `NCP_STATUS_LED_GPIO`, по умолчанию 8; включён по умолчанию). Цвета:

  | Цвет | Режим | Состояние |
  |---|---|---|
  | белый, медленный блинк 1 Гц | загрузка | прошивка жива, ZBOSS ещё не поднялся |
  | красный, быстрый блинк 2 Гц | safe mode | boot-guard: 3 ранних сбоя подряд, стек не запущен |
  | синий, медленный блинк 1 Гц | нет сети | стек жив, сеть не сформирована / устройство вышло |
  | зелёный, постоянный | норма | сеть работает (включая resume из NVRAM) |

  Приоритет: safe mode → загрузка → сеть. RMT, stack-free таска, на NCP не влияет; переключается на ходу командой `SET_LED 0x009F` (в т.ч. тумблером в web UI моста).
- **Boot-guard (WEDGE-1)**: 3 ранних сбоя подряд → safe mode без ZBOSS: линк жив, хосту отвечают только stack-free команды (версия, build info, diagnostics, `NCP_RESET`), остальное `GENERIC_BLOCKED`. Выход — `NCP_RESET` с хоста (options=2 удалённо стирает NVRAM) или power-cycle. Физический доступ не нужен.
- **Tuya Simple_Desc workaround** ([esp-zigbee-sdk#485](https://github.com/espressif/esp-zigbee-sdk/issues/485)): перехват кластера 0x8004, толерантный перепарс — interview части Tuya-устройств работает.

## Проверенные платы

- **ESP32-C6** — референсная.
- **ESP32-C5** (с v1.4.0), **ESP32-H2** (с v1.5.0, нужен флеш ≥4 МБ). H2 — чистый USB-координатор, Wi-Fi-коексистенция к нему неприменима (радио нет).
- **ESP32-H2 SuperMini** (generic): WS2812 на **GPIO8** (strap-пин; прошивка гонит на него только после загрузки — LED включать безопасно), синий LED на **GPIO13**, `RX`/`TX` платы = GPIO23/24, USB-пара GPIO26/27 — не трогать. Партии различаются, сверяйтесь с шелкографией.

## Zigbee2MQTT

```yaml
serial:
  port: /dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_...   # или /dev/ttyAMA0 для UART
  adapter: zboss
advanced:
  transmit_power: 20
```

Рекомендуемый образ `ghcr.io/tostmann/zigbee2mqtt-esp32:latest` — добавляет автоматические NVRAM-снапшоты и чинит reset/factory-reset/restore-флоу. Стандартный z2m работает, если `configuration.yaml` совпадает с сетью на устройстве; при миграции между координаторами нужен форк-образ. Хост-патчи — `scripts/patch_zboss.js` в форке `tostmann/zigbee2mqtt` (npm `postinstall`), подробности в [ZIGBEE2MQTT.md](ZIGBEE2MQTT.md).

## Прошивка

Веб-флешер: <https://install.busware.de/zboss/> (Chrome/Edge/Opera, чип определяется сам). CLI:

```bash
esptool.py -p /dev/ttyACM0 --chip esp32h2 write_flash 0x0 binaries/factory.bin
```

Бинарь чип-специфичный (бутлоадер C5 на `0x2000`, C6/H2 — на `0x0`), пишется с `0x0`. Сборка: ESP-IDF v5.5+, `idf.py set-target esp32c6|c5|h2`, затем `idf.py build`.

## Экспериментальные варианты

- **Wi-Fi-коексистенция** (ветка `wifi-coex`, только C6): координатор сам подключается к Wi-Fi и отдаёт NCP по TCP `:6638` (провижининг Improv, mDNS `esp-zboss-coord.local`). Одно радио на Wi-Fi+Zigbee — нестабильно по оценке Espressif, бэкап по TCP деградирован. Не для продакшна.
- **Гейтвей S3+H2** (плата Espressif ESP Thread BR / Zigbee Gateway): H2 гоняет NCP, S3 мостит в TCP `:2329` по Ethernet/Wi-Fi; S3 сам перепрашивает H2 при несовпадении MD5. См. [tostmann/cdc2net](https://github.com/tostmann/cdc2net).

## История фиксов

Кратко (подробности — `git log`, старые issue `andryblack` — в [LEGACY_ANDRYBLACK_ISSUES.md](LEGACY_ANDRYBLACK_ISSUES.md)):

- v1.3.x — UART-транспорт, XIAO (антенна/RF-switch), NCP_RESET: ответом считается boot-ready кадр после ребута (раньше «OK» до ребута губил трафик хоста); фикс фриза USB-phy; полноспековый ответ `NWK_FORMATION`; snapshot-бэкапи.
- v1.2.x — структурированный бэкап + гибридный restore; hardening: OOB в APSDE confirm, underflow `packet_len<7` в парсере, мьютексы на слоты, `memcpy` вместо невыровненных доступов, round-trip SET/GET extended PAN ID.
- v1.1.x — NVRAM-бэкап/restore, фикс холоднобутовой гонки panID/канал (z2m затирал сеть при несовпадении), отложенный factory-reset, Tuya Simple_Desc, 200 узлов, TX-мощность, permit join.
