#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_netif.h"
#include "esp_wifi.h"

#include "settings.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char ip[SETTINGS_IP_STR_MAX];
    char netmask[SETTINGS_IP_STR_MAX];
    char gateway[SETTINGS_IP_STR_MAX];
    char dns[SETTINGS_IP_STR_MAX];
} wifi_lease_t;

/**
 * Bring up Wi-Fi STA with the stored settings. If there is no saved network,
 * or the station cannot connect, a provisioning SoftAP is started so the web
 * UI stays reachable.
 */
esp_err_t wifi_mgr_start(void);

/** Copy the configuration currently used by the station. */
void wifi_mgr_get_config(bridge_settings_t *out);

/** Update NTP server/TZ in the in-RAM config after settings_save(). */
void wifi_mgr_set_time_config(const char *ntp_server, const char *tz);

bool wifi_mgr_connected(void);
bool wifi_mgr_ap_active(void);
const char *wifi_mgr_ap_ssid(void);

/** "online", "connecting", "provisioning" or "unconfigured". */
const char *wifi_mgr_state_str(void);

/** Current RSSI in dBm (0 when not connected). */
int wifi_mgr_rssi(void);

/** Addresses currently assigned to the STA interface, as strings. */
void wifi_mgr_snapshot_lease(wifi_lease_t *out);

/** Current DHCP/static lease of the STA interface (fails when offline). */
esp_err_t wifi_mgr_get_lease(wifi_lease_t *out);

/**
 * Temporarily join the given network with DHCP and return the lease, so the
 * UI can offer "use DHCP values" before freezing them as static settings.
 * The previous station configuration is restored afterwards.
 */
esp_err_t wifi_mgr_probe_lease(const char *ssid, const char *password,
                               wifi_lease_t *out, uint32_t timeout_ms);

/** Blocking scan. The caller must free *records. */
esp_err_t wifi_mgr_scan(wifi_ap_record_t **records, uint16_t *count);

/** IP address of the provisioning SoftAP (for the captive DNS responder). */
bool wifi_mgr_ap_ip(esp_ip4_addr_t *out);

#ifdef __cplusplus
}
#endif
