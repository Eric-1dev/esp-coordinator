#include "web_ui.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "events.h"
#include "ntp.h"
#include "radio_backup.h"
#include "radio_diag.h"
#include "radio_reset.h"
#include "settings.h"
#include "stats.h"
#include "strip_led.h"
#include "tcp_bridge.h"
#include "uart_link.h"
#include "wifi_mgr.h"

#include "mbedtls/base64.h"
#include "psa/crypto.h"

static const char *TAG = "web";

#define BODY_MAX 768

extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");
extern const uint8_t style_css_start[] asm("_binary_style_css_start");
extern const uint8_t style_css_end[] asm("_binary_style_css_end");
extern const uint8_t app_js_start[] asm("_binary_app_js_start");
extern const uint8_t app_js_end[] asm("_binary_app_js_end");
extern const uint8_t login_html_start[] asm("_binary_login_html_start");
extern const uint8_t login_html_end[] asm("_binary_login_html_end");

/* ------------------------------------------------------------------ */
/* Small JSON writer                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    bool ok;
} jw_t;

static void jw_init(jw_t *w, char *buf, size_t cap)
{
    w->buf = buf;
    w->cap = cap;
    w->len = 0;
    w->ok = true;
    if (cap > 0) {
        buf[0] = '\0';
    }
}

static void jw_raw(jw_t *w, const char *s)
{
    size_t n = strlen(s);
    if (!w->ok || w->len + n >= w->cap) {
        w->ok = false;
        return;
    }
    memcpy(w->buf + w->len, s, n + 1);
    w->len += n;
}

static void jw_printf(jw_t *w, const char *fmt, ...)
{
    if (!w->ok) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(w->buf + w->len, w->cap - w->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= w->cap - w->len) {
        w->ok = false;
        return;
    }
    w->len += (size_t)n;
}

static void jw_string(jw_t *w, const char *s)
{
    jw_raw(w, "\"");
    if (!w->ok) {
        return;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        switch (*p) {
        case '"':
            jw_raw(w, "\\\"");
            break;
        case '\\':
            jw_raw(w, "\\\\");
            break;
        case '\n':
            jw_raw(w, "\\n");
            break;
        case '\r':
            jw_raw(w, "\\r");
            break;
        case '\t':
            jw_raw(w, "\\t");
            break;
        default:
            if (*p < 0x20) {
                jw_printf(w, "\\u%04x", *p);
            } else {
                char one[2] = { (char)*p, '\0' };
                jw_raw(w, one);
            }
            break;
        }
        if (!w->ok) {
            return;
        }
    }
    jw_raw(w, "\"");
}

static esp_err_t send_json(httpd_req_t *req, const char *status, jw_t *w)
{
    if (!w->ok) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"internal buffer overflow\"}");
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, w->buf, (ssize_t)w->len);
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *msg)
{
    char buf[256];
    jw_t w;
    jw_init(&w, buf, sizeof(buf));
    jw_raw(&w, "{\"ok\":false,\"error\":");
    jw_string(&w, msg);
    jw_raw(&w, "}");
    return send_json(req, status, &w);
}

static esp_err_t send_ok(httpd_req_t *req)
{
    char buf[32];
    jw_t w;
    jw_init(&w, buf, sizeof(buf));
    jw_raw(&w, "{\"ok\":true}");
    return send_json(req, "200 OK", &w);
}

/* ------------------------------------------------------------------ */
/* Radio backup/restore over the bridge UART                           */
/* ------------------------------------------------------------------ */

static bool auth_check(httpd_req_t *req);

#define RADIO_RESTORE_BODY_MAX (128u * 1024u)

static esp_err_t send_cstr_chunk(httpd_req_t *req, const char *s)
{
    return httpd_resp_send_chunk(req, s, (ssize_t)strlen(s));
}

static void hex_encode(const uint8_t *src, size_t len, char *dst)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        dst[i * 2] = digits[src[i] >> 4];
        dst[i * 2 + 1] = digits[src[i] & 0x0F];
    }
    dst[len * 2] = '\0';
}

static esp_err_t radio_backup_get(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }
    if (radio_backup_busy()) {
        return send_error(req, "409 Conflict", "Радио уже занято операцией");
    }

    uint8_t *raw = malloc(RADIO_BACKUP_RAW_SIZE);
    if (raw == NULL) {
        return send_error(req, "500 Internal Server Error", "Нет памяти для резервной копии");
    }

    radio_backup_info_t info;
    esp_err_t err = radio_backup_read(raw, RADIO_BACKUP_RAW_SIZE, &info);
    if (err != ESP_OK) {
        free(raw);
        ESP_LOGW(TAG, "radio backup failed: %s", esp_err_to_name(err));
        if (err == ESP_ERR_INVALID_STATE) {
            return send_error(req, "409 Conflict", "Радио уже занято операцией");
        }
        if (err == ESP_ERR_NOT_FOUND) {
            return send_error(req, "409 Conflict",
                              "Радио не в сети: резервная копия недоступна");
        }
        if (err == ESP_ERR_TIMEOUT) {
            return send_error(req, "504 Gateway Timeout", "Радио не отвечает");
        }
        return send_error(req, "500 Internal Server Error",
                          "Не удалось прочитать NVRAM радио");
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition",
                       "attachment; filename=\"coordinator_backup.json\"");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    esp_err_t rc = send_cstr_chunk(req,
        "{\n"
        "  \"metadata\": {\n"
        "    \"format\": \"zigpy/open-coordinator-backup\",\n"
        "    \"version\": 1,\n"
        "    \"source\": \"esp-coordinator-bridge\",\n"
        "    \"internal\": { \"date\": \"1970-01-01T00:00:00.000Z\" }\n"
        "  },\n"
        "  \"stack_specific\": {\n"
        "    \"zboss\": {\n"
        "      \"raw_nvram\": \"");

    /* 768 input bytes -> 1024 base64 chars, keeping each chunk a multiple
     * of 3 bytes so the stream is one continuous valid base64 string. */
    char enc[1030];
    for (size_t off = 0; rc == ESP_OK && off < RADIO_BACKUP_RAW_SIZE;) {
        size_t n = RADIO_BACKUP_RAW_SIZE - off;
        if (n > 768) {
            n = 768;
        }
        size_t olen = 0;
        int brc = mbedtls_base64_encode((unsigned char *)enc, sizeof(enc), &olen,
                                        raw + off, n);
        if (brc != 0) {
            rc = ESP_FAIL;
            break;
        }
        rc = httpd_resp_send_chunk(req, enc, (ssize_t)olen);
        off += n;
    }
    if (rc == ESP_OK) {
        rc = send_cstr_chunk(req, "\"\n    }\n  }");
    }

    char part[256];
    if (rc == ESP_OK && info.valid) {
        if (info.has_coordinator_ieee) {
            char hex[17];
            hex_encode(info.coordinator_ieee, 8, hex);
            snprintf(part, sizeof(part), ",\n  \"coordinator_ieee\": \"%s\"", hex);
            rc = send_cstr_chunk(req, part);
        }
        if (rc == ESP_OK && info.has_pan_id) {
            snprintf(part, sizeof(part), ",\n  \"pan_id\": \"%04x\"",
                     (unsigned)info.pan_id);
            rc = send_cstr_chunk(req, part);
        }
        if (rc == ESP_OK && info.has_extended_pan_id) {
            char hex[17];
            hex_encode(info.extended_pan_id, 8, hex);
            snprintf(part, sizeof(part), ",\n  \"extended_pan_id\": \"%s\"", hex);
            rc = send_cstr_chunk(req, part);
        }
        if (rc == ESP_OK && info.has_nwk_update_id) {
            snprintf(part, sizeof(part), ",\n  \"nwk_update_id\": %u",
                     (unsigned)info.nwk_update_id);
            rc = send_cstr_chunk(req, part);
        }
        if (rc == ESP_OK) {
            rc = send_cstr_chunk(req, ",\n  \"security_level\": 5");
        }
        if (rc == ESP_OK && info.has_channel) {
            snprintf(part, sizeof(part),
                     ",\n  \"channel\": %u,\n  \"channel_mask\": [%u]",
                     (unsigned)info.channel, (unsigned)info.channel);
            rc = send_cstr_chunk(req, part);
        }
        if (rc == ESP_OK && info.has_network_key) {
            char keyhex[33];
            hex_encode(info.network_key, 16, keyhex);
            snprintf(part, sizeof(part),
                     ",\n  \"network_key\": {\n"
                     "    \"key\": \"%s\",\n"
                     "    \"sequence_number\": %u,\n"
                     "    \"frame_counter\": %lu\n"
                     "  }",
                     keyhex,
                     (unsigned)(info.has_network_key_seq ? info.network_key_seq : 0),
                     (unsigned long)(info.has_frame_counter ? info.frame_counter : 0));
            rc = send_cstr_chunk(req, part);
        }
        if (rc == ESP_OK) {
            rc = send_cstr_chunk(req, ",\n  \"devices\": [");
            for (size_t i = 0; rc == ESP_OK && i < info.device_count; i++) {
                char hex[17];
                hex_encode(info.devices[i].ieee, 8, hex);
                snprintf(part, sizeof(part),
                         "%s\n    {\"nwk_address\": \"%04x\", "
                         "\"ieee_address\": \"%s\", \"is_child\": true}",
                         i ? "," : "", (unsigned)info.devices[i].nwk_address, hex);
                rc = send_cstr_chunk(req, part);
            }
            if (rc == ESP_OK) {
                rc = send_cstr_chunk(req, "\n  ]");
            }
        }
    }

    if (rc == ESP_OK) {
        rc = send_cstr_chunk(req, "\n}\n");
    }
    if (rc == ESP_OK) {
        rc = httpd_resp_send_chunk(req, NULL, 0);
    }
    free(raw);
    return rc;
}

