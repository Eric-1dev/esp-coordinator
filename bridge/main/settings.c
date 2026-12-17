#include "settings.h"

#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "settings";

#define NVS_NAMESPACE "bridge"

static void get_str(nvs_handle_t h, const char *key, char *out, size_t cap,
                    const char *def)
{
    size_t len = cap;
    if (nvs_get_str(h, key, out, &len) != ESP_OK) {
        strlcpy(out, def, cap);
    }
}

void settings_defaults(bridge_settings_t *out)
{
    memset(out, 0, sizeof(*out));
    out->dhcp = true;
    strlcpy(out->ntp_server, "pool.ntp.org", sizeof(out->ntp_server));
    strlcpy(out->tz, "MSK-3", sizeof(out->tz));
}

esp_err_t settings_load(bridge_settings_t *out)
{
    settings_defaults(out);

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        return err;
    }

    get_str(h, "ssid", out->ssid, sizeof(out->ssid), "");
    get_str(h, "pass", out->password, sizeof(out->password), "");
    get_str(h, "ip", out->ip, sizeof(out->ip), "");
    get_str(h, "mask", out->netmask, sizeof(out->netmask), "");
    get_str(h, "gw", out->gateway, sizeof(out->gateway), "");
    get_str(h, "dns", out->dns, sizeof(out->dns), "");
    get_str(h, "wuser", out->web_user, sizeof(out->web_user), "");
    get_str(h, "wpass", out->web_pass, sizeof(out->web_pass), "");
    get_str(h, "ntp", out->ntp_server, sizeof(out->ntp_server), "pool.ntp.org");
    get_str(h, "tz", out->tz, sizeof(out->tz), "MSK-3");

    uint8_t dhcp = 1;
    if (nvs_get_u8(h, "dhcp", &dhcp) == ESP_OK) {
        out->dhcp = dhcp != 0;
    }

    nvs_close(h);
    return ESP_OK;
}

esp_err_t settings_save(const bridge_settings_t *cfg)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open for write failed: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_set_str(h, "ssid", cfg->ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, "pass", cfg->password);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, "ip", cfg->ip);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, "mask", cfg->netmask);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, "gw", cfg->gateway);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, "dns", cfg->dns);
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(h, "dhcp", cfg->dhcp ? 1 : 0);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, "wuser", cfg->web_user);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, "wpass", cfg->web_pass);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, "ntp", cfg->ntp_server);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, "tz", cfg->tz);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }

    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "settings save failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t settings_erase(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_all(h);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}
