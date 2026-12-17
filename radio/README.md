# ESP32 ZBOSS Coordinator

Реализация **ZBOSS NCP Serial** (v1.5) для ESP32-C6 / C5 / H2 — координатор Zigbee под Zigbee2MQTT (`adapter: zboss`). Любая плата ESP32-C6/C5/H2 работает из коробки.

[Спека протокола](https://web.archive.org/web/20250810103623/https://wiki.homed.dev/files/9/95/ZBOSS_NCP_Serial_Protocol.pdf) (DSR, оригинал на wiki.homed.dev умер).

## Возможности

- **200 прямых узлов** (512 КБ SRAM C6 против 8 КБ у CC2531).
- **TX до +20 дБм** — усилитель на кристалле, внешний УМ не нужен.
- **Бэкап/restore NVRAM по проводу**: чанковый сырой дамп (40 КБ, `0x0099`/`0x009A`) + структурированный TLV (`0x009B`/`0x009C`, magic `'ZBSB'`). С v2 (декабрь 2026) таблица устройств пишется чанками (TLV `0x11`, до 32 записей каждый, до 256 записей суммарно), а полноразмерные образы (~200 узлов ≈ 4.2 КБ) ходят по чанковым командам-расширениям `GET_STRUCTURED_BACKUP_CHUNK` `0x009F` / `RESTORE_STRUCTURED_BACKUP_CHUNK` `0x00A0` (легаси `0x009B`/`0x009C` не изменились; single-shot GET при нехватке кадрового бюджета обрезает таблицу и ставит flags bit0). RESTORE принимает v1 и v2. Z2M-форк собирает из них гибридный `coordinator_backup.json` — замена палки без перепаривания устройств. ⚠ При обновлении парсера structured-формата в Z2M-форке синхронизировать с `main/backup_structured.h` и `radio/html/zboss_backup.js`.
- **Транспорт**: USB-Serial/JTAG и параллельно UART1 (по умолчанию TX=GPIO22 / RX=GPIO23, 115200, настраивается в `menuconfig` → `NCP_UART_*`). Активным считается интерфейс, с которого последним пришёл валидный NCP-кадр (защита от порт-проберов). Два говорящих хоста одновременно — не поддерживается.
- **Диагностика без OTA** (кастом-команды, stack-free, работают и в safe mode):
  - `GET_BUILD_INFO` `0x009D` — версия, таргет (0=C6/1=C5/2=H2), маска опций сборки, строка esp_app_desc;
  - `GET_DIAGNOSTICS` `0x009E` — uptime, min free heap, счётчики байт host↔NCP и дропов TX, `esp_reset_reason()`, флаги safe mode / boot-guard / «ZBOSS жив» / «сеть поднята»;
  - `GET_STRUCTURED_BACKUP_CHUNK` `0x009F` / `RESTORE_STRUCTURED_BACKUP_CHUNK` `0x00A0` — чанковый перенос structured-бэкапа (v2, до 256 устройств; wire-формат в `main/backup_structured.h`);
- **Спек-команды под будущих хостов**: `GET_MAX_CHILDREN` `0x0035`; `ZDO_MGMT_RTG_REQ` `0x0212` (id не опубликован в спеке v1.5 — взята дырка в ZDO-диапазоне, см. `commands_list.h`); `ZDO_GET_STATS` `0x0213` — снапшот MAC/ZDO-счётчиков (спека v1.5 §3.5.3.18), параметр `cleanup` очищает ZDO-счётчики после снапшота. Формат ответа совпадает с парсером zigbee-herdsman (`commands.ts ZDO_GET_STATS`). Security API (спека §3.5.6): `SECUR_ADD_IC` 0x0502 / `SECUR_DEL_IC` 0x0503 / `SECUR_GET_IC_LIST` 0x0518 (максимум 2 записи за вызов, пейджинг по `start_index`) / `SECUR_GET_IC_BY_IDX` 0x0519 / `SECUR_REMOVE_ALL_IC` 0x051a; `SECUR_SET_LOCAL_IC`/`SECUR_GET_LOCAL_IC` 0x0501/0x050d → `GENERIC_NOT_IMPLEMENTED` (локальный IC бессмыслен на ZC). Политика install code остаётся выключенной. `SECUR_NWK_INITIATE_KEY_SWITCH_PROCEDURE` 0x0517 — запуск ротации network key. `NWK_ENABLE_PAN_ID_CONFLICT_RESOLUTION` 0x042f / `NWK_ENABLE_AUTO_...` 0x0430 — включение (авто-вариант включает и обычный) resolution конфликта PAN ID; по умолчанию выключено, 0x041a/0x041b не реализованы. `START_CONCENTRATOR_MODE` 0x042d / `STOP_CONCENTRATOR_MODE` 0x042e — координатор как many-to-one концентратор для маршрутизации к sleepy end devices; payload START = radius u8 (0 = дефолт) + disc_time u32 LE (секунды МЕЖДУ периодическими route discovery, 0 = только app-driven; формат — зеркало `zb_start_concentrator_mode()`, ни один хост эти команды пока не шлёт), STOP — без payload. `PARENT_LOST_IND` 0x0420 — NCP сам шлёт indication при каждом `ZB_NLME_STATUS_INDICATION`: payload = nwk u16 LE + nlme_status u8 (0x09 = parent link failure и т.д.); оба хоста неизвестные indication безопасно игнорируют. ⚠ Все эти команды требуют проверки на железе; текущий zigbee-herdsman их не шлёт (парсер ответов с `LIST_UINT8`/`LIST_TYPED` без `options.length` у него пока не работает).
- **Permit-join indication хосту**: при открытии/закрытии окна permit join NCP шлёт indication `NWK_PERMIT_JOINING` `0x0404` с payload = duration u8 (0 = окно закрыто). Текущий хост её не парсит (дескриптор indication отсутствует → payload игнорируется), патченный host сможет отслеживать закрытие окна при pairing-флоу.
- **Boot-guard (WEDGE-1)**: 3 ранних сбоя подряд → safe mode без ZBOSS: линк жив, хосту отвечают только stack-free команды (версия, build info, diagnostics, `NCP_RESET`), остальное `GENERIC_BLOCKED`. Выход — `NCP_RESET` с хоста (options=2 удалённо стирает NVRAM) или power-cycle. Физический доступ не нужен.
- **Tuya Simple_Desc workaround** ([esp-zigbee-sdk#485](https://github.com/espressif/esp-zigbee-sdk/issues/485)): перехват кластера 0x8004, толерантный перепарс — interview части Tuya-устройств работает.

## Проверенные платы

- **ESP32-C6** — референсная.
- **ESP32-C5** (с v1.4.0), **ESP32-H2** (с v1.5.0, нужен флеш ≥4 МБ). H2 — чистый USB-координатор, Wi-Fi-коексистенция к нему неприменима (радио нет).
- **ESP32-H2 SuperMini** (generic): WS2812 на **GPIO8** (strap-пин; прошивка его не трогает — всегда погашен), синий LED на **GPIO13**, `RX`/`TX` платы = GPIO23/24, USB-пара GPIO26/27 — не трогать. Партии различаются, сверяйтесь с шелкографией.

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

Сеть Zigbee (PAN/extPAN/канал/ключи/таблица соседей) хранится не в `nvs`, а в
партиции `zb_storage` (`0x1FB000`…`0x1FF000`, 16 КБ; raw-бэкап `0x0099` — это
`nvs` + `zb_storage`, 40 КБ). Прошивка сама NVRAM не стирает
(`zb_set_nvram_erase_at_start(0)` в `main/zb_ncp.cpp`), поэтому обычное
обновление сохраняет сеть и сопряжённые устройства:

| Чем прошивать | Что пишется | Сеть |
|---|---|---|
| `idf.py app-flash` или `esptool write_flash 0x20000 build/esp-coordinator.bin` | только app | сохраняется |
| `idf.py flash` | bootloader, partition table, otadata, app (`0x0`, `0x8000`, `0xF000`, `0x20000`) | сохраняется |
| `esptool write_flash 0x0 binaries/factory-h2.bin` | слитый образ целиком (~740 КБ) | сохраняется: `nvs` на `0x9000` затирается 0xFF (там только флаг отложенного restore), а `zb_storage` не задевается |
| веб-флешер (<https://install.busware.de/zboss/>, `html/`) | полный `eraseFlash()` перед записью: для USB-координатора esp-web-tools не опознаёт «ту же прошивку» (Improv нет), а в `html/manifest.json` нет `new_install_prompt_erase` | **стирается** |
| `idf.py erase-flash` / `esptool erase_flash` | весь чип | **стирается** |
| `NCP_RESET` options 1/2 (factory reset из Z2M) | `zb_storage` (+`nvs` при `options=2`) | **стирается** — это и есть явный factory reset |

Если веб-флешер всё-таки показывает диалог «Erase device?» — снимите галочку,
тогда запись пойдёт без стирания. Радио в любом случае перезагружается, так что
Z2M на несколько секунд теряет NCP и может потребовать переподключения — на
сохранность сети это не влияет.

Перед прошивкой со стиранием (веб-флешер, `erase-flash`) снимите свежий
`coordinator_backup.json`: после стирания чип поднимется factory-new, и
стандартный Z2M сформирует новую сеть (устройства придётся сопрягать заново),
а образ `ghcr.io/tostmann/zigbee2mqtt-esp32` восстановит raw-снапшот
автоматически. Бэкап должен быть свежим, иначе end-device отвергнут
координатора по replay-protection (см. [ZIGBEE2MQTT.md](ZIGBEE2MQTT.md)).

Не прошивайте поверх работающей сети сборку с другой раскладкой разделов
(другим адресом `zb_storage`): данные останутся на старом месте, ZBOSS
прочитает пустую партицию и стартует factory-new.

## Экспериментальные варианты

- **Wi-Fi-коексистенция** (ветка `wifi-coex`, только C6): координатор сам подключается к Wi-Fi и отдаёт NCP по TCP `:6638` (провижининг Improv, mDNS `esp-zboss-coord.local`). Одно радио на Wi-Fi+Zigbee — нестабильно по оценке Espressif, бэкап по TCP деградирован. Не для продакшна.
- **Гейтвей S3+H2** (плата Espressif ESP Thread BR / Zigbee Gateway): H2 гоняет NCP, S3 мостит в TCP `:2329` по Ethernet/Wi-Fi; S3 сам перепрашивает H2 при несовпадении MD5. См. [tostmann/cdc2net](https://github.com/tostmann/cdc2net).

## История фиксов

Кратко (подробности — `git log`, старые issue `andryblack` — в [LEGACY_ANDRYBLACK_ISSUES.md](LEGACY_ANDRYBLACK_ISSUES.md)):

- v1.3.x — UART-транспорт, XIAO (антенна/RF-switch), NCP_RESET: ответом считается boot-ready кадр после ребута (раньше «OK» до ребута губил трафик хоста); фикс фриза USB-phy; полноспековый ответ `NWK_FORMATION`; snapshot-бэкапи.
- v1.2.x — структурированный бэкап + гибридный restore; hardening: OOB в APSDE confirm, underflow `packet_len<7` в парсере, мьютексы на слоты, `memcpy` вместо невыровненных доступов, round-trip SET/GET extended PAN ID.
- v1.1.x — NVRAM-бэкап/restore, фикс холоднобутовой гонки panID/канал (z2m затирал сеть при несовпадении), отложенный factory-reset, Tuya Simple_Desc, 200 узлов, TX-мощность, permit join.