static esp_err_t radio_restore_post(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    /* The body may be abandoned on early errors; do not reuse this socket. */
    httpd_resp_set_hdr(req, "Connection", "close");

    if (radio_backup_busy()) {
        return send_error(req, "409 Conflict", "Радио уже занято операцией");
    }
    if (req->content_len <= 0) {
        return send_error(req, "400 Bad Request", "Пустой файл резервной копии");
    }
    if ((size_t)req->content_len > RADIO_RESTORE_BODY_MAX) {
        return send_error(req, "413 Payload Too Large", "Файл резервной копии слишком большой");
    }

    const size_t total = (size_t)req->content_len;
    uint8_t *body = malloc(total + 1);
    if (body == NULL) {
        return send_error(req, "500 Internal Server Error", "Нет памяти для загрузки");
    }

    size_t got_total = 0;
    int stalls = 0;
    while (got_total < total) {
        int got = httpd_req_recv(req, (char *)body + got_total, total - got_total);
        if (got == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++stalls >= 6) {
                break;
            }
            continue;
        }
        stalls = 0;
        if (got <= 0) {
            break;
        }
        got_total += (size_t)got;
    }
    if (got_total != total) {
        free(body);
        return send_error(req, "400 Bad Request", "Не удалось прочитать файл");
    }
    body[total] = '\0';

    uint8_t *decoded = NULL;
    const uint8_t *raw = body;

    size_t skip = 0;
    while (skip < total && (body[skip] == ' ' || body[skip] == '\t' ||
                            body[skip] == '\r' || body[skip] == '\n')) {
        skip++;
    }

    if (skip < total && body[skip] == '{') {
        const char *json = (const char *)body;
        const char *key = strstr(json, "\"raw_nvram\"");
        if (key == NULL) {
            free(body);
            return send_error(req, "422 Unprocessable Entity",
                              "В JSON нет stack_specific.zboss.raw_nvram");
        }
        const char *p = key + strlen("\"raw_nvram\"");
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
        }
        if (*p != ':') {
            free(body);
            return send_error(req, "422 Unprocessable Entity",
                              "Некорректный JSON резервной копии");
        }
        p++;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
        }
        if (*p != '"') {
            free(body);
            return send_error(req, "422 Unprocessable Entity",
                              "Некорректный raw_nvram в JSON");
        }
        p++;
        const char *end = strchr(p, '"');
        if (end == NULL || end == p) {
            free(body);
            return send_error(req, "422 Unprocessable Entity",
                              "Пустой или повреждённый raw_nvram");
        }

        decoded = malloc(RADIO_BACKUP_RAW_SIZE);
        if (decoded == NULL) {
            free(body);
            return send_error(req, "500 Internal Server Error", "Нет памяти для восстановления");
        }
        size_t olen = 0;
        int brc = mbedtls_base64_decode(decoded, RADIO_BACKUP_RAW_SIZE, &olen,
                                        (const unsigned char *)p, (size_t)(end - p));
        if (brc != 0 || olen != RADIO_BACKUP_RAW_SIZE) {
            free(decoded);
            free(body);
            return send_error(req, "422 Unprocessable Entity",
                              "Некорректный raw_nvram (ожидается 40 КБ)");
        }
        free(body);
        body = NULL;
        raw = decoded;
    } else if (total != RADIO_BACKUP_RAW_SIZE) {
        free(body);
        return send_error(req, "422 Unprocessable Entity",
                          "Нужен coordinator_backup.json или сырой .bin на 40 КБ");
    }

    ESP_LOGI(TAG, "radio restore requested (%u bytes raw NVRAM)",
             (unsigned)RADIO_BACKUP_RAW_SIZE);
    esp_err_t err = radio_backup_restore(raw, RADIO_BACKUP_RAW_SIZE);
    if (body != NULL) {
        free(body);
    }
    if (decoded != NULL) {
        free(decoded);
    }

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "radio restore failed: %s", esp_err_to_name(err));
        if (err == ESP_ERR_INVALID_STATE) {
            return send_error(req, "409 Conflict", "Радио уже занято операцией");
        }
        if (err == ESP_ERR_TIMEOUT) {
            return send_error(req, "504 Gateway Timeout",
                              "Радио не отвечает во время восстановления");
        }
        if (err == ESP_ERR_INVALID_ARG || err == ESP_ERR_INVALID_SIZE) {
            return send_error(req, "422 Unprocessable Entity",
                              "Радио отклонило образ резервной копии");
        }
        return send_error(req, "500 Internal Server Error",
                          "Не удалось восстановить резервную копию");
    }

    ESP_LOGI(TAG, "radio restore complete");
    return send_ok(req);
}

/* ------------------------------------------------------------------ */
/* Form body helpers                                                   */
/* ------------------------------------------------------------------ */

static int hexval(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static void url_decode(const char *src, size_t len, char *dst, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i < len && o + 1 < cap; i++) {
        char c = src[i];
        if (c == '+') {
            dst[o++] = ' ';
        } else if (c == '%' && i + 2 < len) {
            int hi = hexval(src[i + 1]);
            int lo = hexval(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[o++] = (char)((hi << 4) | lo);
                i += 2;
            } else {
                dst[o++] = c;
            }
        } else {
            dst[o++] = c;
        }
    }
    dst[o] = '\0';
}

static bool form_value(const char *body, const char *key, char *out, size_t cap)
{
    size_t klen = strlen(key);
    const char *p = body;

    while (p != NULL && *p != '\0') {
        const char *amp = strchr(p, '&');
        size_t seg = amp != NULL ? (size_t)(amp - p) : strlen(p);
        if (seg > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            url_decode(p + klen + 1, seg - klen - 1, out, cap);
            return true;
        }
        p = amp != NULL ? amp + 1 : NULL;
    }
    return false;
}

static bool form_flag(const char *body, const char *key)
{
    char tmp[8];
    if (!form_value(body, key, tmp, sizeof(tmp))) {
        return false;
    }
    return strcmp(tmp, "1") == 0 || strcmp(tmp, "true") == 0 || strcmp(tmp, "on") == 0;
}

static esp_err_t read_body(httpd_req_t *req, char *buf, size_t cap)
{
    if (req->content_len >= cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t total = 0;
    while (total < req->content_len) {
        int ret = httpd_req_recv(req, buf + total, req->content_len - total);
        if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (ret <= 0) {
            return ESP_FAIL;
        }
        total += (size_t)ret;
    }
    buf[total] = '\0';
    return ESP_OK;
}

static bool valid_ipv4(const char *s)
{
    esp_ip4_addr_t addr;
    return s != NULL && s[0] != '\0' && esp_netif_str_to_ip4(s, &addr) == ESP_OK;
}

/* ------------------------------------------------------------------ */
/* HTTP Basic authentication                                          */
/* ------------------------------------------------------------------ */

#define AUTH_COOKIE "bridge_sess"
#define AUTH_REALM  "Zigbee Bridge"

/* Cached credentials; empty user = authentication disabled. Loaded at
 * startup and updated by POST /api/auth (no reboot needed). */
static char s_auth_user[SETTINGS_USER_MAX + 1];
static char s_auth_pass[SETTINGS_PASSWORD_MAX + 1];

/* Complete Set-Cookie value, rebuilt when the password changes. The HTTP
 * server stores header strings by pointer, not by value: a stack buffer in
 * the handler would dangle by the time the response is written (observed as
 * an empty "Set-Cookie: " header). */
static char s_cookie_hdr[96];

/* Cache-busting id for the static assets: FNV-1a over the embedded css/js.
 * Derived from the bytes that are actually served, so any asset change
 * produces a new id even on incremental builds (the app descriptor's time
 * field is not refreshed in that case). */
static char s_build_id[17] = "dev";

static void build_id_init(void)
{
    uint32_t h = 2166136261u;
    const uint8_t *beg[2] = { style_css_start, app_js_start };
    const uint8_t *end[2] = { style_css_end, app_js_end };
    for (int p = 0; p < 2; p++) {
        for (const uint8_t *q = beg[p]; q < end[p]; q++) {
            h = (h ^ *q) * 16777619u;
        }
    }
    snprintf(s_build_id, sizeof(s_build_id), "%08x", (unsigned)h);
}

/* Session cookie value derived from the password: stateless, and old
 * cookies stop working as soon as the password changes. */
static void auth_session_token(const char *pass, char out[33])
{
    uint8_t hash[32];
    size_t hash_len = 0;
    if (psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)pass, strlen(pass),
                         hash, sizeof(hash), &hash_len) != PSA_SUCCESS ||
        hash_len != sizeof(hash)) {
        /* Should not happen; a zero hash keeps auth weak but working. */
        memset(hash, 0, sizeof(hash));
    }
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[i * 2] = hex[hash[i] >> 4];
        out[i * 2 + 1] = hex[hash[i] & 0x0F];
    }
    out[32] = '\0';
}

