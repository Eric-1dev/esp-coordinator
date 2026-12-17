idf_component_register(
    SRCS "app_main.c" "settings.c" "wifi_mgr.c" "tcp_bridge.c" "uart_link.c"
         "web_ui.c" "dns_hijack.c" "radio_reset.c" "radio_backup.c" "radio_diag.c"
         "stats.c" "events.c" "strip_led.c" "ntp.c"
    INCLUDE_DIRS "."
    EMBED_FILES "web/index.html" "web/style.css" "web/app.js" "web/login.html"
    REQUIRES nvs_flash esp_wifi esp_netif esp_event lwip esp_driver_uart
             esp_driver_gpio esp_driver_rmt esp_http_server esp_app_format
             esp_timer app_update mbedtls espressif__mdns
)