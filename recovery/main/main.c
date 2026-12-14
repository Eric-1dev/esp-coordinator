/*
 * Recovery application for the Zigbee bridge.
 *
 * This image lives in the "recovery_app" (app,test) partition and is never written
 * by OTA. The second-stage bootloader boots it when GPIO4 is held low for
 * CONFIG_BOOTLOADER_HOLD_TIME_GPIO seconds after reset (CONFIG_BOOTLOADER_APP_TEST).
 *
 * Its only job is to bring up an open access point and a minimal HTTP page that
 * writes a normal bridge image into the passive OTA slot and reboots.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "strip_led.h"

static const char *TAG = "recovery";

#define AP_SSID_PREFIX "zigbee-bridge-recovery"
#define AP_CHANNEL 6
#define AP_MAX_STA 4
/* 11 dBm in 0.25 dBm units; see wifi_start_ap(). */
#define AP_TX_POWER_QDBM (11 * 4)

#define OTA_BUF_SIZE 4096
#define OTA_REPORT_STEP (128 * 1024)

extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");

static void schedule_restart(uint32_t delay_ms);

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

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *msg)
{
    char buf[256];
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"error\":\"%s\"}", msg);
    return send_json(req, status, buf);
}

static esp_err_t send_ok(httpd_req_t *req)
{
    return send_json(req, "200 OK", "{\"ok\":true}");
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
        esp_timer_start_once(timer, (uint64_t)delay_ms * 1000);
    } else {
        ESP_LOGE(TAG, "restart timer create failed");
    }
}

/* ------------------------------------------------------------------ */
/* HTTP handlers                                                       */
/* ------------------------------------------------------------------ */

static esp_err_t index_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, (const char *)index_html_start,
                           index_html_end - index_html_start);
}

/* Write into the OTA slot that is NOT the last one selected for boot. When
 * running from the test partition esp_ota_get_next_update_partition(NULL)
 * would always return ota_0, throwing away a possibly good ota_1. Passing the
 * boot partition keeps the last main image intact while the new one is tried. */
static const esp_partition_t *ota_target(void)
{
    return esp_ota_get_next_update_partition(esp_ota_get_boot_partition());
}

static esp_err_t status_get(httpd_req_t *req)
{
    const esp_app_desc_t *app = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = ota_target();

    char buf[448];
    snprintf(buf, sizeof(buf),
             "{\"ok\":true,\"mode\":\"recovery\",\"project\":\"%s\",\"version\":\"%s\","
             "\"running\":\"%s\",\"target\":\"%s\",\"target_size\":%u,"
             "\"free_heap\":%u,\"uptime_ms\":%lld}",
             app->project_name, app->version,
             running != NULL ? running->label : "?",
             next != NULL ? next->label : "?",
             next != NULL ? (unsigned)next->size : 0,
             (unsigned)esp_get_free_heap_size(),
             (long long)(esp_timer_get_time() / 1000));
    return send_json(req, "200 OK", buf);
}

/* Raw bridge application image (build/zigbee-bridge.bin, NOT the merged
 * factory.bin) streamed as the POST body. It is written into the passive OTA
 * slot, validated by esp_ota_end(), then selected for the next boot. */