/* Rebuilds s_cookie_hdr after a credential change. */
static void auth_cookie_update(void)
{
    char token[33];
    auth_session_token(s_auth_pass, token);
    snprintf(s_cookie_hdr, sizeof(s_cookie_hdr),
             AUTH_COOKIE "=%s; Path=/; HttpOnly; SameSite=Strict", token);
}

static void auth_cache_load(void)
{
    /* PSA crypto is normally initialized by the Wi-Fi stack; this call is
     * idempotent and keeps auth working even without it. */
    psa_crypto_init();

    bridge_settings_t cfg;
    settings_load(&cfg);
    strlcpy(s_auth_user, cfg.web_user, sizeof(s_auth_user));
    strlcpy(s_auth_pass, cfg.web_pass, sizeof(s_auth_pass));
    auth_cookie_update();
}

/* Length-aware constant-time comparison: the login form must not leak the
 * password byte-by-byte through response timing. */
static bool secrets_equal(const char *a, const char *b)
{
    size_t la = strlen(a);
    size_t lb = strlen(b);
    volatile unsigned diff = (la != lb) ? 1u : 0u;
    size_t n = la < lb ? la : lb;
    for (size_t i = 0; i < n; i++) {
        diff |= (unsigned)((unsigned char)a[i] ^ (unsigned char)b[i]);
    }
    return diff == 0;
}

static bool auth_basic_ok(const char *header)
{
    if (strncmp(header, "Basic ", 6) != 0) {
        return false;
    }
    char decoded[SETTINGS_USER_MAX + SETTINGS_PASSWORD_MAX + 2];
    size_t olen = 0;
    if (mbedtls_base64_decode((unsigned char *)decoded, sizeof(decoded) - 1,
                              &olen, (const unsigned char *)header + 6,
                              strlen(header + 6)) != ESP_OK) {
        return false;
    }
    decoded[olen] = '\0';

    char expect[SETTINGS_USER_MAX + SETTINGS_PASSWORD_MAX + 2];
    snprintf(expect, sizeof(expect), "%s:%s", s_auth_user, s_auth_pass);
    return strcmp(decoded, expect) == 0;
}

static bool auth_cookie_ok(const char *header)
{
    char token[33];
    auth_session_token(s_auth_pass, token);
    size_t tlen = strlen(token);

    /* Scan "name=value" pairs separated by ';' (browsers may pad with
     * spaces); only this device's cookie name matters. */
    const char *p = header;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == ';') {
            p++;
        }
        if (*p == '\0') {
            return false;
        }
        const char *eq = strchr(p, '=');
        const char *sep = strchr(p, ';');
        if (eq == NULL || (sep != NULL && eq > sep)) {
            return false;
        }
        if ((size_t)(eq - p) == strlen(AUTH_COOKIE) &&
            strncmp(p, AUTH_COOKIE, eq - p) == 0) {
            const char *val = eq + 1;
            size_t val_len = sep != NULL ? (size_t)(sep - val) : strlen(val);
            while (val_len > 0 && val[val_len - 1] == ' ') {
                val_len--;
            }
            if (val_len == tlen && strncmp(val, token, tlen) == 0) {
                return true;
            }
        }
        if (sep == NULL) {
            return false;
        }
        p = sep + 1;
    }
}

/* Empty user = auth disabled; the open provisioning AP also stays free so a
 * phone can configure a fresh device. */
static bool auth_bypassed(void)
{
    return s_auth_user[0] == '\0' || wifi_mgr_ap_active();
}

/* Returns true when the request may proceed; otherwise a 401 challenge was
 * sent. On Basic-auth success the session cookie is attached so later
 * requests (and the WebSocket handshake) skip the browser prompt. */
static bool auth_check(httpd_req_t *req)
{
    if (auth_bypassed()) {
        return true;
    }

    char hdr[192];
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) == ESP_OK &&
        auth_basic_ok(hdr)) {
        httpd_resp_set_hdr(req, "Set-Cookie", s_cookie_hdr);
        return true;
    }

    if (httpd_req_get_hdr_value_str(req, "Cookie", hdr, sizeof(hdr)) == ESP_OK &&
        auth_cookie_ok(hdr)) {
        return true;
    }

    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"" AUTH_REALM "\"");
    httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, NULL);
    return false;
}

/* ------------------------------------------------------------------ */
/* Static assets                                                       */
/* ------------------------------------------------------------------ */

static esp_err_t send_asset(httpd_req_t *req, const char *type,
                            const uint8_t *start, const uint8_t *end)
{
    httpd_resp_set_type(req, type);
    /* The dashboard requests these with ?v=<build id>; a firmware update
     * changes the URL, so the cache is safe and a reload is instant. */
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=31536000, immutable");
    return httpd_resp_send(req, (const char *)start, (ssize_t)(end - start));
}

/* Sends an embedded asset, replacing every occurrence of `marker` with
 * `value`. Chunked so the template is never copied into RAM. */
