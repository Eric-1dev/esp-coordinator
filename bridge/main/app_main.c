#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "events.h"
#include "ntp.h"
#include "radio_diag.h"
#include "radio_reset.h"
#include "stats.h"
#include "strip_led.h"
#include "tcp_bridge.h"
#include "uart_link.h"
#include "web_ui.h"
#include "wifi_mgr.h"

#include <mdns.h>

static const char *TAG = "app";

static void status_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(60000));
        ESP_LOGI(TAG, "heap %u, wifi %s, client %s, uart rx %u, dropped %u",
                 (unsigned)esp_get_free_heap_size(),
                 wifi_mgr_state_str(),
                 tcp_bridge_connected() ? "up" : "down",
                 (unsigned)uart_link_rx_bytes(),
                 (unsigned)uart_link_dropped_bytes());
    }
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
    ESP_LOGI(TAG, "zigbee bridge starting, reset reason: %d, free heap: %u",
             (int)reset_reason, (unsigned)esp_get_free_heap_size());
    if (reset_reason == ESP_RST_BROWNOUT) {
        ESP_LOGW(TAG, "previous reset was a brownout: 3.3 V rail sagged, check 5 V supply/cable");
    }

    /* Event log first so the boot record lands in the ring buffer. */
    events_init();

    /* lwIP must be up before the first socket() call: the TCP task starts
     * immediately in tcp_bridge_start(). */
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* Radio link next: the H2 emits its NCP boot frame a few ms after reset,
     * so have the UART draining before anything can reset it. */
    ESP_ERROR_CHECK(uart_link_init(CONFIG_BRIDGE_UART_TX,
                                   CONFIG_BRIDGE_UART_RX,
                                   CONFIG_BRIDGE_UART_BAUD));

    /* Radio reset is done in software: the bridge injects NCP_RESET into the
     * UART link, so no wire to the radio's RST/EN button is needed. */
    esp_err_t rst_err = radio_reset_init();
    if (rst_err != ESP_OK) {
        ESP_LOGW(TAG, "radio reset init failed: %s", esp_err_to_name(rst_err));
    }

    /* WS2812B strip around the enclosure (RMT) + GPIO4 effect button. */
    esp_err_t strip_err = strip_led_init();
    if (strip_err != ESP_OK) {
        ESP_LOGW(TAG, "strip LED init failed: %s", esp_err_to_name(strip_err));
    }

    ESP_ERROR_CHECK(tcp_bridge_start((uint16_t)CONFIG_BRIDGE_TCP_PORT));

    /* Wi-Fi credentials and the IP mode live in NVS and are edited via the
     * web UI. Until a network is configured, a provisioning AP is started. */
    ESP_ERROR_CHECK(wifi_mgr_start());

    ESP_ERROR_CHECK(web_ui_start());

    /* Advertise the device on the LAN: http://zigbee-bridge.local/ (the name
     * follows CONFIG_BRIDGE_HOSTNAME). Best-effort: a missing mDNS reply only
     * means opening the UI by IP, as before. */
    if (mdns_init() == ESP_OK) {
        mdns_hostname_set(CONFIG_BRIDGE_HOSTNAME);
        mdns_instance_name_set("Zigbee Bridge");
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
        ESP_LOGI(TAG, "mDNS: http://%s.local/", CONFIG_BRIDGE_HOSTNAME);
    } else {
        ESP_LOGW(TAG, "mDNS init failed");
    }

    /* 24 h traffic history for the web UI: per-minute deltas, esp_timer. */
    esp_err_t stats_err = traffic_stats_init();
    if (stats_err != ESP_OK) {
        ESP_LOGW(TAG, "stats init failed: %s", esp_err_to_name(stats_err));
    }

    /* SNTP with the stored server/timezone (starts once the netif is up). */
    bridge_settings_t ntp_cfg;
    wifi_mgr_get_config(&ntp_cfg);
    ntp_apply(ntp_cfg.ntp_server, ntp_cfg.tz);

    /* Best-effort radio health polling (GET_DIAGNOSTICS) for the UI and the
     * strip LED alert; skipped while a TCP host owns the NCP link. */
    radio_diag_init();

    xTaskCreate(status_task, "status", 3072, NULL, 3, NULL);
}
