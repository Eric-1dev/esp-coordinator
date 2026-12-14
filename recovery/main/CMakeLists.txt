idf_component_register(
    SRCS "main.c" "strip_led.c"
    INCLUDE_DIRS "."
    EMBED_FILES "web/index.html"
    REQUIRES nvs_flash esp_wifi esp_netif esp_event lwip esp_http_server
             esp_app_format app_update esp_timer esp_hw_support
             esp_driver_rmt
)