static esp_err_t send_templated(httpd_req_t *req, const char *type,
                                const uint8_t *start, const uint8_t *end,
                                const char *marker, const char *value)
{
    httpd_resp_set_type(req, type);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    const char *beg = (const char *)start;
    const char *last = (const char *)end;
    size_t mlen = strlen(marker);
    size_t vlen = strlen(value);
    for (;;) {
        const char *hit = NULL;
        for (const char *q = beg; q + mlen <= last; q++) {
            if (memcmp(q, marker, mlen) == 0) {
                hit = q;
                break;
            }
        }
        if (hit == NULL) {
            break;
        }
        if (hit > beg && httpd_resp_send_chunk(req, beg, hit - beg) != ESP_OK) {
            return ESP_FAIL;
        }
        if (vlen > 0 && httpd_resp_send_chunk(req, value, vlen) != ESP_OK) {
            return ESP_FAIL;
        }
        beg = hit + mlen;
    }
    if (last > beg) {
        httpd_resp_send_chunk(req, beg, last - beg);
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* The server-rendered login form (web/login.html). `error` is one of our own
 * fixed Russian strings, so inserting it into the template needs no escaping. */
static esp_err_t send_login_page(httpd_req_t *req, const char *error)
{
    return send_templated(req, "text/html; charset=utf-8",
                          login_html_start, login_html_end,
                          "@ERROR@", error != NULL ? error : "");
}

/* The dashboard is cookie-only: Basic credentials cached by the browser must
 * not silently bypass the login form. Basic auth stays valid for API clients
 * (curl, OTA, Prometheus) through auth_check(). */
static bool dashboard_allowed(httpd_req_t *req)
{
    if (auth_bypassed()) {
        return true;
    }
    char hdr[192];
    return httpd_req_get_hdr_value_str(req, "Cookie", hdr, sizeof(hdr)) == ESP_OK &&
           auth_cookie_ok(hdr);
}

static esp_err_t index_get(httpd_req_t *req)
{
    if (!dashboard_allowed(req)) {
        return send_login_page(req, NULL);
    }
    return send_templated(req, "text/html; charset=utf-8",
                          index_html_start, index_html_end, "@V@", s_build_id);
}

static esp_err_t style_get(httpd_req_t *req)
{
    return send_asset(req, "text/css; charset=utf-8", style_css_start, style_css_end);
}

static esp_err_t app_get(httpd_req_t *req)
{
    return send_asset(req, "application/javascript; charset=utf-8",
                      app_js_start, app_js_end);
}

/* ------------------------------------------------------------------ */
/* API                                                                 */
/* ------------------------------------------------------------------ */

/* Builds the status JSON shared by GET /api/status and the WebSocket push.
 * Returns the length, or (size_t)-1 when the buffer was too small. */
static size_t build_status_json(char *buf, size_t cap)
{
    jw_t w;
    jw_init(&w, buf, cap);

    bridge_settings_t cfg;
    wifi_mgr_get_config(&cfg);
    wifi_lease_t lease;
    wifi_mgr_snapshot_lease(&lease);

    const esp_app_desc_t *desc = esp_app_get_description();

    jw_raw(&w, "{\"ok\":true,\"fw\":");
    jw_string(&w, desc->version);
    jw_raw(&w, ",\"state\":");
    jw_string(&w, wifi_mgr_state_str());
    jw_printf(&w, ",\"dhcp\":%s", cfg.dhcp ? "true" : "false");
    jw_raw(&w, ",\"ssid\":");
    jw_string(&w, cfg.ssid);
    jw_raw(&w, ",\"ip\":");
    jw_string(&w, lease.ip);
    jw_raw(&w, ",\"netmask\":");
    jw_string(&w, lease.netmask);
    jw_raw(&w, ",\"gateway\":");
    jw_string(&w, lease.gateway);
    jw_raw(&w, ",\"dns\":");
    jw_string(&w, lease.dns);
    jw_printf(&w, ",\"rssi\":%d", wifi_mgr_rssi());
    jw_printf(&w, ",\"ap_active\":%s", wifi_mgr_ap_active() ? "true" : "false");
    jw_raw(&w, ",\"ap_ssid\":");
    jw_string(&w, wifi_mgr_ap_ssid());
    jw_printf(&w, ",\"tcp\":%s", tcp_bridge_connected() ? "true" : "false");
    tcp_client_info_t tcp;
    tcp_bridge_client_info(&tcp);
    jw_raw(&w, ",\"tcp_peer\":");
    jw_string(&w, tcp.peer);
    jw_printf(&w, ",\"tcp_since\":%u", tcp.since);
    jw_printf(&w, ",\"tcp_rx\":%u", tcp.rx);
    jw_printf(&w, ",\"tcp_tx\":%u", tcp.tx);
    jw_printf(&w, ",\"uart_rx\":%u", (unsigned)uart_link_rx_bytes());
    jw_printf(&w, ",\"uart_dropped\":%u", (unsigned)uart_link_dropped_bytes());
    jw_printf(&w, ",\"heap\":%u", (unsigned)esp_get_free_heap_size());
    jw_printf(&w, ",\"uptime\":%lld", (long long)(esp_timer_get_time() / 1000000LL));
    jw_printf(&w, ",\"reset_reason\":%d", (int)esp_reset_reason());

    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    jw_raw(&w, ",\"partition\":");
    jw_string(&w, running != NULL ? running->label : "?");
    jw_raw(&w, ",\"next_partition\":");
    jw_string(&w, next != NULL ? next->label : "");
    jw_printf(&w, ",\"ota_available\":%s", next != NULL ? "true" : "false");
    jw_printf(&w, ",\"ota_slot_size\":%u", next != NULL ? (unsigned)next->size : 0);
    jw_printf(&w, ",\"radio_reset\":%s", radio_reset_available() ? "true" : "false");

    int strip_on = 0, strip_effect = 0, strip_bright = 0;
    strip_led_state(&strip_on, &strip_effect, &strip_bright);
    jw_printf(&w, ",\"strip_led\":%s", strip_led_available() ? "true" : "false");
    jw_printf(&w, ",\"strip_on\":%s", strip_on ? "true" : "false");
    jw_printf(&w, ",\"strip_effect\":%d", strip_effect);
    jw_raw(&w, ",\"strip_effect_name\":");
    jw_string(&w, strip_effect_name(strip_effect));
    jw_printf(&w, ",\"strip_brightness\":%d", strip_bright);

    /* Radio health, polled by GET_DIAGNOSTICS in the background. */
    radio_diag_state_t diag;
    radio_diag_state(&diag);
    jw_printf(&w, ",\"radio_ok\":%s", diag.reachable ? "true" : "false");
    jw_printf(&w, ",\"radio_alert\":%s", diag.alert ? "true" : "false");
    jw_raw(&w, ",\"radio_alert_reason\":");
    jw_string(&w, diag.alert_reason);
    jw_printf(&w, ",\"radio_age\":%u", (unsigned)diag.age_sec);
    jw_printf(&w, ",\"radio_fail_streak\":%u", (unsigned)diag.fail_streak);
    jw_printf(&w, ",\"radio_valid\":%s", diag.diag.valid ? "true" : "false");
    if (diag.diag.valid) {
        const radio_diag_t *d = &diag.diag;
        jw_printf(&w, ",\"radio_uptime\":%u", (unsigned)d->uptime_sec);
        jw_printf(&w, ",\"radio_heap\":%u", (unsigned)d->min_free_heap);
        jw_printf(&w, ",\"radio_host_rx\":%u", (unsigned)d->host_rx_bytes);
        jw_printf(&w, ",\"radio_ncp_tx\":%u", (unsigned)d->ncp_tx_bytes);
        jw_printf(&w, ",\"radio_tx_drops\":%u", (unsigned)d->ncp_tx_drops);
        jw_printf(&w, ",\"radio_reset_reason\":%u", (unsigned)d->reset_reason);
        jw_printf(&w, ",\"radio_safe_mode\":%s", d->safe_mode ? "true" : "false");
        jw_printf(&w, ",\"radio_boot_fails\":%u", (unsigned)d->boot_fail_count);
        jw_printf(&w, ",\"radio_zboss\":%s", d->zboss_alive ? "true" : "false");
        jw_printf(&w, ",\"radio_net_up\":%s", d->net_state ? "true" : "false");
    }

    /* Wall clock (SNTP) for the UI and the event log. */
    jw_printf(&w, ",\"time_synced\":%s", ntp_synced() ? "true" : "false");
    jw_printf(&w, ",\"epoch\":%lld", ntp_synced()
                  ? (long long)((int64_t)(esp_timer_get_time() / 1000000LL) +
                                ntp_time_base())
                  : (long long)0);
    jw_raw(&w, ",\"ntp_server\":");
    jw_string(&w, cfg.ntp_server);
    jw_raw(&w, ",\"tz\":");
    jw_string(&w, cfg.tz);

    char mdns_name[48];
    snprintf(mdns_name, sizeof(mdns_name), "%s.local", CONFIG_BRIDGE_HOSTNAME);
    jw_raw(&w, ",\"mdns\":");
    jw_string(&w, mdns_name);

    jw_raw(&w, "}");

    return w.ok ? w.len : (size_t)-1;
}

static esp_err_t status_get(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    char buf[3072];
    size_t len = build_status_json(buf, sizeof(buf));
    if (len == (size_t)-1) {
        return send_error(req, "500 Internal Server Error", "internal buffer overflow");
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, buf, (ssize_t)len);
}

static esp_err_t history_get(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    /* Up to 6 h per request; the UI shows a day by polling ranges if needed. */
    static traffic_sample_t samples[360];
    size_t n = traffic_copy_history(samples, sizeof(samples) / sizeof(samples[0]));

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    char chunk[512];
    size_t len = 0;
    esp_err_t err;

#define HISTORY_FLUSH()                                                    \
    do {                                                                   \
        if (len > 0) {                                                     \
            err = httpd_resp_send_chunk(req, chunk, (ssize_t)len);         \
            if (err != ESP_OK) {                                           \
                return err;                                                \
            }                                                              \
            len = 0;                                                       \
        }                                                                  \
    } while (0)

/* Append formatted text, flushing when the chunk runs low. */
#define HISTORY_PUT(...)                                                   \
    do {                                                                   \
        if (sizeof(chunk) - len < 64) {                                    \
            HISTORY_FLUSH();                                               \
        }                                                                  \
        len += (size_t)snprintf(chunk + len, sizeof(chunk) - len,          \
                                __VA_ARGS__);                              \
    } while (0)

    HISTORY_PUT("{\"ok\":true,\"interval\":60,\"count\":%u,\"rx\":[", (unsigned)n);
    for (size_t i = 0; i < n; i++) {
        HISTORY_PUT("%s%u", i ? "," : "", (unsigned)samples[i].rx);
    }
    HISTORY_PUT("],\"tx\":[");
    for (size_t i = 0; i < n; i++) {
        HISTORY_PUT("%s%u", i ? "," : "", (unsigned)samples[i].tx);
    }
    HISTORY_PUT("],\"dropped\":[");
    for (size_t i = 0; i < n; i++) {
        HISTORY_PUT("%s%u", i ? "," : "", (unsigned)samples[i].dropped);
    }
    HISTORY_PUT("]}");
    HISTORY_FLUSH();

#undef HISTORY_PUT
#undef HISTORY_FLUSH
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t events_get(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    /* Ring holds 32 records; one JSON object per event. Each event needs up
     * to ~150 bytes with the full 71-byte detail, so budget 192 plus a fixed
     * header that also carries the TZ string. */
    event_record_t events[32];
    size_t n = events_copy(events, sizeof(events) / sizeof(events[0]));

    char *buf = malloc(192 + n * 192);
    if (buf == NULL) {
        return send_error(req, "500 Internal Server Error", "Нет памяти");
    }

    jw_t w;
    jw_init(&w, buf, 192 + n * 192);

    jw_printf(&w, "{\"ok\":true,\"count\":%u,\"events\":[", (unsigned)n);
    for (size_t i = 0; i < n; i++) {
        if (i > 0) {
            jw_raw(&w, ",");
        }
        const char *kind = "event";
        switch (events[i].kind) {
        case EV_BOOT: kind = "boot"; break;
        case EV_TCP_CONNECT: kind = "connect"; break;
        case EV_TCP_DISCONNECT: kind = "disconnect"; break;
        case EV_OTA: kind = "ota"; break;
        case EV_WARN: kind = "warn"; break;
        }
        jw_printf(&w, "{\"ts\":%u,\"kind\":", events[i].ts);
        jw_string(&w, kind);
        /* Wall-clock seconds when SNTP has synced this boot. */
        jw_printf(&w, ",\"epoch\":%lld",
                  (long long)((int64_t)events[i].ts + events_time_base()));
        jw_raw(&w, ",\"detail\":");
        jw_string(&w, events[i].detail);
        jw_raw(&w, "}");
    }
    bridge_settings_t cfg;
    wifi_mgr_get_config(&cfg);
    jw_printf(&w, "],\"time_synced\":%s,\"tz\":", ntp_synced() ? "true" : "false");
    jw_string(&w, cfg.tz);
    jw_raw(&w, "}");

    esp_err_t rc = send_json(req, "200 OK", &w);
    free(buf);
    return rc;
}

static esp_err_t config_get(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    char buf[640];
    jw_t w;
    jw_init(&w, buf, sizeof(buf));

    bridge_settings_t cfg;
    wifi_mgr_get_config(&cfg);

    jw_raw(&w, "{\"ok\":true,\"ssid\":");
    jw_string(&w, cfg.ssid);
    jw_printf(&w, ",\"password_set\":%s", cfg.password[0] != '\0' ? "true" : "false");
    jw_printf(&w, ",\"dhcp\":%s", cfg.dhcp ? "true" : "false");
    jw_raw(&w, ",\"ip\":");
    jw_string(&w, cfg.ip);
    jw_raw(&w, ",\"netmask\":");
    jw_string(&w, cfg.netmask);
    jw_raw(&w, ",\"gateway\":");
    jw_string(&w, cfg.gateway);
    jw_raw(&w, ",\"dns\":");
    jw_string(&w, cfg.dns);
    jw_printf(&w, ",\"ap_active\":%s", wifi_mgr_ap_active() ? "true" : "false");
    jw_raw(&w, ",\"ap_ssid\":");
    jw_string(&w, wifi_mgr_ap_ssid());
    jw_raw(&w, ",\"ntp_server\":");
    jw_string(&w, cfg.ntp_server);
    jw_raw(&w, ",\"tz\":");
    jw_string(&w, cfg.tz);
    jw_printf(&w, ",\"time_synced\":%s", ntp_synced() ? "true" : "false");
    jw_printf(&w, ",\"epoch\":%lld", ntp_synced()
                  ? (long long)((int64_t)(esp_timer_get_time() / 1000000LL) +
                                ntp_time_base())
                  : (long long)0);
    jw_raw(&w, "}");

    return send_json(req, "200 OK", &w);
}

static void restart_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static void schedule_restart(uint32_t delay_ms)
{
    esp_timer_handle_t timer;
    const esp_timer_create_args_t args = {
        .callback = restart_cb,
        .name = "restart",
    };
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_once(timer, (uint64_t)delay_ms * 1000ULL);
    } else {
        esp_restart();
    }
}

static esp_err_t config_post(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    char body[BODY_MAX];
    esp_err_t err = read_body(req, body, sizeof(body));
    if (err == ESP_ERR_INVALID_SIZE) {
        return send_error(req, "413 Payload Too Large", "Слишком большой запрос");
    }
    if (err != ESP_OK) {
        return send_error(req, "400 Bad Request", "Не удалось прочитать запрос");
    }

    bridge_settings_t cur;
    wifi_mgr_get_config(&cur);
    bridge_settings_t next = cur;

    char ssid[SETTINGS_SSID_MAX + 1];
    if (!form_value(body, "ssid", ssid, sizeof(ssid)) || ssid[0] == '\0') {
        return send_error(req, "400 Bad Request", "Укажите имя сети (SSID)");
    }
    if (strlen(ssid) > SETTINGS_SSID_MAX) {
        return send_error(req, "400 Bad Request", "SSID длиннее 32 байт");
    }
    strlcpy(next.ssid, ssid, sizeof(next.ssid));

    bool keep_password = form_flag(body, "password_keep");
    if (!keep_password) {
        char pass[SETTINGS_PASSWORD_MAX + 1];
        if (form_value(body, "password", pass, sizeof(pass))) {
            size_t len = strlen(pass);
            if (len > SETTINGS_PASSWORD_MAX) {
                return send_error(req, "400 Bad Request", "Пароль длиннее 64 символов");
            }
            if (len > 0 && len < 8) {
                return send_error(req, "400 Bad Request",
                                  "Пароль WPA2 должен быть не короче 8 символов");
            }
            strlcpy(next.password, pass, sizeof(next.password));
        }
    }

    next.dhcp = form_flag(body, "dhcp");

    if (!next.dhcp) {
        char ip[SETTINGS_IP_STR_MAX], mask[SETTINGS_IP_STR_MAX];
        char gw[SETTINGS_IP_STR_MAX], dns[SETTINGS_IP_STR_MAX] = "";

        if (!form_value(body, "ip", ip, sizeof(ip)) ||
            !form_value(body, "netmask", mask, sizeof(mask)) ||
            !form_value(body, "gateway", gw, sizeof(gw))) {
            return send_error(req, "400 Bad Request",
                              "Для статического IP нужны адрес, маска и шлюз");
        }
        form_value(body, "dns", dns, sizeof(dns));

        if (!valid_ipv4(ip) || !valid_ipv4(mask) || !valid_ipv4(gw)) {
            return send_error(req, "400 Bad Request", "Некорректный IPv4-адрес");
        }
        if (dns[0] != '\0' && !valid_ipv4(dns)) {
            return send_error(req, "400 Bad Request", "Некорректный DNS-адрес");
        }

        esp_ip4_addr_t a;
        esp_netif_str_to_ip4(ip, &a);
        if (a.addr == 0) {
            return send_error(req, "400 Bad Request", "IP-адрес не может быть 0.0.0.0");
        }

        strlcpy(next.ip, ip, sizeof(next.ip));
        strlcpy(next.netmask, mask, sizeof(next.netmask));
        strlcpy(next.gateway, gw, sizeof(next.gateway));
        strlcpy(next.dns, dns, sizeof(next.dns));
    }

    err = settings_save(&next);
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "Не удалось сохранить настройки");
    }

    ESP_LOGI(TAG, "config saved: ssid=\"%s\", %s", next.ssid,
             next.dhcp ? "DHCP" : "static");

    esp_err_t rc = send_ok(req);
    schedule_restart(800);
    return rc;
}

