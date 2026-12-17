#include "radio_backup.h"

#include <stdatomic.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "radio_diag.h"
#include "radio_reset.h"
#include "tcp_bridge.h"
#include "uart_link.h"

static const char *TAG = "radio_bkp";

/* ZBOSS NCP commands used by backup/restore (see radio/main/commands_list.h). */
#define NCP_CMD_GET_NETWORK_BACKUP      0x0099
#define NCP_CMD_RESTORE_NETWORK         0x009A
#define NCP_CMD_GET_STRUCTURED_BACKUP   0x009B
#define NCP_CMD_GET_DIAGNOSTICS         0x009E

#define NCP_PACKET_TYPE 0x06
#define NCP_FLAGS_MASK  0xC0

#define NCP_RX_BUF_SIZE   2048
#define NCP_RESP_BUF_SIZE 1200
#define NCP_REQ_TIMEOUT_MS 5000
#define NCP_DIAG_TIMEOUT_MS 1500
#define NCP_MAX_ARGS       136 /* 8-byte header + 128-byte chunk */

typedef struct {
    SemaphoreHandle_t lock;
    SemaphoreHandle_t tx_lock;
    SemaphoreHandle_t resp_sem;

    uint8_t rx[NCP_RX_BUF_SIZE];
    size_t rx_len;

    uint8_t host_seq;
    uint8_t recv_seq;
    uint8_t next_tsn;

    bool waiting;
    uint16_t expect_cmd;
    uint8_t expect_tsn;

    uint8_t resp[NCP_RESP_BUF_SIZE];
    size_t resp_len;
    bool resp_ready;
} ncp_ctx_t;

static ncp_ctx_t s_ctx;
static bool s_ctx_ready;
static atomic_bool s_busy;

static uint8_t crc8_koop(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xFF;
    while (len--) {
        crc ^= *data++;
        for (int i = 0; i < 8; i++) {
            crc = (crc & 1) ? (uint8_t)((crc >> 1) ^ 0xB2) : (uint8_t)(crc >> 1);
        }
    }
    return (uint8_t)~crc;
}

static uint16_t crc16_kermit(const uint8_t *data, size_t len)
{
    uint16_t crc = 0x0000;
    while (len--) {
        crc ^= *data++;
        for (int i = 0; i < 8; i++) {
            crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0x8408) : (uint16_t)(crc >> 1);
        }
    }
    return crc;
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static esp_err_t ctx_ensure(void)
{
    if (s_ctx_ready) {
        return ESP_OK;
    }
    s_ctx.lock = xSemaphoreCreateMutex();
    s_ctx.tx_lock = xSemaphoreCreateMutex();
    s_ctx.resp_sem = xSemaphoreCreateBinary();
    if (s_ctx.lock == NULL || s_ctx.tx_lock == NULL || s_ctx.resp_sem == NULL) {
        if (s_ctx.lock != NULL) {
            vSemaphoreDelete(s_ctx.lock);
            s_ctx.lock = NULL;
        }
        if (s_ctx.tx_lock != NULL) {
            vSemaphoreDelete(s_ctx.tx_lock);
            s_ctx.tx_lock = NULL;
        }
        if (s_ctx.resp_sem != NULL) {
            vSemaphoreDelete(s_ctx.resp_sem);
            s_ctx.resp_sem = NULL;
        }
        return ESP_ERR_NO_MEM;
    }
    s_ctx_ready = true;
    return ESP_OK;
}

static bool busy_acquire(void)
{
    bool expected = false;
    return atomic_compare_exchange_strong(&s_busy, &expected, true);
}

static void busy_release(void)
{
    atomic_store(&s_busy, false);
}

bool radio_backup_busy(void)
{
    return atomic_load(&s_busy);
}

