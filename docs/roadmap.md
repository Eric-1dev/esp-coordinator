# Roadmap — отложенные идеи

Сводка идей по итогам аудита кода (декабрь 2026). Реализовано в этот заход:
HTTP-авторизация, WebSocket-статус, mDNS + `/metrics` (см.
`bridge/README.md`). Здесь — то, что отложено на потом, с заметками по
стоимости и рискам.

## Radio (ESP32-C6/H2, ZBOSS NCP)

### Дешёвые (код уже есть в `commands_list.h`, закомментирован)

1. ~~**Permit-join indication хосту.**~~ ✅ Реализовано (2026-12-17): в
   колбэке `PERMIT_JOIN_STATUS` (`radio/main/zb_ncp.cpp`) отправляется
   indication `NWK_PERMIT_JOINING` `0x0404` с payload = duration u8
   (0 = окно закрыто). Текущий host её игнорирует (нет дескриптора
   indication в `zh/commands.ts` → пустой payload), так что изменение
   обратно совместимо. ⚠ Проверить на железе: Z2M-форк должен получить
   indication по таймауту permit-join окна.
2. ~~**`ZDO_GET_STATS` (0x0213).**~~ ✅ Реализовано (2026-12-17): delayed-команда,
   снапшот MAC+ZDO-счётчиков (78 байт ответа, формат = спека v1.5 §3.5.3.18 =
   парсер zigbee-herdsman). Параметр `cleanup` не просто принимается, а реально
   очищает ZDO-счётчики: вызывается внутренняя (глобально экспортированная,
   верифицирована дизассемблированием) `zdo_diagnostics_get_stats(cb, len)`,
   где len=144 включает очистку 40-байтного блока ZDO-счётчиков после копии —
   публичная обёртка `zb_zcl_diagnostics_sync_counters` жёстко шлёт 143 и
   cleanup бы молча игнорировала. MAC-счётчики (периодные и PTA-хвост) не
   сбрасываются — так же ведёт себя и библиотека. ⚠ Требует проверки на
   железе: снапшот при активной сети, cleanup=1 сбрасывает счётчики ZDO.
   Известный host (zigbee-herdsman) команду определяет, но пока не шлёт.
3. ~~**Install codes (SECUR 0x0501–0x051a).**~~ ✅ Реализовано (2026-12-17):
   `SECUR_ADD_IC` 0x0502, `SECUR_DEL_IC` 0x0503, `SECUR_GET_IC_LIST` 0x0518,
   `SECUR_GET_IC_BY_IDX` 0x0519, `SECUR_REMOVE_ALL_IC` 0x051a — через родной
   ZBOSS API (`zb_secur_ic_add` / `*_req`), форматы проводов = спека v1.5
   §3.5.6. `SECUR_SET_LOCAL_IC`/`SECUR_GET_LOCAL_IC` (0x0501/0x050d) отвечают
   `GENERIC_NOT_IMPLEMENTED` после валидации длины — локальный IC осмыслен
   только для ZR/ZED, а firmware всегда ZC. TCLK-индикации (0x050e/0x050f) не
   отправляются. Политика install code осталась выключенной
   (`zb_set_installcode_policy(0)`) — команды только управляют таблицей.
   Нюанс: `GET_IC_LIST` отдаёт максимум 2 записи за вызов (56-байтовая
   внутренняя страница библиотеки, верифицировано дизассемблированием) —
   хост итерирует по `start_index`. ⚠ Требует проверки на железе: добавление
   IC с CRC, NOT_FOUND/CONVERSION_ERROR, пейджинг списка.
4. ~~**Key switch (0x0517).**~~ ✅ Реализовано (2026-12-17): immediate-команда,
   дёргает `zb_secur_nwk_key_switch_procedure(0)` (буфер стек выделяет сам) и
   отвечает GENERIC_OK сразу после запуска процедуры. ⚠ Требует проверки на
   железе: реальная ротация ключа в сети.
5. ~~**`NWK_PAN_ID_CONFLICT_*`.**~~ ✅ Реализовано (2026-12-17), частично:
   `0x042f`/`0x0430` (`zb_enable_panid_conflict_resolution` /
   `zb_enable_auto_...`, авто-вариант включает и обычный). По умолчанию
   resolution ВЫКЛЮЧЕН — хост включает сам командой. `0x041a`/`0x041b` не
   реализованы (спека их помечает «Not implemented», парсер хоста падает на
   неизвестных indication). ⚠ Требует проверки на железе: конфликт PAN ID
   от соседней сети.

### Средние по трудозатратам