static esp_err_t lease_post(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    char body[BODY_MAX];
    esp_err_t err = read_body(req, body, sizeof(body));
    if (err != ESP_OK) {
        return send_error(req, "400 Bad Request", "Не удалось прочитать запрос");
    }

    bridge_settings_t cfg;
    wifi_mgr_get_config(&cfg);

    char ssid[SETTINGS_SSID_MAX + 1];
    if (!form_value(body, "ssid", ssid, sizeof(ssid)) || ssid[0] == '\0') {
        strlcpy(ssid, cfg.ssid, sizeof(ssid));
    }
    if (ssid[0] == '\0') {
        return send_error(req, "400 Bad Request", "Сначала укажите имя сети (SSID)");
    }

    char pass[SETTINGS_PASSWORD_MAX + 1];
    bool keep_password = form_flag(body, "password_keep");
    if (keep_password || !form_value(body, "password", pass, sizeof(pass))) {
        strlcpy(pass, cfg.password, sizeof(pass));
    }

    wifi_lease_t lease;
    err = wifi_mgr_probe_lease(ssid, pass, &lease, 15000);
    if (err != ESP_OK) {
        return send_error(req, "502 Bad Gateway",
                          "Не удалось получить адрес по DHCP. Проверьте SSID и пароль.");
    }

    char buf[320];
    jw_t w;
    jw_init(&w, buf, sizeof(buf));
    jw_raw(&w, "{\"ok\":true,\"ip\":");
    jw_string(&w, lease.ip);
    jw_raw(&w, ",\"netmask\":");
    jw_string(&w, lease.netmask);
    jw_raw(&w, ",\"gateway\":");
    jw_string(&w, lease.gateway);
    jw_raw(&w, ",\"dns\":");
    jw_string(&w, lease.dns);
    jw_raw(&w, "}");
    return send_json(req, "200 OK", &w);
}

static int cmp_rssi(const void *a, const void *b)
{
    const wifi_ap_record_t *ra = *(const wifi_ap_record_t *const *)a;
    const wifi_ap_record_t *rb = *(const wifi_ap_record_t *const *)b;
    return rb->rssi - ra->rssi;
}

static esp_err_t scan_get(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    wifi_ap_record_t *recs = NULL;
    uint16_t count = 0;
    esp_err_t err = wifi_mgr_scan(&recs, &count);

    if (err == ESP_ERR_WIFI_STATE) {
        return send_error(req, "409 Conflict",
                          "Wi-Fi занят подключением, повторите через секунду");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "Сканирование не удалось");
    }

    const wifi_ap_record_t *sorted[40];
    size_t n = 0;
    for (uint16_t i = 0; i < count && n < 40; i++) {
        bool dup = false;
        for (size_t j = 0; j < n; j++) {
            if (strcmp((const char *)recs[i].ssid, (const char *)sorted[j]->ssid) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            sorted[n++] = &recs[i];
        }
    }
    qsort(sorted, n, sizeof(sorted[0]), cmp_rssi);

    size_t cap = 256 + n * 256;
    char *buf = malloc(cap);
    if (buf == NULL) {
        free(recs);
        return send_error(req, "500 Internal Server Error", "Нет памяти");
    }

    jw_t w;
    jw_init(&w, buf, cap);
    jw_raw(&w, "{\"ok\":true,\"networks\":[");
    for (size_t i = 0; i < n; i++) {
        if (i > 0) {
            jw_raw(&w, ",");
        }
        jw_raw(&w, "{\"ssid\":");
        jw_string(&w, (const char *)sorted[i]->ssid);
        jw_printf(&w, ",\"rssi\":%d,\"auth\":%d}", sorted[i]->rssi,
                  (int)sorted[i]->authmode);
    }
    jw_raw(&w, "]}");

    free(recs);
    esp_err_t rc = send_json(req, "200 OK", &w);
    free(buf);
    return rc;
}

static esp_err_t restart_post(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    esp_err_t rc = send_ok(req);
    schedule_restart(500);
    return rc;
}

