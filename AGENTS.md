# AGENTS.md

Инструкция для AI-агентов (и людей), работающих с этим репозиторием.

## Что это

Три независимых ESP-IDF проекта в одном репозитории:

| Проект | Чип | Суть |
|---|---|---|
| `radio/` | ESP32-C6/C5/H2 | ZBOSS NCP Zigbee-координатор для Zigbee2MQTT (`adapter: zboss`). C++ (`main/*.cpp`). Самый сложный и активный проект: протокол NCP, backup/restore NVRAM, перехват кадров (Tuya Simple_Desc workaround). |
| `bridge/` | ESP32-WROOM-32 | Мост `TCP:6638 ⇄ UART1` + веб-UI (Wi-Fi/IP config, OTA, captive portal). C (`main/*.c`). |
| `recovery/` | ESP32-WROOM-32 | Минимальное recovery-приложение для раздела `recovery_app` из `bridge/partitions.csv`: статус + OTA через веб. |

`bridge` и `recovery` разделяют железо (кнопка recovery на GPIO32) и живут в одной flash-раскладке, но собираются отдельно.

## Ключевые чтения перед работой

- `radio/README.md` — возможности, история фиксов, ограничения.
- `radio/ZIGBEE2MQTT.md` — что требует патченного Z2M.
- `bridge/README.md` — HTTP API, распиновка, процедура OTA и recovery.
- `docs/wiring.md`, `docs/troubleshooting.md`.
- Спека протокола: ZBOSS NCP Serial Protocol v1.5 (ссылка в `radio/README.md`).

## Сборка и проверка

- Инструмент: ESP-IDF (`idf.py`). Номер версии в `dependencies.lock`; окружение — `.vscode/settings.json` подпроектов.
- Собирать внутри соответствующего каталога: `idf.py build`. Не путать таргеты: radio — `esp32c6`/`esp32h2`/`esp32c5`, bridge/recovery — `esp32`.
- **Никогда не коммить `build/`** — он есть в каталогах (см. `.gitignore`), но каталоги `build/` не игнорированы глобально; не трогать и не «чистить» их без нужды.
- Быстрая проверка синтаксиса C++ radio: clangd-конфиг в `radio/.clangd`; `compile_commands.json` берётся из `radio/build/`.
- Ручное железо-тестирование (formation, pairing, backup) агентом недоступно — отмечай в ответе, что изменение требует проверки на железе.

## Конвенции и подводные камни

- **radio/** — критичный к гонкам и memory-safety код: обработка кадров от хоста и ZBOSS-таска идёт параллельно. История коммитов полна фиксов гонок/оверранов. Правила:
  - Все обращения к разделяемым слотам/таблицам — под мьютексом с атомарным take-and-clear (см. `main/protocol.cpp`).
  - Неравные доступы 16/32 бит — только через `memcpy`.
  - Все проверки длин кадров: валидировать `packet_len` до любых вычислений смещений (исторические underflow → крахи).
  - NCP_RESET: ответом считается boot-ready кадр после ребута, а не «OK» до него — не регрессировать (см. `radio/README.md`, v1.3.x).
  - Изменения протокола согласовывать с host-сторой: `zigbee2mqtt` `adapter:zboss` / `zigpy-zboss`, а также JS-парсером `radio/html/zboss_backup.js` (он дублирует логику backup-формата — держи синхронно).
- **Формат бэкапа** — гибридный: структурированный TLV (`'ZBSB'`, v1, `main/backup_structured.h`) + сырой NVRAM. Меняя одно, проверяй совместимость с Z2M.
- **bridge/** — простой код на C, стиль «файл + заголовок» (`settings.c/h`, `web_ui.c/h`...). HTTP API формы — `application/x-www-form-urlencoded`, не JSON (кроме чтения). Веб-фронтенд: `main/web/{index.html,app.js,style.css}` — вшивается в бинарник (см. `app.js.S` и т.п. в build), без CDN; при изменении фронта перезапускай `idf.py build`.
- **recovery/** — минимальный; не раздувать: раздел ограничен, UI — только статус и OTA.
- README внутри подпроектов местами содержат актуальные нюансы (порции, ограничения OTA ~0.92 МБ, правила прошивки бутлоадера) — сверяйся с ними и **обновляй их** при изменении поведения/API.
- Документация частично на русском; пиши README/комментарии в том же стиле.

## Что НЕ делать

- Не менять раскладку `bridge/partitions.csv` / `recovery/partitions_recovery.csv` без явной просьбы — это ломает OTA и recovery-механику у существующих установок.
- Не «улучшать» поток UART/TCP (буферы, приоритеты задач, affinity) без веской причины: потери при переполнении — осознанный дизайн (Z2M перепосылает).
- Не добавлять новые HTTP-эндпоинты в recovery.

## Типичные задачи агента

- Новая фича в web UI bridge: `bridge/main/web_ui.c` (+ route в таблицу `httpd_uri` ~строка 792) + `bridge/main/web/app.js`/`index.html`. Сначала статус/списки — расширяй `status_get`.
- Новый NCP-команд в radio: `main/commands_list.h`, `main/commands_impl.h`, `main/commands_helpers.h`, статусы в `main/statuses.h`.
- Изменения backup: `main/backup_structured.h` + JS-парсер `radio/html/zboss_backup.js` одновременно.

## Git

- История короткая, форк живого upstream (см. `radio/README.md` секцию «Recent Fixes»). Оригинал `andryblack/esp-coordinator` — архив; вопросы по старым issue — `radio/LEGACY_ANDRYBLACK_ISSUES.md`.
- Коммиты — короткие повествовательные строки на английском, как в существующей истории.
