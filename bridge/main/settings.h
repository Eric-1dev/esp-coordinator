#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SETTINGS_SSID_MAX     32
#define SETTINGS_PASSWORD_MAX 64
#define SETTINGS_IP_STR_MAX   16
#define SETTINGS_USER_MAX     32
#define SETTINGS_NTP_MAX      64
#define SETTINGS_TZ_MAX       32

typedef struct {
    char ssid[SETTINGS_SSID_MAX + 1];
    char password[SETTINGS_PASSWORD_MAX + 1];
    bool dhcp;
    char ip[SETTINGS_IP_STR_MAX];
    char netmask[SETTINGS_IP_STR_MAX];
    char gateway[SETTINGS_IP_STR_MAX];
    char dns[SETTINGS_IP_STR_MAX];
    /* Web UI login (HTTP Basic). Empty user = authentication disabled. */
    char web_user[SETTINGS_USER_MAX + 1];
    char web_pass[SETTINGS_PASSWORD_MAX + 1];
    /* SNTP: NTP server name and POSIX TZ string (wall-clock in the UI). */
    char ntp_server[SETTINGS_NTP_MAX + 1];
    char tz[SETTINGS_TZ_MAX + 1];
} bridge_settings_t;

/** Fill the struct with factory defaults (DHCP, no network selected). */
void settings_defaults(bridge_settings_t *out);

/** Read the stored configuration; missing keys fall back to defaults. */
esp_err_t settings_load(bridge_settings_t *out);

/** Persist the configuration in NVS. */
esp_err_t settings_save(const bridge_settings_t *cfg);

/** Erase everything from NVS (factory reset). */
esp_err_t settings_erase(void);

#ifdef __cplusplus
}
#endif