static esp_err_t factory_post(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    settings_erase();
    strip_led_erase_state();
    ESP_LOGW(TAG, "factory reset requested, restarting");
    esp_err_t rc = send_ok(req);
    schedule_restart(500);
    return rc;
}

/* Software reset of the ESP32-H2: send NCP_RESET over the UART link. The
 * bridge itself keeps running; only the NCP host connection is dropped so
 * Zigbee2MQTT reconnects to a freshly booted radio. */
static esp_err_t radio_restart_post(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    if (!radio_reset_available()) {
        return send_error(req, "409 Conflict", "Сброс радио недоступен");
    }

    esp_err_t rc = send_ok(req);

    tcp_bridge_disconnect();
    vTaskDelay(pdMS_TO_TICKS(100));

    esp_err_t err = radio_reset_request();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "radio reset: %s", esp_err_to_name(err));
    }
    return rc;
}

/* WS2812B strip around the enclosure: on/effect/brightness, form-urlencoded,
 * same style as the other posts. Any missing parameter keeps the current
 * value (the UI normally sends all three together). State is persisted by
 * strip_led_set() in its own NVS namespace. */
static esp_err_t led_post(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    if (!strip_led_available()) {
        return send_error(req, "409 Conflict", "Подсветка недоступна");
    }

    char body[BODY_MAX];
    if (read_body(req, body, sizeof(body)) != ESP_OK) {
        return send_error(req, "400 Bad Request", "Некорректный запрос");
    }

    int on = -1, effect = -1, brightness = -1;
    char val[16];
    if (form_value(body, "on", val, sizeof(val))) {
        on = (strcmp(val, "1") == 0 || strcmp(val, "true") == 0 ||
              strcmp(val, "on") == 0) ? 1 : 0;
    }
    if (form_value(body, "effect", val, sizeof(val))) {
        effect = atoi(val);
    }
    if (form_value(body, "brightness", val, sizeof(val))) {
        brightness = atoi(val);
    }
    if (on == -1 && effect == -1 && brightness == -1) {
        return send_error(req, "400 Bad Request", "Нет параметров");
    }

    esp_err_t err = strip_led_set(on, effect, brightness);
    if (err == ESP_ERR_INVALID_ARG) {
        return send_error(req, "400 Bad Request",
                          "Неверное значение эффекта или яркости");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error",
                          "Не удалось применить настройки");
    }

    int cur_on, cur_effect, cur_bright;
    strip_led_state(&cur_on, &cur_effect, &cur_bright);
    char resp[128];
    snprintf(resp, sizeof(resp),
             "{\"on\":%s,\"effect\":%d,\"brightness\":%d}",
             cur_on ? "true" : "false", cur_effect, cur_bright);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

/* Manual GET_DIAGNOSTICS poll (also runs on a 30 s schedule). The poll is
 * skipped while Zigbee2MQTT owns the NCP link -- report that to the user
 * instead of kicking the client out. */
static esp_err_t radio_diag_post(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    radio_diag_state_t diag;
    esp_err_t err = radio_diag_poll_now();
    radio_diag_state(&diag);

    if (err == ESP_ERR_INVALID_STATE) {
        return send_error(req, "409 Conflict",
                          tcp_bridge_connected()
                              ? "Zigbee2MQTT подключён — опрос отложен до его отключения"
                              : "Опрос радио занят");
    }
    if (err != ESP_OK) {
        return send_error(req, "504 Gateway Timeout", "Радио не ответило");
    }
    if (!diag.diag.valid) {
        return send_error(req, "502 Bad Gateway", "Радио ответило некорректно");
    }

    char resp[64];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"uptime\":%u}",
             (unsigned)diag.diag.uptime_sec);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

/* SNTP settings: applied immediately, without a reboot (unlike the network
 * config, the NTP server needs no interface restart). */
static esp_err_t time_get(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    bridge_settings_t cfg;
    wifi_mgr_get_config(&cfg);

    char buf[256];
    jw_t w;
    jw_init(&w, buf, sizeof(buf));
    jw_raw(&w, "{\"ok\":true,\"server\":");
    jw_string(&w, cfg.ntp_server);
    jw_raw(&w, ",\"tz\":");
    jw_string(&w, cfg.tz);
    jw_printf(&w, ",\"synced\":%s", ntp_synced() ? "true" : "false");
    jw_printf(&w, ",\"epoch\":%lld", ntp_synced()
                  ? (long long)((int64_t)(esp_timer_get_time() / 1000000LL) +
                                ntp_time_base())
                  : (long long)0);
    jw_raw(&w, "}");
    return send_json(req, "200 OK", &w);
}

static esp_err_t time_post(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    char body[BODY_MAX];
    if (read_body(req, body, sizeof(body)) != ESP_OK) {
        return send_error(req, "400 Bad Request", "Некорректный запрос");
    }

    bridge_settings_t cur;
    wifi_mgr_get_config(&cur);
    bridge_settings_t next = cur;

    char server[SETTINGS_NTP_MAX + 1] = "";
    char tz[SETTINGS_TZ_MAX + 1] = "";
    form_value(body, "server", server, sizeof(server));
    form_value(body, "tz", tz, sizeof(tz));

    if (server[0] != '\0' && strlen(server) > SETTINGS_NTP_MAX) {
        return send_error(req, "400 Bad Request", "Слишком длинное имя сервера");
    }
    if (strlen(tz) > SETTINGS_TZ_MAX) {
        return send_error(req, "400 Bad Request", "Слишком длинная TZ-строка");
    }
    if (server[0] == '\0') {
        strlcpy(server, cur.ntp_server[0] != '\0' ? cur.ntp_server : "pool.ntp.org",
                sizeof(server));
    }
    if (tz[0] == '\0') {
        strlcpy(tz, cur.tz[0] != '\0' ? cur.tz : "MSK-3", sizeof(tz));
    }

    strlcpy(next.ntp_server, server, sizeof(next.ntp_server));
    strlcpy(next.tz, tz, sizeof(next.tz));
    if (settings_save(&next) != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "Не удалось сохранить настройки");
    }
    /* Keep the in-RAM copy in sync: /api/config, /api/time and the next
     * /api/config save all read it, so a stale copy would revert the change. */
    wifi_mgr_set_time_config(next.ntp_server, next.tz);

    ntp_apply(next.ntp_server, next.tz);
    ESP_LOGI(TAG, "time settings applied: server=\"%s\" tz=\"%s\"",
             next.ntp_server, next.tz);
    return send_ok(req);
}

/* Switch back to the other (previously flashed) OTA partition and reboot.
 * Used after a bad firmware upload: the old image stays intact in its slot. */
static esp_err_t ota_rollback_post(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);

    if (running == NULL || other == NULL) {
        return send_error(req, "409 Conflict", "Откат недоступен: нет второго раздела");
    }

    /* The target must be a finished, valid app image. */
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(other, &state) != ESP_OK ||
        (state != ESP_OTA_IMG_VALID && state != ESP_OTA_IMG_UNDEFINED)) {
        return send_error(req, "409 Conflict",
                          "В другом разделе нет проверенной прошивки для отката");
    }

    esp_err_t err = esp_ota_set_boot_partition(other);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rollback set boot: %s", esp_err_to_name(err));
        return send_error(req, "500 Internal Server Error", "Не удалось переключить раздел");
    }

    events_log(EV_OTA, "откат на раздел %s", other->label);
    ESP_LOGW(TAG, "rollback: boot -> %s, rebooting", other->label);

    esp_err_t rc = send_ok(req);
    schedule_restart(800);
    return rc;
}

/* ------------------------------------------------------------------ */
/* OTA firmware upload                                                 */
/* ------------------------------------------------------------------ */

#define OTA_BUF_SIZE 4096

static portMUX_TYPE s_ota_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_ota_busy;

static bool ota_acquire(void)
{
    bool ok = false;
    taskENTER_CRITICAL(&s_ota_mux);
    if (!s_ota_busy) {
        s_ota_busy = true;
        ok = true;
    }
    taskEXIT_CRITICAL(&s_ota_mux);
    return ok;
}

static void ota_release(void)
{
    taskENTER_CRITICAL(&s_ota_mux);
    s_ota_busy = false;
    taskEXIT_CRITICAL(&s_ota_mux);
}

/* Raw application image (build/<project>.bin, NOT the merged factory.bin)
 * streamed as the POST body. It is written straight into the passive OTA
 * partition, validated by esp_ota_end(), then selected for the next boot. */