static void ncp_send_ack(ncp_ctx_t *c, uint8_t ack_seq)
{
    uint8_t frame[7];
    frame[0] = 0xDE;
    frame[1] = 0xAD;
    frame[2] = 5;
    frame[3] = 0;
    frame[4] = NCP_PACKET_TYPE;
    frame[5] = (uint8_t)(0xC1 | ((ack_seq & 0x03) << 4));
    frame[6] = crc8_koop(&frame[2], 4);

    xSemaphoreTake(c->tx_lock, portMAX_DELAY);
    uart_link_write(frame, (int)sizeof(frame));
    xSemaphoreGive(c->tx_lock);
}

static void ncp_handle_frame(ncp_ctx_t *c, const uint8_t *f, size_t frame_len)
{
    (void)frame_len;
    const uint8_t flags = f[5];
    const uint16_t packet_len = (uint16_t)(f[2] | (f[3] << 8));
    const bool is_ack = (flags & 0x01) != 0;
    const bool is_nack = (flags & 0x02) != 0;
    const uint8_t seq = (uint8_t)((flags >> 2) & 0x03);

    /* The host mirrors the last device sequence in its outgoing frames. */
    xSemaphoreTake(c->lock, portMAX_DELAY);
    c->recv_seq = seq;
    xSemaphoreGive(c->lock);

    if (is_nack) {
        ESP_LOGW(TAG, "radio NACK (ack_seq=%u)", (unsigned)((flags >> 4) & 0x03));
        return;
    }
    if (is_ack && packet_len == 5) {
        return;
    }
    if (packet_len <= 5) {
        return;
    }

    /* ACK every device data frame, as the reference host does, even if its
     * payload CRC turns out bad: the radio's flow control depends on it. */
    ncp_send_ack(c, seq);

    const uint8_t *payload = f + 9;
    const size_t plen = (size_t)packet_len - 7;
    const uint16_t expected_crc = (uint16_t)(f[7] | (f[8] << 8));
    if (crc16_kermit(payload, plen) != expected_crc) {
        ESP_LOGW(TAG, "RX payload CRC16 mismatch, dropping frame");
        return;
    }
    if (plen < 5 || payload[1] != 1) { /* must be a RESPONSE */
        return;
    }

    const uint16_t cmd = (uint16_t)(payload[2] | (payload[3] << 8));
    const uint8_t tsn = payload[4];
    const size_t blen = plen - 5;
    if (blen > sizeof(c->resp)) {
        ESP_LOGW(TAG, "response (cmd=0x%04x, %u B) too large", (unsigned)cmd,
                 (unsigned)blen);
        return;
    }

    xSemaphoreTake(c->lock, portMAX_DELAY);
    if (c->waiting && c->expect_tsn == tsn && c->expect_cmd == cmd) {
        memcpy(c->resp, payload + 5, blen);
        c->resp_len = blen;
        c->resp_ready = true;
        c->waiting = false;
        xSemaphoreGive(c->resp_sem);
    }
    xSemaphoreGive(c->lock);
}

/* Runs in the UART RX task while the capture callback is installed. */
static void ncp_rx_cb(const uint8_t *data, size_t len, void *arg)
{
    ncp_ctx_t *c = arg;

    if (len > sizeof(c->rx)) {
        data += len - sizeof(c->rx);
        len = sizeof(c->rx);
        c->rx_len = 0;
    }
    if (c->rx_len + len > sizeof(c->rx)) {
        size_t drop = c->rx_len + len - sizeof(c->rx);
        if (drop >= c->rx_len) {
            c->rx_len = 0;
        } else {
            memmove(c->rx, c->rx + drop, c->rx_len - drop);
            c->rx_len -= drop;
        }
    }
    memcpy(c->rx + c->rx_len, data, len);
    c->rx_len += len;

    size_t pos = 0;
    while (pos + 2 <= c->rx_len) {
        if (c->rx[pos] != 0xDE || c->rx[pos + 1] != 0xAD) {
            pos++;
            continue;
        }
        if (c->rx_len - pos < 7) {
            break;
        }
        const uint8_t *f = c->rx + pos;
        if (crc8_koop(&f[2], 4) != f[6]) {
            pos += 2;
            continue;
        }
        const uint16_t packet_len = (uint16_t)(f[2] | (f[3] << 8));
        if (packet_len != 5 && packet_len < 7) {
            pos += 2;
            continue;
        }
        const size_t frame_len = (size_t)packet_len + 2;
        if (frame_len > sizeof(c->rx)) {
            pos += 2;
            continue;
        }
        if (c->rx_len - pos < frame_len) {
            break;
        }
        ncp_handle_frame(c, f, frame_len);
        pos += frame_len;
    }

    if (pos > 0) {
        memmove(c->rx, c->rx + pos, c->rx_len - pos);
        c->rx_len -= pos;
    }
}