static esp_err_t ota_post(httpd_req_t *req)
{
    /* The body may be abandoned on error; do not reuse this socket. */
    httpd_resp_set_hdr(req, "Connection", "close");

    if (!ota_acquire()) {
        return send_error(req, "409 Conflict", "Загрузка уже выполняется");
    }

    const esp_partition_t *update = ota_target();
    if (update == NULL) {
        ota_release();
        return send_error(req, "409 Conflict", "Нет OTA-раздела для записи");
    }
    if (req->content_len <= 0) {
        ota_release();
        return send_error(req, "400 Bad Request", "Пустой файл прошивки");
    }
    if ((size_t)req->content_len > update->size) {
        ota_release();
        char msg[160];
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
    ESP_LOGW(TAG, "OTA: writing %u bytes to %s", (unsigned)req->content_len,
             update->label);

    char *buf = malloc(OTA_BUF_SIZE);
    if (buf == NULL) {
        esp_ota_abort(handle);
        ota_release();
        return send_error(req, "500 Internal Server Error", "Нет памяти для буфера");
    }

    size_t remaining = (size_t)req->content_len;
    size_t written = 0;
    size_t next_report = OTA_REPORT_STEP;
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
        if (written >= next_report) {
            ESP_LOGW(TAG, "OTA: %u/%u bytes", (unsigned)written,
                     (unsigned)req->content_len);
            next_report += OTA_REPORT_STEP;
        }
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
    ESP_LOGW(TAG, "OTA: %u bytes written to %s, rebooting",
             (unsigned)written, update->label);

    esp_err_t rc = send_ok(req);
    schedule_restart(800);
    return rc;
}

static esp_err_t fallback_get(httpd_req_t *req)
{
    if (strncmp(req->uri, "/api/", 5) == 0) {
        return send_error(req, "404 Not Found", "Неизвестный метод API");
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t favicon_get(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

/* ------------------------------------------------------------------ */
/* Wi-Fi AP + HTTP server                                              */
/* ------------------------------------------------------------------ */

static esp_err_t wifi_start_ap(void)
{
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK) {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK) {
        return err;
    }
    if (esp_netif_create_default_wifi_ap() == NULL) {
        return ESP_FAIL;
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);

    char ssid[33];
    snprintf(ssid, sizeof(ssid), "%s-%02X%02X", AP_SSID_PREFIX, mac[4], mac[5]);

    wifi_config_t ap = { 0 };
    strlcpy((char *)ap.ap.ssid, ssid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(ssid);
    ap.ap.channel = AP_CHANNEL;
    ap.ap.max_connection = AP_MAX_STA;
    ap.ap.authmode = WIFI_AUTH_OPEN;

    err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_wifi_start();
    if (err != ESP_OK) {
        return err;
    }

    /* Every dBm of PA output costs current, and the recovery AP is used with
     * the phone/laptop right next to the board. Cap the 20 dBm default: an
     * upload also erases and writes the flash, and on a weak USB port the
     * combined load is enough to trip the brownout detector mid-OTA. */
    err = esp_wifi_set_max_tx_power(AP_TX_POWER_QDBM);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "max tx power: %s (staying at default)", esp_err_to_name(err));
    }

    ESP_LOGW(TAG, "recovery AP \"%s\" is up, open http://192.168.4.1/", ssid);
    return ESP_OK;
}

static esp_err_t http_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 8;
    config.max_open_sockets = 4;
    config.stack_size = 8192;
    config.lru_purge_enable = true;
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        return err;
    }

    const httpd_uri_t routes[] = {
        { .uri = "/", .method = HTTP_GET, .handler = index_get },
        { .uri = "/api/status", .method = HTTP_GET, .handler = status_get },
        { .uri = "/api/ota", .method = HTTP_POST, .handler = ota_post },
        { .uri = "/favicon.ico", .method = HTTP_GET, .handler = favicon_get },
        /* Must stay last: catches captive-portal probes and unknown paths. */
        { .uri = "/*", .method = HTTP_GET, .handler = fallback_get },
    };

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        err = httpd_register_uri_handler(server, &routes[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", routes[i].uri, esp_err_to_name(err));
            httpd_stop(server);
            return err;
        }
    }

    ESP_LOGI(TAG, "recovery web UI on http://192.168.4.1/ (%u routes)",
             (unsigned)(sizeof(routes) / sizeof(routes[0])));
    return ESP_OK;
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    esp_reset_reason_t reset_reason = esp_reset_reason();
    ESP_LOGW(TAG, "RECOVERY MODE, version %s, reset reason %d",
             esp_app_get_description()->version, (int)reset_reason);
    if (reset_reason == ESP_RST_BROWNOUT) {
        ESP_LOGW(TAG, "previous reset was a brownout: 3.3 V rail sagged, check 5 V supply/cable");
    }

    /* Red walking-dot indicator on the case LED strip (GPIO32), so recovery
     * mode is obvious at a glance. Cosmetic: warn-only on failure. */
    err = recovery_led_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "LED indicator disabled: %s", esp_err_to_name(err));
    }

    ESP_ERROR_CHECK(wifi_start_ap());
    ESP_ERROR_CHECK(http_start());
}