static esp_err_t ota_post(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    /* The body may be abandoned on error; do not reuse this socket. */
    httpd_resp_set_hdr(req, "Connection", "close");

    if (!ota_acquire()) {
        return send_error(req, "409 Conflict", "Обновление уже выполняется");
    }

    const esp_partition_t *update = esp_ota_get_next_update_partition(NULL);
    if (update == NULL) {
        ota_release();
        return send_error(req, "409 Conflict",
                          "В этой прошивке нет второго OTA-раздела");
    }
    if (req->content_len <= 0) {
        ota_release();
        return send_error(req, "400 Bad Request", "Пустой файл прошивки");
    }
    if ((size_t)req->content_len > update->size) {
        ota_release();
        char msg[128];
        snprintf(msg, sizeof(msg), "Образ %u Б больше OTA-раздела %u Б",
                 (unsigned)req->content_len, (unsigned)update->size);
        return send_error(req, "413 Payload Too Large", msg);
    }

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(update, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin(%s): %s", update->label, esp_err_to_name(err));
        ota_release();
        return send_error(req, "500 Internal Server Error",
                          "Не удалось начать обновление");
    }

    char *buf = malloc(OTA_BUF_SIZE);
    if (buf == NULL) {
        esp_ota_abort(handle);
        ota_release();
        return send_error(req, "500 Internal Server Error", "Нет памяти для буфера");
    }

    size_t remaining = (size_t)req->content_len;
    size_t written = 0;
    int stalls = 0;
    esp_err_t fail = ESP_OK;

    while (remaining > 0) {
        size_t want = remaining < OTA_BUF_SIZE ? remaining : OTA_BUF_SIZE;
        int got = httpd_req_recv(req, buf, want);
        if (got == HTTPD_SOCK_ERR_TIMEOUT) {
            /* ~60 s without a single byte: give up and release the lock. */
            if (++stalls >= 6) {
                fail = ESP_ERR_TIMEOUT;
                break;
            }
            continue;
        }
        stalls = 0;
        if (got <= 0) {
            fail = ESP_FAIL;
            break;
        }
        err = esp_ota_write(handle, buf, (size_t)got);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write: %s", esp_err_to_name(err));
            fail = err;
            break;
        }
        written += (size_t)got;
        remaining -= (size_t)got;
    }

    free(buf);

    if (fail != ESP_OK) {
        esp_ota_abort(handle);
        ota_release();
        ESP_LOGW(TAG, "OTA aborted after %u bytes", (unsigned)written);
        return send_error(req, "500 Internal Server Error", "Загрузка прервана");
    }

    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ota_release();
        ESP_LOGE(TAG, "esp_ota_end: %s", esp_err_to_name(err));
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
            return send_error(req, "422 Unprocessable Entity",
                              "Файл не похож на образ прошивки (нужен build/zigbee-bridge.bin)");
        }
        return send_error(req, "500 Internal Server Error",
                          "Не удалось проверить образ");
    }

    err = esp_ota_set_boot_partition(update);
    if (err != ESP_OK) {
        ota_release();
        ESP_LOGE(TAG, "esp_ota_set_boot_partition: %s", esp_err_to_name(err));
        return send_error(req, "500 Internal Server Error",
                          "Не удалось переключить загрузочный раздел");
    }

    ota_release();
    ESP_LOGI(TAG, "OTA: %u bytes written to %s, rebooting",
             (unsigned)written, update->label);

    events_log(EV_OTA, "прошивка записана в %s (%u Б), перезагрузка",
               update->label, (unsigned)written);

    esp_err_t rc = send_ok(req);
    schedule_restart(800);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Prometheus metrics                                                  */
/* ------------------------------------------------------------------ */

static esp_err_t metrics_get(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    uint32_t rx, tx, dropped;
    traffic_get_totals(&rx, &tx, &dropped);
    tcp_client_info_t tcp;
    tcp_bridge_client_info(&tcp);

    /* rx = radio -> host (UART RX), tx = host -> radio (TCP recv). */
    char buf[2048];
    int n = snprintf(buf, sizeof(buf),
                     "# HELP bridge_uptime_seconds Seconds since boot.\n"
                     "# TYPE bridge_uptime_seconds gauge\n"
                     "bridge_uptime_seconds %lld\n"
                     "# HELP bridge_free_heap_bytes Free heap.\n"
                     "# TYPE bridge_free_heap_bytes gauge\n"
                     "bridge_free_heap_bytes %u\n"
                     "# HELP bridge_wifi_connected Wi-Fi station connected (1/0).\n"
                     "# TYPE bridge_wifi_connected gauge\n"
                     "bridge_wifi_connected %d\n"
                     "# HELP bridge_wifi_rssi_dbm Wi-Fi signal; 0 when not connected.\n"
                     "# TYPE bridge_wifi_rssi_dbm gauge\n"
                     "bridge_wifi_rssi_dbm %d\n"
                     "# HELP bridge_tcp_client_connected Zigbee2MQTT client connected (1/0).\n"
                     "# TYPE bridge_tcp_client_connected gauge\n"
                     "bridge_tcp_client_connected %d\n"
                     "# HELP bridge_reset_reason Last reset reason (esp_reset_reason_t).\n"
                     "# TYPE bridge_reset_reason gauge\n"
                     "bridge_reset_reason %d\n"
                     "# HELP bridge_radio_to_host_bytes_total Bytes radio -> host.\n"
                     "# TYPE bridge_radio_to_host_bytes_total counter\n"
                     "bridge_radio_to_host_bytes_total %u\n"
                     "# HELP bridge_host_to_radio_bytes_total Bytes host -> radio.\n"
                     "# TYPE bridge_host_to_radio_bytes_total counter\n"
                     "bridge_host_to_radio_bytes_total %u\n"
                     "# HELP bridge_dropped_bytes_total Bytes lost (no TCP client / UART overflow).\n"
                     "# TYPE bridge_dropped_bytes_total counter\n"
                     "bridge_dropped_bytes_total %u\n",
                     (long long)(esp_timer_get_time() / 1000000LL),
                     (unsigned)esp_get_free_heap_size(),
                     wifi_mgr_connected() ? 1 : 0,
                     wifi_mgr_rssi(),
                     tcp.connected ? 1 : 0,
                     (int)esp_reset_reason(),
                     (unsigned)rx, (unsigned)tx, (unsigned)dropped);

    if (n < 0 || (size_t)n >= sizeof(buf)) {
        return send_error(req, "500 Internal Server Error", "metrics overflow");
    }

    httpd_resp_set_type(req, "text/plain; version=0.0.4; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, buf, (ssize_t)n);
}

/* ------------------------------------------------------------------ */
/* Web access (Basic auth for API clients, form login for browsers)    */
/* ------------------------------------------------------------------ */

static esp_err_t redirect_to_root(httpd_req_t *req)
{
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, NULL, 0);
}

/* POST /api/login — target of the server-rendered login form. On success the
 * same session cookie auth_check() accepts is set and the browser is sent to
 * the dashboard; on failure the form is rendered again with an error. The
 * response is never 401 + WWW-Authenticate here: a password form must not
 * summon the browser's native Basic dialog. */
static esp_err_t login_post(httpd_req_t *req)
{
    char body[BODY_MAX];
    if (read_body(req, body, sizeof(body)) != ESP_OK) {
        return send_login_page(req, "Не удалось прочитать запрос");
    }

    /* With auth disabled there is nothing to log into. */
    if (auth_bypassed()) {
        return redirect_to_root(req);
    }

    char user[SETTINGS_USER_MAX + 1];
    char pass[SETTINGS_PASSWORD_MAX + 1];
    form_value(body, "user", user, sizeof(user));
    form_value(body, "password", pass, sizeof(pass));

    if (!secrets_equal(user, s_auth_user) || !secrets_equal(pass, s_auth_pass)) {
        return send_login_page(req, "Неверный логин или пароль");
    }

    httpd_resp_set_hdr(req, "Set-Cookie", s_cookie_hdr);
    return redirect_to_root(req);
}

/* Clears the session cookie so the browser returns to the login form. */
static esp_err_t logout_post(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }
    httpd_resp_set_hdr(req, "Set-Cookie",
                       AUTH_COOKIE "=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict");
    return send_ok(req);
}

static esp_err_t auth_get(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    char buf[160];
    jw_t w;
    jw_init(&w, buf, sizeof(buf));
    jw_raw(&w, "{\"ok\":true,\"enabled\":");
    jw_printf(&w, "%s", s_auth_user[0] != '\0' ? "true" : "false");
    jw_raw(&w, ",\"user\":");
    jw_string(&w, s_auth_user);
    jw_raw(&w, "}");
    return send_json(req, "200 OK", &w);
}

/* Set or clear the login. Takes effect immediately, no reboot: the password
 * lives in NVS and every request is checked against it. */
static esp_err_t auth_post(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_OK;
    }

    char body[BODY_MAX];
    esp_err_t err = read_body(req, body, sizeof(body));
    if (err != ESP_OK) {
        return send_error(req, "400 Bad Request", "Не удалось прочитать запрос");
    }

    bridge_settings_t cfg;
    wifi_mgr_get_config(&cfg);

    if (form_flag(body, "disable")) {
        cfg.web_user[0] = '\0';
        cfg.web_pass[0] = '\0';
    } else {
        char user[SETTINGS_USER_MAX + 1];
        if (!form_value(body, "user", user, sizeof(user)) || user[0] == '\0') {
            return send_error(req, "400 Bad Request", "Укажите логин");
        }
        if (strlen(user) > SETTINGS_USER_MAX) {
            return send_error(req, "400 Bad Request", "Логин длиннее 32 символов");
        }
        strlcpy(cfg.web_user, user, sizeof(cfg.web_user));

        bool keep_password = form_flag(body, "password_keep");
        if (!keep_password) {
            char pass[SETTINGS_PASSWORD_MAX + 1];
            if (form_value(body, "password", pass, sizeof(pass))) {
                if (strlen(pass) > SETTINGS_PASSWORD_MAX) {
                    return send_error(req, "400 Bad Request", "Пароль длиннее 64 символов");
                }
                strlcpy(cfg.web_pass, pass, sizeof(cfg.web_pass));
            } else if (cfg.web_pass[0] == '\0') {
                return send_error(req, "400 Bad Request", "Задайте пароль логина");
            }
        }
    }

    err = settings_save(&cfg);
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "Не удалось сохранить настройки");
    }

    strlcpy(s_auth_user, cfg.web_user, sizeof(s_auth_user));
    strlcpy(s_auth_pass, cfg.web_pass, sizeof(s_auth_pass));
    ESP_LOGI(TAG, "web auth: %s", s_auth_user[0] != '\0' ? "enabled" : "disabled");

    /* A new password invalidates every existing cookie; re-issue this
     * browser's session so the person who just changed it stays logged in. */
    auth_cookie_update();
    if (s_auth_user[0] != '\0') {
        httpd_resp_set_hdr(req, "Set-Cookie", s_cookie_hdr);
    }

    char buf[96];
    jw_t w;
    jw_init(&w, buf, sizeof(buf));
    jw_raw(&w, "{\"ok\":true,\"enabled\":");
    jw_printf(&w, "%s", s_auth_user[0] != '\0' ? "true" : "false");
    jw_raw(&w, "}");
    return send_json(req, "200 OK", &w);
}