6. ~~**Chunked device table в structured backup.**~~ ✅ Реализовано
   (2026-12-17), формат v2: таблица устройств — последовательность TLV
   `TAG_DEVICE_TABLE_CHUNK` `0x11` (до 32 записей по 16 байт на чанк, чанки
   склеиваются хостом по порядку прихода), лимит поднят 64→256 записей.
   Так как single-frame бюджет протокола ~2 КБ TX / ~1 КБ RX, full-size
   образы (~200 узлов ≈ 4.2 КБ) ходят по новым firmware-extension командам
   `GET_STRUCTURED_BACKUP_CHUNK` `0x009F` / `RESTORE_STRUCTURED_BACKUP_CHUNK`
   `0x00A0` (зеркала чанкового 0x0099/0x009A: offset u32 → total u32 +
   chunk_len u32 + data; restore накапливает в RAM и коммитит как 0x009C).
   Легаси 0x009B/0x009C не изменились (Z2M-форк не сломан): single-shot GET
   при переполнении бюджета обрезает хвостовые device-чанки и ставит
   `flags` bit0 (`FLAG_DEVICE_TABLE_TRUNCATED`). RESTORE/apply принимает
   v1+v2. `radio/html/zboss_backup.js` ходит по 0x009F с fallback на 0x009B.
   Синхронизированы `main/backup_structured.h` + `radio/html/zboss_backup.js`;
   Z2M-форк менять не потребовалось (structured-TLV там не парсится —
   backup() ходит по сырому NVRAM). ⚠ Проверить на железе: GET по 0x009F на
   сети ~200 узлов, чанковый restore 0x00A0, флаг truncation на legacy-пути.
7. ~~**Concentrator mode (0x042d/0x042e).**~~ ✅ Реализовано (2026-12-17):
   immediate-команды поверх `zb_start_concentrator_mode(radius, disc_time)` /
   `zb_stop_concentrator_mode()`. Payload START = radius u8 (0 = дефолт
   стека) + disc_time u32 LE (секунды между периодическими route discovery,
   0 = только app-driven); STOP — без payload. Wire-формат — зеркало
   ZBOSS API (отклонение от спеки задокументировано в `commands_impl.h`):
   ни zigpy-zboss, ни herdsman-адаптер команд не определяют, так что хост
   должен реализовать их сам. ⚠ Требует проверки на железе: many-to-one
   route discovery на сети с sleepy end devices, расход route-table.
8. **Green Power proxy.** `zb_zcl_green_power_cluster_handler` есть как
   заглушка, `ZB_ENABLE_ZGP` включён, NCP-команд нет. Нишево, но фича
   уникальная.
9. ~~**`PARENT_LOST_IND` / rejoin-уведомления (0x0420).**~~ ✅ Реализовано
   (2026-12-17): каждый `ZB_NLME_STATUS_INDICATION` (parent link failure,
   source-route failure, table full, …) форвардится хосту как indication
   `PARENT_LOST_IND` `0x0420`, payload = nwk u16 LE + nlme_status u8 (коды —
   ZigBee NWK command status). Оба хоста безопасно игнорируют неизвестные
   indication (herdsman отдаёт пустой payload, zigpy-zboss дропает кадр
   целиком — проверено по `api.py frame_received`). Определения
   `NWK_REJOINED_IND`/`NWK_REJOIN_FAILED_IND` (0x0409/0x040a) в
   `commands_list.h` остались включёнными без эмиттера — ZBOSS-сигнала под
   них в esp-zigbee-lib нет; когда понадобится, добавлять по образцу
   permit-join/PARENT_LOST форвардов. ⚠ Проверить на железе: реальный
   NLME-статус при отвале роутера.

### Известные ограничения (не баги, но стоит помнить)

- TC link key не входит в structured backup.
- Два хоста одновременно к NCP не поддерживаются (это же и в bridge).
- `GET_NWK_KEYS` отдаёт фикцию.

## Bridge (ESP32-WROOM-32)

1. **Опрос радио `GET_DIAGNOSTICS` (0x009E) + статус на UI/ленте.** Мост умеет
   кадрировать NCP-кадры (`radio_reset.c`), радио отвечает diagnostics
   (uptime, heap, safe mode). Мост может опрашивать радио и показывать его
   здоровье на вкладке «Статус» + красить WS2812B при проблемах. Самая вкусная
   кросс-проектовая фича: лента, кнопки и эффекты уже есть, «умного» режима
   нет. ⚠ Осторожно с таймингами UART: опрос не должен мешать потоку NCP
   (AGENTS.md: не трогать буферы/приоритеты без веской причины).
2. **SNTP + wall-clock время в журнале событий.** События сейчас с uptime;
   реальное время сделало бы лог отладки удобнее. Дёшево
   (`esp_netif_sntp`), +NVS-поле для сервера времени.
3. **HTTPS/TLS.** Технически возможно, но образ подрастёт на несколько сотен
   КБ; при текущих ~0.92 МиБ и слоте 1472 КиБ впритык. Делать только если
   Basic-auth покажется недостаточно. Сертификаты — self-signed + доверие
   вручную, либо Let's Encrypt через DNS-01 (сложно для LAN-устройства).

## Что осознанно НЕ делаем (AGENTS.md)

- Буферы/приоритеты UART/TCP — потери там осознанные (Z2M перепосылает).
- Раскладки партиций (`bridge/partitions.csv`, `recovery/partitions_recovery.csv`).
- Новые HTTP-эндпоинты в recovery.