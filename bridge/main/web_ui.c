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
#include "radio_reset.h"
#include "settings.h"
#include "stats.h"
#include "strip_led.h"
#include "tcp_bridge.h"
#include "uart_link.h"
#include "wifi_mgr.h"

static const char *TAG = "web";

#define BODY_MAX 768

extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");
extern const uint8_t style_css_start[] asm("_binary_style_css_start");
extern const uint8_t style_css_end[] asm("_binary_style_css_end");
extern const uint8_t app_js_start[] asm("_binary_app_js_start");
extern const uint8_t app_js_end[] asm("_binary_app_js_end");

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
/* Static assets                                                       */
/* ------------------------------------------------------------------ */

static esp_err_t send_asset(httpd_req_t *req, const char *type,
                            const uint8_t *start, const uint8_t *end)
{
    httpd_resp_set_type(req, type);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, (const char *)start, (ssize_t)(end - start));
}

static esp_err_t index_get(httpd_req_t *req)
{
    return send_asset(req, "text/html; charset=utf-8", index_html_start, index_html_end);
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

static esp_err_t status_get(httpd_req_t *req)
{
    char buf[2304];
    jw_t w;
    jw_init(&w, buf, sizeof(buf));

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
    jw_raw(&w, "}");

    return send_json(req, "200 OK", &w);
}

static esp_err_t history_get(httpd_req_t *req)
{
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
    /* Ring holds 32 records; one JSON object per event. */
    event_record_t events[32];
    size_t n = events_copy(events, sizeof(events) / sizeof(events[0]));

    char *buf = malloc(128 + n * 128);
    if (buf == NULL) {
        return send_error(req, "500 Internal Server Error", "Нет памяти");
    }

    jw_t w;
    jw_init(&w, buf, 128 + n * 128);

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
        jw_raw(&w, ",\"detail\":");
        jw_string(&w, events[i].detail);
        jw_raw(&w, "}");
    }
    jw_raw(&w, "]}");

    esp_err_t rc = send_json(req, "200 OK", &w);
    free(buf);
    return rc;
}

static esp_err_t config_get(httpd_req_t *req)
{
    char buf[512];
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
    char body[BODY_MAX];
    esp_err_t err = read_body(req, body, sizeof(body));
    if (err == ESP_ERR_INVALID_SIZE) {
        return send_error(req, "413 Payload Too Large", "РЎР»РёС€РєРѕРј Р±РѕР»СЊС€РѕР№ Р·Р°РїСЂРѕСЃ");
    }
    if (err != ESP_OK) {
        return send_error(req, "400 Bad Request", "РќРµ СѓРґР°Р»РѕСЃСЊ РїСЂРѕС‡РёС‚Р°С‚СЊ Р·Р°РїСЂРѕСЃ");
    }

    bridge_settings_t cur;
    wifi_mgr_get_config(&cur);
    bridge_settings_t next = cur;

    char ssid[SETTINGS_SSID_MAX + 1];
    if (!form_value(body, "ssid", ssid, sizeof(ssid)) || ssid[0] == '\0') {
        return send_error(req, "400 Bad Request", "РЈРєР°Р¶РёС‚Рµ РёРјСЏ СЃРµС‚Рё (SSID)");
    }
    if (strlen(ssid) > SETTINGS_SSID_MAX) {
        return send_error(req, "400 Bad Request", "SSID РґР»РёРЅРЅРµРµ 32 Р±Р°Р№С‚");
    }
    strlcpy(next.ssid, ssid, sizeof(next.ssid));

    bool keep_password = form_flag(body, "password_keep");
    if (!keep_password) {
        char pass[SETTINGS_PASSWORD_MAX + 1];
        if (form_value(body, "password", pass, sizeof(pass))) {
            size_t len = strlen(pass);
            if (len > SETTINGS_PASSWORD_MAX) {
                return send_error(req, "400 Bad Request", "РџР°СЂРѕР»СЊ РґР»РёРЅРЅРµРµ 64 СЃРёРјРІРѕР»РѕРІ");
            }
            if (len > 0 && len < 8) {
                return send_error(req, "400 Bad Request",
                                  "РџР°СЂРѕР»СЊ WPA2 РґРѕР»Р¶РµРЅ Р±С‹С‚СЊ РЅРµ РєРѕСЂРѕС‡Рµ 8 СЃРёРјРІРѕР»РѕРІ");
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
                              "Р”Р»СЏ СЃС‚Р°С‚РёС‡РµСЃРєРѕРіРѕ IP РЅСѓР¶РЅС‹ Р°РґСЂРµСЃ, РјР°СЃРєР° Рё С€Р»СЋР·");
        }
        form_value(body, "dns", dns, sizeof(dns));

        if (!valid_ipv4(ip) || !valid_ipv4(mask) || !valid_ipv4(gw)) {
            return send_error(req, "400 Bad Request", "РќРµРєРѕСЂСЂРµРєС‚РЅС‹Р№ IPv4-Р°РґСЂРµСЃ");
        }
        if (dns[0] != '\0' && !valid_ipv4(dns)) {
            return send_error(req, "400 Bad Request", "РќРµРєРѕСЂСЂРµРєС‚РЅС‹Р№ DNS-Р°РґСЂРµСЃ");
        }

        esp_ip4_addr_t a;
        esp_netif_str_to_ip4(ip, &a);
        if (a.addr == 0) {
            return send_error(req, "400 Bad Request", "IP-Р°РґСЂРµСЃ РЅРµ РјРѕР¶РµС‚ Р±С‹С‚СЊ 0.0.0.0");
        }

        strlcpy(next.ip, ip, sizeof(next.ip));
        strlcpy(next.netmask, mask, sizeof(next.netmask));
        strlcpy(next.gateway, gw, sizeof(next.gateway));
        strlcpy(next.dns, dns, sizeof(next.dns));
    }

    err = settings_save(&next);
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "РќРµ СѓРґР°Р»РѕСЃСЊ СЃРѕС…СЂР°РЅРёС‚СЊ РЅР°СЃС‚СЂРѕР№РєРё");
    }

    ESP_LOGI(TAG, "config saved: ssid=\"%s\", %s", next.ssid,
             next.dhcp ? "DHCP" : "static");

    esp_err_t rc = send_ok(req);
    schedule_restart(800);
    return rc;
}