#ifdef CONFIG_HTTPD_WS_SUPPORT
/* ------------------------------------------------------------------ */
/* WebSocket live status                                               */
/* ------------------------------------------------------------------ */

#define WS_MAX_CLIENTS 4

static httpd_handle_t s_httpd;
static int s_ws_fd[WS_MAX_CLIENTS];
static SemaphoreHandle_t s_ws_lock;

static void ws_register(int fd)
{
    xSemaphoreTake(s_ws_lock, portMAX_DELAY);
    for (int i = 0; i < WS_MAX_CLIENTS; i++) {
        if (s_ws_fd[i] == fd) {
            break; /* already registered */
        }
        if (s_ws_fd[i] == -1) {
            s_ws_fd[i] = fd;
            break;
        }
    }
    xSemaphoreGive(s_ws_lock);
}

static void ws_unregister(int fd)
{
    xSemaphoreTake(s_ws_lock, portMAX_DELAY);
    for (int i = 0; i < WS_MAX_CLIENTS; i++) {
        if (s_ws_fd[i] == fd) {
            s_ws_fd[i] = -1;
            break;
        }
    }
    xSemaphoreGive(s_ws_lock);
}

/* Runs before the 101 handshake: reject unauthenticated upgrades. The
 * browser's session cookie travels with the handshake automatically. */
#ifdef CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT
static esp_err_t ws_pre_handshake_cb(httpd_req_t *req)
{
    if (!auth_check(req)) {
        return ESP_FAIL;
    }
    ws_register(httpd_req_to_sockfd(req));
    return ESP_OK;
}
#endif

/* Called once per received frame (the server answers PING/CLOSE itself). */
static esp_err_t ws_handler(httpd_req_t *req)
{
    httpd_ws_frame_t frame = {
        .final = true,
        .fragmented = false,
        .type = HTTPD_WS_TYPE_TEXT,
    };
    uint8_t buf[32];
    frame.payload = buf;

    if (httpd_ws_recv_frame(req, &frame, sizeof(buf)) != ESP_OK) {
        ws_unregister(httpd_req_to_sockfd(req));
    }
    return ESP_OK;
}

/* Push the status JSON to every connected client every 2 s. A dead socket
 * is dropped here, which also cleans up after abrupt client disconnects. */
static void ws_push_task(void *arg)
{
    (void)arg;
    static char buf[3072];

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(2000));

        xSemaphoreTake(s_ws_lock, portMAX_DELAY);
        int fds[WS_MAX_CLIENTS];
        memcpy(fds, s_ws_fd, sizeof(fds));
        xSemaphoreGive(s_ws_lock);

        bool any = false;
        for (int i = 0; i < WS_MAX_CLIENTS; i++) {
            if (fds[i] != -1) {
                any = true;
                break;
            }
        }
        if (!any) {
            continue;
        }

        size_t len = build_status_json(buf, sizeof(buf));
        if (len == (size_t)-1) {
            continue;
        }

        httpd_ws_frame_t frame = {
            .final = true,
            .fragmented = false,
            .type = HTTPD_WS_TYPE_TEXT,
            .payload = (uint8_t *)buf,
            .len = len,
        };
        for (int i = 0; i < WS_MAX_CLIENTS; i++) {
            if (fds[i] == -1) {
                continue;
            }
            if (httpd_ws_send_data(s_httpd, fds[i], &frame) != ESP_OK) {
                ws_unregister(fds[i]);
            }
        }
    }
}
#endif /* CONFIG_HTTPD_WS_SUPPORT */

/* ------------------------------------------------------------------ */
/* Fallback                                                            */
/* ------------------------------------------------------------------ */

static esp_err_t fallback_get(httpd_req_t *req)
{
    if (strncmp(req->uri, "/api/", 5) == 0) {
        if (!auth_check(req)) {
            return ESP_OK;
        }
        return send_error(req, "404 Not Found", "Неизвестный метод API");
    }
    /* Captive-portal probes (and stray favicon requests) are sent to the UI
     * without an auth challenge: a 401 here could pop the browser's native
     * Basic dialog, which this design deliberately avoids. */
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, NULL, 0);
}

esp_err_t web_ui_start(void)
{
    auth_cache_load();
    build_id_init();

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 32; /* headroom: a full table aborts the server */
    config.max_open_sockets = 6;
    config.stack_size = 8192;
    config.lru_purge_enable = true;
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;
    /* Reuse one TCP connection for html/css/js instead of three handshakes. */
    config.keep_alive_enable = true;
    config.keep_alive_idle = 5;

    httpd_handle_t server = NULL;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &config), TAG, "httpd_start failed");
    s_httpd = server;

    const httpd_uri_t routes[] = {
        { .uri = "/", .method = HTTP_GET, .handler = index_get },
        { .uri = "/style.css", .method = HTTP_GET, .handler = style_get },
        { .uri = "/app.js", .method = HTTP_GET, .handler = app_get },
        { .uri = "/api/status", .method = HTTP_GET, .handler = status_get },
        { .uri = "/api/events", .method = HTTP_GET, .handler = events_get },
        { .uri = "/api/history", .method = HTTP_GET, .handler = history_get },
        { .uri = "/api/config", .method = HTTP_GET, .handler = config_get },
        { .uri = "/api/config", .method = HTTP_POST, .handler = config_post },
        { .uri = "/api/lease", .method = HTTP_POST, .handler = lease_post },
        { .uri = "/api/scan", .method = HTTP_GET, .handler = scan_get },
        { .uri = "/api/restart", .method = HTTP_POST, .handler = restart_post },
        { .uri = "/api/factory-reset", .method = HTTP_POST, .handler = factory_post },
        { .uri = "/api/radio/restart", .method = HTTP_POST, .handler = radio_restart_post },
        { .uri = "/api/radio/backup", .method = HTTP_GET, .handler = radio_backup_get },
        { .uri = "/api/radio/restore", .method = HTTP_POST, .handler = radio_restore_post },
        { .uri = "/api/radio/diag", .method = HTTP_POST, .handler = radio_diag_post },
        { .uri = "/api/time", .method = HTTP_GET, .handler = time_get },
        { .uri = "/api/time", .method = HTTP_POST, .handler = time_post },
        { .uri = "/api/led", .method = HTTP_POST, .handler = led_post },
        { .uri = "/api/ota", .method = HTTP_POST, .handler = ota_post },
        { .uri = "/api/ota/rollback", .method = HTTP_POST, .handler = ota_rollback_post },
        { .uri = "/api/auth", .method = HTTP_GET, .handler = auth_get },
        { .uri = "/api/auth", .method = HTTP_POST, .handler = auth_post },
        { .uri = "/api/login", .method = HTTP_POST, .handler = login_post },
        { .uri = "/api/logout", .method = HTTP_POST, .handler = logout_post },
        { .uri = "/metrics", .method = HTTP_GET, .handler = metrics_get },
#ifdef CONFIG_HTTPD_WS_SUPPORT
        { .uri = "/api/ws", .method = HTTP_GET, .handler = ws_handler,
          .is_websocket = true,
#ifdef CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT
          .ws_pre_handshake_cb = ws_pre_handshake_cb,
#endif
        },
#endif
        /* Must stay last: catches captive-portal probes and unknown paths. */
        { .uri = "/*", .method = HTTP_GET, .handler = fallback_get },
    };

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        esp_err_t err = httpd_register_uri_handler(server, &routes[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", routes[i].uri, esp_err_to_name(err));
            httpd_stop(server);
            return err;
        }
    }

#ifdef CONFIG_HTTPD_WS_SUPPORT
    s_ws_lock = xSemaphoreCreateMutex();
    if (s_ws_lock != NULL) {
        for (int i = 0; i < WS_MAX_CLIENTS; i++) {
            s_ws_fd[i] = -1;
        }
        xTaskCreate(ws_push_task, "ws_push", 4096, NULL, 3, NULL);
    } else {
        ESP_LOGW(TAG, "websocket disabled: no memory for client list");
    }
#endif

    ESP_LOGI(TAG, "web UI on http://<device-ip>/ (%u routes)",
             (unsigned)(sizeof(routes) / sizeof(routes[0])));
    return ESP_OK;
}