static esp_err_t ncp_request(uint16_t cmd, const void *args, size_t arg_len,
                             const uint8_t **body, size_t *body_len,
                             uint32_t timeout_ms)
{
    if (arg_len > NCP_MAX_ARGS) {
        return ESP_ERR_INVALID_SIZE;
    }

    ncp_ctx_t *c = &s_ctx;
    /* Drop any stale wake-up from an earlier timed-out request. */
    xSemaphoreTake(c->resp_sem, 0);

    const size_t data_len = 5 + arg_len;
    const size_t total = 9 + data_len;
    const uint16_t packet_len = (uint16_t)(7 + data_len);
    uint8_t frame[14 + NCP_MAX_ARGS];

    xSemaphoreTake(c->lock, portMAX_DELAY);
    const uint8_t host_seq = c->host_seq;
    const uint8_t recv_seq = c->recv_seq;
    const uint8_t tsn = c->next_tsn;
    c->next_tsn = (uint8_t)((c->next_tsn + 1) & 0xFF);
    c->host_seq = (uint8_t)((host_seq + 1) & 0x03);
    c->expect_cmd = cmd;
    c->expect_tsn = tsn;
    c->resp_len = 0;
    c->resp_ready = false;
    c->waiting = true;
    xSemaphoreGive(c->lock);

    frame[0] = 0xDE;
    frame[1] = 0xAD;
    frame[2] = (uint8_t)(packet_len & 0xFF);
    frame[3] = (uint8_t)(packet_len >> 8);
    frame[4] = NCP_PACKET_TYPE;
    frame[5] = (uint8_t)(NCP_FLAGS_MASK | ((host_seq & 0x03) << 2) |
                         ((recv_seq & 0x03) << 4));
    frame[6] = crc8_koop(&frame[2], 4);

    uint8_t *data = frame + 9;
    data[0] = 0; /* protocol version */
    data[1] = 0; /* REQUEST */
    data[2] = (uint8_t)(cmd & 0xFF);
    data[3] = (uint8_t)(cmd >> 8);
    data[4] = tsn;
    if (arg_len > 0) {
        memcpy(data + 5, args, arg_len);
    }
    const uint16_t data_crc = crc16_kermit(data, data_len);
    frame[7] = (uint8_t)(data_crc & 0xFF);
    frame[8] = (uint8_t)(data_crc >> 8);

    xSemaphoreTake(c->tx_lock, portMAX_DELAY);
    const int sent = uart_link_write(frame, (int)total);
    xSemaphoreGive(c->tx_lock);
    if (sent != (int)total) {
        xSemaphoreTake(c->lock, portMAX_DELAY);
        c->waiting = false;
        xSemaphoreGive(c->lock);
        ESP_LOGE(TAG, "UART write failed (%d/%u)", sent, (unsigned)total);
        return ESP_FAIL;
    }

    if (xSemaphoreTake(c->resp_sem, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        xSemaphoreTake(c->lock, portMAX_DELAY);
        c->waiting = false;
        c->resp_ready = false;
        xSemaphoreGive(c->lock);
        ESP_LOGW(TAG, "NCP request 0x%04x timed out", (unsigned)cmd);
        return ESP_ERR_TIMEOUT;
    }

    xSemaphoreTake(c->lock, portMAX_DELAY);
    const bool ready = c->resp_ready;
    const size_t len = c->resp_len;
    xSemaphoreGive(c->lock);
    if (!ready) {
        return ESP_FAIL;
    }
    if (body != NULL) {
        *body = c->resp;
    }
    if (body_len != NULL) {
        *body_len = len;
    }
    return ESP_OK;
}

static esp_err_t session_begin(void)
{
    memset(&s_ctx.rx, 0, sizeof(s_ctx.rx));
    s_ctx.rx_len = 0;
    s_ctx.host_seq = 0;
    s_ctx.recv_seq = 0;
    s_ctx.next_tsn = 1;
    s_ctx.waiting = false;
    s_ctx.expect_cmd = 0;
    s_ctx.expect_tsn = 0;
    s_ctx.resp_len = 0;
    s_ctx.resp_ready = false;
    while (xSemaphoreTake(s_ctx.resp_sem, 0) == pdTRUE) {
    }

    esp_err_t err = tcp_bridge_maintenance_begin();
    if (err != ESP_OK) {
        return err;
    }
    err = uart_link_capture_start(ncp_rx_cb, &s_ctx);
    if (err != ESP_OK) {
        tcp_bridge_maintenance_end();
        return err;
    }
    return ESP_OK;
}

static void session_end(void)
{
    uart_link_capture_stop();
    tcp_bridge_maintenance_end();
}

static bool parse_structured(const uint8_t *body, size_t len,
                             radio_backup_info_t *info)
{
    if (len < 10 || body[1] != 0) {
        return false;
    }
    const uint8_t *img = body + 2;
    const size_t ilen = len - 2;
    if (ilen < 8 || memcmp(img, "ZBSB", 4) != 0 || img[4] != 1) {
        return false;
    }
    const uint16_t plen = (uint16_t)(img[6] | (img[7] << 8));
    if ((size_t)8 + plen > ilen) {
        return false;
    }

    const uint8_t *p = img + 8;
    const uint8_t *end = p + plen;
    while (p + 3 <= end) {
        const uint8_t tag = *p++;
        const uint16_t tlen = (uint16_t)(p[0] | (p[1] << 8));
        p += 2;
        if (p + tlen > end) {
            break;
        }
        switch (tag) {
        case 0x01: /* PAN ID */
            if (tlen >= 2) {
                info->pan_id = (uint16_t)(p[0] | (p[1] << 8));
                info->has_pan_id = true;
            }
            break;
        case 0x02: /* extended PAN ID */
            if (tlen >= 8) {
                memcpy(info->extended_pan_id, p, 8);
                info->has_extended_pan_id = true;
            }
            break;
        case 0x03: /* channel */
            if (tlen >= 1) {
                info->channel = p[0];
                info->has_channel = true;
            }
            break;
        case 0x04: /* NWK update id */
            if (tlen >= 1) {
                info->nwk_update_id = p[0];
                info->has_nwk_update_id = true;
            }
            break;
        case 0x05: /* coordinator IEEE */
            if (tlen >= 8) {
                memcpy(info->coordinator_ieee, p, 8);
                info->has_coordinator_ieee = true;
            }
            break;
        case 0x06: /* NWK key */
            if (tlen >= 16) {
                memcpy(info->network_key, p, 16);
                info->has_network_key = true;
            }
            break;
        case 0x07: /* NWK key sequence */
            if (tlen >= 1) {
                info->network_key_seq = p[0];
                info->has_network_key_seq = true;
            }
            break;
        case 0x08: /* NWK frame counter */
            if (tlen >= 4) {
                info->frame_counter = get_le32(p);
                info->has_frame_counter = true;
            }
            break;
        case 0x10: /* device table: N x 16-byte records */
            for (size_t i = 0; i + 16 <= tlen &&
                               info->device_count < RADIO_BACKUP_MAX_DEVICES;
                 i += 16) {
                radio_backup_device_t *d = &info->devices[info->device_count++];
                memcpy(d->ieee, p + i, 8);
                d->nwk_address = (uint16_t)(p[i + 8] | (p[i + 9] << 8));
            }
            break;
        default:
            break;
        }
        p += tlen;
    }
    info->valid = true;
    return true;
}

esp_err_t radio_backup_read(uint8_t *raw, size_t raw_cap, radio_backup_info_t *info)
{
    if (raw == NULL || raw_cap < RADIO_BACKUP_RAW_SIZE) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (info != NULL) {
        memset(info, 0, sizeof(*info));
    }
    if (!busy_acquire()) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = ctx_ensure();
    if (err != ESP_OK) {
        busy_release();
        return err;
    }

    err = session_begin();
    if (err != ESP_OK) {
        busy_release();
        return err;
    }

    /* Optional structured identity (PAN, channel, key, devices). A failure
     * here is non-fatal: the raw NVRAM image is the authoritative restore
     * source and the backup still works without metadata. */
    if (info != NULL) {
        const uint8_t *body = NULL;
        size_t blen = 0;
        esp_err_t serr = ncp_request(NCP_CMD_GET_STRUCTURED_BACKUP, NULL, 0,
                                     &body, &blen, NCP_REQ_TIMEOUT_MS);
        if (serr == ESP_OK) {
            if (!parse_structured(body, blen, info)) {
                ESP_LOGW(TAG, "structured backup metadata unavailable");
                memset(info, 0, sizeof(*info));
            }
        } else {
            ESP_LOGW(TAG, "GET_STRUCTURED_BACKUP: %s", esp_err_to_name(serr));
        }
    }

    uint32_t offset = 0;
    while (offset < RADIO_BACKUP_RAW_SIZE) {
        uint8_t args[4];
        put_le32(args, offset);
        const uint8_t *body = NULL;
        size_t blen = 0;
        err = ncp_request(NCP_CMD_GET_NETWORK_BACKUP, args, sizeof(args),
                          &body, &blen, NCP_REQ_TIMEOUT_MS);
        if (err != ESP_OK) {
            break;
        }
        if (blen < 10) {
            err = ESP_FAIL;
            break;
        }
        if (body[1] != 0) {
            ESP_LOGW(TAG, "GET_NETWORK_BACKUP refused (status=%u)",
                     (unsigned)body[1]);
            err = ESP_ERR_NOT_FOUND;
            break;
        }
        const uint32_t declared_total = get_le32(body + 2);
        const uint32_t chunk = get_le32(body + 6);
        if (offset == 0 && declared_total != RADIO_BACKUP_RAW_SIZE) {
            ESP_LOGE(TAG, "backup total %lu != expected %u",
                     (unsigned long)declared_total, (unsigned)RADIO_BACKUP_RAW_SIZE);
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
        if (chunk == 0 || chunk > RADIO_BACKUP_CHUNK_SIZE ||
            chunk > blen - 10 || offset + chunk > RADIO_BACKUP_RAW_SIZE) {
            ESP_LOGE(TAG, "bad backup chunk at offset %lu: len=%lu blen=%u",
                     (unsigned long)offset, (unsigned long)chunk, (unsigned)blen);
            err = ESP_FAIL;
            break;
        }
        memcpy(raw + offset, body + 10, chunk);
        offset += chunk;
    }

    session_end();
    busy_release();
    if (err == ESP_OK && offset != RADIO_BACKUP_RAW_SIZE) {
        err = ESP_FAIL;
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "backup read complete: %u bytes raw%s",
                 (unsigned)RADIO_BACKUP_RAW_SIZE,
                 (info != NULL && info->valid) ? " + structured" : "");
    }
    return err;
}

esp_err_t radio_backup_restore(const uint8_t *raw, size_t len)
{
    if (raw == NULL || len != RADIO_BACKUP_RAW_SIZE) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (!busy_acquire()) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = ctx_ensure();
    if (err != ESP_OK) {
        busy_release();
        return err;
    }

    err = session_begin();
    if (err != ESP_OK) {
        busy_release();
        return err;
    }

    bool attempted = false;
    for (uint32_t offset = 0; offset < RADIO_BACKUP_RAW_SIZE;
         offset += RADIO_BACKUP_CHUNK_SIZE) {
        const size_t chunk = (RADIO_BACKUP_RAW_SIZE - offset) < RADIO_BACKUP_CHUNK_SIZE
                                 ? (RADIO_BACKUP_RAW_SIZE - offset)
                                 : RADIO_BACKUP_CHUNK_SIZE;
        uint8_t args[8 + RADIO_BACKUP_CHUNK_SIZE];
        put_le32(args, offset);
        put_le32(args + 4, RADIO_BACKUP_RAW_SIZE);
        memcpy(args + 8, raw + offset, chunk);

        const uint8_t *body = NULL;
        size_t blen = 0;
        attempted = true;
        err = ncp_request(NCP_CMD_RESTORE_NETWORK, args, 8 + chunk,
                          &body, &blen, NCP_REQ_TIMEOUT_MS);
        if (err != ESP_OK) {
            break;
        }
        if (blen < 2 || body[1] != 0) {
            ESP_LOGW(TAG, "RESTORE_NETWORK rejected at offset %lu (status=%u)",
                     (unsigned long)offset,
                     (unsigned)(blen >= 2 ? body[1] : 0xFF));
            err = ESP_ERR_INVALID_ARG;
            break;
        }
    }

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "restore complete, waiting for radio reboot");
        /* The radio schedules its reboot in 1 s after the final chunk. Keep
         * the passthrough closed across that window so Z2M reconnects to the
         * freshly booted coordinator, not the one mid-restart. */
        vTaskDelay(pdMS_TO_TICKS(2500));
        session_end();
    } else {
        /* Stop capture first, but keep TCP rejected while resetting the radio:
         * a failed mid-session restore may have dirtied flash on the legacy
         * low-heap path; a clean reboot is the safe exit. */
        uart_link_capture_stop();
        if (attempted) {
            radio_reset_request();
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        tcp_bridge_maintenance_end();
    }

    busy_release();
    return err;
}