static esp_err_t lease_post(httpd_req_t *req)
{
    char body[BODY_MAX];
    esp_err_t err = read_body(req, body, sizeof(body));
    if (err != ESP_OK) {
        return send_error(req, "400 Bad Request", "РќРµ СѓРґР°Р»РѕСЃСЊ РїСЂРѕС‡РёС‚Р°С‚СЊ Р·Р°РїСЂРѕСЃ");
    }

    bridge_settings_t cfg;
    wifi_mgr_get_config(&cfg);

    char ssid[SETTINGS_SSID_MAX + 1];
    if (!form_value(body, "ssid", ssid, sizeof(ssid)) || ssid[0] == '\0') {
        strlcpy(ssid, cfg.ssid, sizeof(ssid));
    }
    if (ssid[0] == '\0') {
        return send_error(req, "400 Bad Request", "РЎРЅР°С‡Р°Р»Р° СѓРєР°Р¶РёС‚Рµ РёРјСЏ СЃРµС‚Рё (SSID)");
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
                          "РќРµ СѓРґР°Р»РѕСЃСЊ РїРѕР»СѓС‡РёС‚СЊ Р°РґСЂРµСЃ РїРѕ DHCP. РџСЂРѕРІРµСЂСЊС‚Рµ SSID Рё РїР°СЂРѕР»СЊ.");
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
    wifi_ap_record_t *recs = NULL;
    uint16_t count = 0;
    esp_err_t err = wifi_mgr_scan(&recs, &count);

    if (err == ESP_ERR_WIFI_STATE) {
        return send_error(req, "409 Conflict",
                          "Wi-Fi Р·Р°РЅСЏС‚ РїРѕРґРєР»СЋС‡РµРЅРёРµРј, РїРѕРІС‚РѕСЂРёС‚Рµ С‡РµСЂРµР· СЃРµРєСѓРЅРґСѓ");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "РЎРєР°РЅРёСЂРѕРІР°РЅРёРµ РЅРµ СѓРґР°Р»РѕСЃСЊ");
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
        return send_error(req, "500 Internal Server Error", "РќРµС‚ РїР°РјСЏС‚Рё");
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
    esp_err_t rc = send_ok(req);
    schedule_restart(500);
    return rc;
}