esp_err_t radio_ncp_diag_poll(radio_diag_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    /* Best-effort health probe: never take the link away from a connected
     * host (Zigbee2MQTT). A host connecting in the tiny window between this
     * check and maintenance_begin gets dropped and reconnects -- the poll
     * runs every 30 s, so the disturbance is negligible. */
    if (tcp_bridge_connected()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!busy_acquire()) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = ctx_ensure();
    if (err != ESP_OK) {
        busy_release();
        return err;
    }

    err = session_begin();
    if (err == ESP_OK) {
        const uint8_t *body = NULL;
        size_t blen = 0;
        err = ncp_request(NCP_CMD_GET_DIAGNOSTICS, NULL, 0, &body, &blen,
                          NCP_DIAG_TIMEOUT_MS);
        if (err == ESP_OK) {
            /* generic_response_t (category + status) + diag_resp_t (23 B). */
            if (blen < 2 + 23) {
                err = ESP_ERR_INVALID_RESPONSE;
            } else if (body[1] != 0) {
                ESP_LOGW(TAG, "GET_DIAGNOSTICS refused (status=%u)",
                         (unsigned)body[1]);
                err = ESP_ERR_INVALID_RESPONSE;
            } else {
                const uint8_t *p = body + 2;
                out->uptime_sec     = get_le32(p);
                out->min_free_heap  = get_le32(p + 4);
                out->host_rx_bytes  = get_le32(p + 8);
                out->ncp_tx_bytes   = get_le32(p + 12);
                out->ncp_tx_drops   = get_le32(p + 16);
                out->reset_reason   = p[20];
                out->safe_mode      = p[21];
                out->boot_fail_count = p[22];
                out->zboss_alive    = p[23];
                out->net_state      = p[24];
                out->valid = true;
            }
        }
        session_end();
    }

    busy_release();
    return err;
}