static esp_err_t factory_post(httpd_req_t *req)
{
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
    if (!radio_reset_available()) {
        return send_error(req, "409 Conflict", "РЎР±СЂРѕСЃ СЂР°РґРёРѕ РЅРµРґРѕСЃС‚СѓРїРµРЅ");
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

/* Switch back to the other (previously flashed) OTA partition and reboot.
 * Used after a bad firmware upload: the old image stays intact in its slot. */
static esp_err_t ota_rollback_post(httpd_req_t *req)
{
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
    /* The body may be abandoned on error; do not reuse this socket. */
    httpd_resp_set_hdr(req, "Connection", "close");

    if (!ota_acquire()) {
        return send_error(req, "409 Conflict", "РћР±РЅРѕРІР»РµРЅРёРµ СѓР¶Рµ РІС‹РїРѕР»РЅСЏРµС‚СЃСЏ");
    }

    const esp_partition_t *update = esp_ota_get_next_update_partition(NULL);
    if (update == NULL) {
        ota_release();
        return send_error(req, "409 Conflict",
                          "Р’ СЌС‚РѕР№ РїСЂРѕС€РёРІРєРµ РЅРµС‚ РІС‚РѕСЂРѕРіРѕ OTA-СЂР°Р·РґРµР»Р°");
    }
    if (req->content_len <= 0) {
        ota_release();
        return send_error(req, "400 Bad Request", "РџСѓСЃС‚РѕР№ С„Р°Р№Р» РїСЂРѕС€РёРІРєРё");
    }
    if ((size_t)req->content_len > update->size) {
        ota_release();
        char msg[128];
        snprintf(msg, sizeof(msg), "РћР±СЂР°Р· %u Р‘ Р±РѕР»СЊС€Рµ OTA-СЂР°Р·РґРµР»Р° %u Р‘",
                 (unsigned)req->content_len, (unsigned)update->size);
        return send_error(req, "413 Payload Too Large", msg);
    }

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(update, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin(%s): %s", update->label, esp_err_to_name(err));
        ota_release();
        return send_error(req, "500 Internal Server Error",
                          "РќРµ СѓРґР°Р»РѕСЃСЊ РЅР°С‡Р°С‚СЊ РѕР±РЅРѕРІР»РµРЅРёРµ");
    }

    char *buf = malloc(OTA_BUF_SIZE);
    if (buf == NULL) {
        esp_ota_abort(handle);
        ota_release();
        return send_error(req, "500 Internal Server Error", "РќРµС‚ РїР°РјСЏС‚Рё РґР»СЏ Р±СѓС„РµСЂР°");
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
        return send_error(req, "500 Internal Server Error", "Р—Р°РіСЂСѓР·РєР° РїСЂРµСЂРІР°РЅР°");
    }

    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ota_release();
        ESP_LOGE(TAG, "esp_ota_end: %s", esp_err_to_name(err));
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
            return send_error(req, "422 Unprocessable Entity",
                              "Р¤Р°Р№Р» РЅРµ РїРѕС…РѕР¶ РЅР° РѕР±СЂР°Р· РїСЂРѕС€РёРІРєРё (РЅСѓР¶РµРЅ build/zigbee-bridge.bin)");
        }
        return send_error(req, "500 Internal Server Error",
                          "РќРµ СѓРґР°Р»РѕСЃСЊ РїСЂРѕРІРµСЂРёС‚СЊ РѕР±СЂР°Р·");
    }

    err = esp_ota_set_boot_partition(update);
    if (err != ESP_OK) {
        ota_release();
        ESP_LOGE(TAG, "esp_ota_set_boot_partition: %s", esp_err_to_name(err));
        return send_error(req, "500 Internal Server Error",
                          "РќРµ СѓРґР°Р»РѕСЃСЊ РїРµСЂРµРєР»СЋС‡РёС‚СЊ Р·Р°РіСЂСѓР·РѕС‡РЅС‹Р№ СЂР°Р·РґРµР»");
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
/* Fallback                                                            */
/* ------------------------------------------------------------------ */

static esp_err_t fallback_get(httpd_req_t *req)
{
    if (strncmp(req->uri, "/api/", 5) == 0) {
        return send_error(req, "404 Not Found", "РќРµРёР·РІРµСЃС‚РЅС‹Р№ РјРµС‚РѕРґ API");
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, NULL, 0);
}

esp_err_t web_ui_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 19;
    config.max_open_sockets = 5;
    config.stack_size = 8192;
    config.lru_purge_enable = true;
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;

    httpd_handle_t server = NULL;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &config), TAG, "httpd_start failed");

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
        { .uri = "/api/led", .method = HTTP_POST, .handler = led_post },
        { .uri = "/api/ota", .method = HTTP_POST, .handler = ota_post },
        { .uri = "/api/ota/rollback", .method = HTTP_POST, .handler = ota_rollback_post },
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

    ESP_LOGI(TAG, "web UI on http://<device-ip>/ (%u routes)",
             (unsigned)(sizeof(routes) / sizeof(routes[0])));
    return ESP_OK;
}
