#include "wifi_mgr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dns_hijack.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "ntp.h"
#include "sdkconfig.h"

static const char *TAG = "wifi";

#define STA_RETRY_BEFORE_AP   6
#define STA_RETRY_INTERVAL_MS 3000
#define STA_AP_RETRY_MS       30000
#define BOOT_AP_TIMEOUT_US    (45LL * 1000 * 1000)

typedef enum {
    WIFI_MGR_OFFLINE = 0,
    WIFI_MGR_CONNECTING,
    WIFI_MGR_ONLINE,
    WIFI_MGR_PROVISIONING,
} mgr_state_t;

static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_probe_lock;

static bridge_settings_t s_cfg;
static bool s_connected;
static bool s_sta_linked;
static bool s_ap_active;
static char s_ap_ssid[33];
static int s_retry;
static int s_rssi;
static int64_t s_last_attempt_us;
static int64_t s_last_rssi_us;
static int64_t s_boot_us;
static wifi_lease_t s_lease;

/* DHCP preview ("get settings via DHCP") state. */
static bool s_probe_active;
static bool s_probe_attempted;
static bool s_probe_got;
static bool s_probe_failed;
static wifi_lease_t s_probe_lease;

static void lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

static void lease_from_netif_locked(void)
{
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(s_sta_netif, &info) == ESP_OK) {
        esp_ip4addr_ntoa(&info.ip, s_lease.ip, sizeof(s_lease.ip));
        esp_ip4addr_ntoa(&info.netmask, s_lease.netmask, sizeof(s_lease.netmask));
        esp_ip4addr_ntoa(&info.gw, s_lease.gateway, sizeof(s_lease.gateway));
    }

    esp_netif_dns_info_t dns;
    s_lease.dns[0] = '\0';
    if (esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK &&
        dns.ip.type == ESP_IPADDR_TYPE_V4) {
        esp_ip4addr_ntoa(&dns.ip.u_addr.ip4, s_lease.dns, sizeof(s_lease.dns));
    }
}

static void update_rssi_locked(void)
{
    int rssi = 0;
    if (esp_wifi_sta_get_rssi(&rssi) == ESP_OK) {
        s_rssi = rssi;
    }
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        return;
    }

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        lock();
        s_sta_linked = true;
        if (!s_cfg.dhcp) {
            /* No GOT_IP event with a static address: use the configured one. */
            lease_from_netif_locked();
            s_connected = true;
            s_retry = 0;
        }
        update_rssi_locked();
        unlock();
        /* The interface is up (static IP case); SNTP can start. */
        ntp_network_up();
        return;
    }

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
        lock();
        s_sta_linked = false;
        s_connected = false;
        s_retry++;
        s_last_attempt_us = esp_timer_get_time();
        if (s_probe_active && s_probe_attempted) {
            s_probe_failed = true;
        }
        if (ev->reason != WIFI_REASON_ASSOC_LEAVE) {
            ESP_LOGW(TAG, "disconnected (reason %d), attempt %d", ev->reason, s_retry);
        }
        unlock();
        return;
    }

    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        lock();
        s_connected = true;
        s_sta_linked = true;
        s_retry = 0;
        lease_from_netif_locked();
        update_rssi_locked();
        if (s_probe_active) {
            s_probe_lease = s_lease;
            s_probe_got = true;
        }
        int rssi = s_rssi;
        char dns[SETTINGS_IP_STR_MAX];
        strlcpy(dns, s_lease.dns, sizeof(dns));
        unlock();
        ESP_LOGI(TAG, "got ip " IPSTR ", rssi %d dBm, dns %s",
                 IP2STR(&ev->ip_info.ip), rssi, dns);
        ntp_network_up();
        return;
    }
}

static esp_err_t parse_ip4(const char *str, uint32_t *out)
{
    esp_ip4_addr_t addr;
    if (str == NULL || str[0] == '\0' || esp_netif_str_to_ip4(str, &addr) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = addr.addr;
    return ESP_OK;
}

/* Push Wi-Fi credentials and the IP mode to the driver/netif. */
static esp_err_t sta_apply(const bridge_settings_t *cfg)
{
    wifi_config_t wc = { 0 };
    size_t len = strlen(cfg->ssid);
    if (len > sizeof(wc.sta.ssid)) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(wc.sta.ssid, cfg->ssid, len);
    len = strlen(cfg->password);
    if (len > sizeof(wc.sta.password)) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(wc.sta.password, cfg->password, len);
    wc.sta.threshold.authmode =
        (cfg->password[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wc);
    if (err != ESP_OK) {
        return err;
    }

    if (cfg->dhcp) {
        esp_netif_dhcpc_stop(s_sta_netif); /* ignore "already stopped" */
        err = esp_netif_dhcpc_start(s_sta_netif);
        if (err == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
            err = ESP_OK;
        }
        return err;
    }

    esp_netif_ip_info_t ip = { 0 };
    esp_err_t e_ip = parse_ip4(cfg->ip, &ip.ip.addr);
    esp_err_t e_mask = parse_ip4(cfg->netmask, &ip.netmask.addr);
    esp_err_t e_gw = parse_ip4(cfg->gateway, &ip.gw.addr);
    if (e_ip != ESP_OK || e_mask != ESP_OK || e_gw != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_netif_dhcpc_stop(s_sta_netif);
    err = esp_netif_set_ip_info(s_sta_netif, &ip);
    if (err != ESP_OK) {
        return err;
    }

    if (cfg->dns[0] != '\0') {
        esp_netif_dns_info_t dns = { 0 };
        dns.ip.type = ESP_IPADDR_TYPE_V4;
        if (parse_ip4(cfg->dns, &dns.ip.u_addr.ip4.addr) == ESP_OK) {
            esp_netif_set_dns_info(s_sta_netif, ESP_NETIF_DNS_MAIN, &dns);
        }
    }
    return ESP_OK;
}

static void ap_start_once(void)
{
    lock();
    if (s_ap_active) {
        unlock();
        return;
    }
    unlock();

    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);

    char ssid[33];
    snprintf(ssid, sizeof(ssid), "%s-%02X%02X", CONFIG_BRIDGE_HOSTNAME, mac[4], mac[5]);

    wifi_config_t ap = { 0 };
    strlcpy((char *)ap.ap.ssid, ssid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(ssid);
    ap.ap.authmode = WIFI_AUTH_OPEN;
    ap.ap.max_connection = 4;
    ap.ap.channel = CONFIG_BRIDGE_AP_CHANNEL;

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AP: set_mode failed: %s", esp_err_to_name(err));
        return;
    }
    err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AP: set_config failed: %s", esp_err_to_name(err));
        return;
    }
    esp_wifi_start();

    lock();
    s_ap_active = true;
    strlcpy(s_ap_ssid, ssid, sizeof(s_ap_ssid));
    unlock();

    dns_hijack_start();

    ESP_LOGW(TAG, "provisioning AP \"%s\" is up, open http://192.168.4.1/", ssid);
}

static void supervisor_task(void *arg)
{
    (void)arg;

    vTaskDelay(pdMS_TO_TICKS(200));

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));

        int64_t now = esp_timer_get_time();

        lock();
        if (s_probe_active) {
            unlock();
            continue;
        }
        bool connected = s_connected;
        bool linked = s_sta_linked;
        bool ap_active = s_ap_active;
        int retry = s_retry;
        bool have_ssid = s_cfg.ssid[0] != '\0';
        int64_t last_attempt = s_last_attempt_us;
        unlock();

        if (!have_ssid) {
            ap_start_once();
            continue;
        }

        if (connected) {
            bool refresh = false;
            lock();
            if (now - s_last_rssi_us > 5000000LL) {
                s_last_rssi_us = now;
                refresh = true;
            }
            unlock();
            if (refresh) {
                int rssi = 0;
                if (esp_wifi_sta_get_rssi(&rssi) == ESP_OK) {
                    lock();
                    s_rssi = rssi;
                    unlock();
                }
            }
            continue;
        }

        if (!ap_active && (retry >= STA_RETRY_BEFORE_AP ||
                           now - s_boot_us > BOOT_AP_TIMEOUT_US)) {
            ap_start_once();
            continue;
        }

        int64_t interval_us = (ap_active ? STA_AP_RETRY_MS : STA_RETRY_INTERVAL_MS) * 1000LL;
        if (now - last_attempt < interval_us) {
            continue;
        }
        if (linked) {
            /* Associated, but still waiting for a DHCP lease. */
            lock();
            s_last_attempt_us = now;
            unlock();
            continue;
        }

        lock();
        s_last_attempt_us = now;
        unlock();
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "connect failed: %s", esp_err_to_name(err));
        }
    }
}

esp_err_t wifi_mgr_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_probe_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL || s_probe_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ESP_RETURN_ON_ERROR(settings_load(&s_cfg), TAG, "settings load failed");

    s_boot_us = esp_timer_get_time();

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (s_sta_netif == NULL || s_ap_netif == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_netif_set_hostname(s_sta_netif, CONFIG_BRIDGE_HOSTNAME);

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "esp_wifi_init failed");

    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
                            WIFI_EVENT, ESP_EVENT_ANY_ID, &on_wifi_event, NULL, NULL),
                        TAG, "wifi handler registration failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
                            IP_EVENT, IP_EVENT_STA_GOT_IP, &on_wifi_event, NULL, NULL),
                        TAG, "ip handler registration failed");

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set_mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");

    /* No modem sleep: the NCP link must not sit behind Wi-Fi powersave. */
    esp_wifi_set_ps(WIFI_PS_NONE);

    esp_err_t err = sta_apply(&s_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "applying stored IP settings failed: %s", esp_err_to_name(err));
    }

    if (s_cfg.ssid[0] != '\0') {
        ESP_LOGI(TAG, "connecting to \"%s\" (%s)", s_cfg.ssid,
                 s_cfg.dhcp ? "DHCP" : "static IP");
    } else {
        ESP_LOGW(TAG, "no Wi-Fi network configured, starting provisioning AP");
    }

    BaseType_t ok = xTaskCreate(supervisor_task, "wifi_sup", 4096, NULL, 5, NULL);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void wifi_mgr_get_config(bridge_settings_t *out)
{
    lock();
    *out = s_cfg;
    unlock();
}

void wifi_mgr_set_time_config(const char *ntp_server, const char *tz)
{
    lock();
    if (ntp_server != NULL) {
        strlcpy(s_cfg.ntp_server, ntp_server, sizeof(s_cfg.ntp_server));
    }
    if (tz != NULL) {
        strlcpy(s_cfg.tz, tz, sizeof(s_cfg.tz));
    }
    unlock();
}

bool wifi_mgr_connected(void)
{
    lock();
    bool v = s_connected;
    unlock();
    return v;
}

bool wifi_mgr_ap_active(void)
{
    lock();
    bool v = s_ap_active;
    unlock();
    return v;
}

const char *wifi_mgr_ap_ssid(void)
{
    static char buf[33];
    lock();
    strlcpy(buf, s_ap_ssid, sizeof(buf));
    unlock();
    return buf;
}

const char *wifi_mgr_state_str(void)
{
    lock();
    mgr_state_t st;
    if (s_connected) {
        st = WIFI_MGR_ONLINE;
    } else if (s_ap_active) {
        st = WIFI_MGR_PROVISIONING;
    } else if (s_cfg.ssid[0] != '\0') {
        st = WIFI_MGR_CONNECTING;
    } else {
        st = WIFI_MGR_OFFLINE;
    }
    unlock();

    switch (st) {
    case WIFI_MGR_ONLINE:
        return "online";
    case WIFI_MGR_PROVISIONING:
        return "provisioning";
    case WIFI_MGR_CONNECTING:
        return "connecting";
    default:
        return "unconfigured";
    }
}

int wifi_mgr_rssi(void)
{
    lock();
    int v = s_connected ? s_rssi : 0;
    unlock();
    return v;
}

void wifi_mgr_snapshot_lease(wifi_lease_t *out)
{
    lock();
    *out = s_lease;
    unlock();
}

esp_err_t wifi_mgr_get_lease(wifi_lease_t *out)
{
    lock();
    if (!s_connected) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    *out = s_lease;
    unlock();
    return ESP_OK;
}

bool wifi_mgr_ap_ip(esp_ip4_addr_t *out)
{
    if (s_ap_netif == NULL) {
        return false;
    }
    lock();
    bool active = s_ap_active;
    unlock();
    if (!active) {
        return false;
    }
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(s_ap_netif, &info) != ESP_OK || info.ip.addr == 0) {
        return false;
    }
    *out = info.ip;
    return true;
}

esp_err_t wifi_mgr_scan(wifi_ap_record_t **records, uint16_t *count)
{
    wifi_scan_config_t scan = { 0 };
    esp_err_t err = esp_wifi_scan_start(&scan, true);
    if (err != ESP_OK) {
        return err;
    }

    uint16_t num = 0;
    err = esp_wifi_scan_get_ap_num(&num);
    if (err != ESP_OK) {
        esp_wifi_clear_ap_list();
        return err;
    }
    if (num > 40) {
        num = 40;
    }
    if (num == 0) {
        esp_wifi_clear_ap_list();
        *records = NULL;
        *count = 0;
        return ESP_OK;
    }

    wifi_ap_record_t *recs = calloc(num, sizeof(*recs));
    if (recs == NULL) {
        esp_wifi_clear_ap_list();
        return ESP_ERR_NO_MEM;
    }

    uint16_t got = num;
    err = esp_wifi_scan_get_ap_records(&got, recs);
    if (err != ESP_OK) {
        free(recs);
        esp_wifi_clear_ap_list();
        return err;
    }

    *records = recs;
    *count = got;
    return ESP_OK;
}

esp_err_t wifi_mgr_probe_lease(const char *ssid, const char *password,
                               wifi_lease_t *out, uint32_t timeout_ms)
{
    if (ssid == NULL || ssid[0] == '\0' || strlen(ssid) > SETTINGS_SSID_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(s_probe_lock, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }

    bridge_settings_t orig;
    wifi_mgr_get_config(&orig);

    /* Already on that network with DHCP? Just report the live lease. */
    if (wifi_mgr_connected() && orig.dhcp && strcmp(orig.ssid, ssid) == 0 &&
        (password == NULL || strcmp(orig.password, password) == 0)) {
        esp_err_t err = wifi_mgr_get_lease(out);
        xSemaphoreGive(s_probe_lock);
        return err;
    }

    lock();
    s_probe_active = true;
    s_probe_attempted = false;
    s_probe_got = false;
    s_probe_failed = false;
    memset(&s_probe_lease, 0, sizeof(s_probe_lease));
    unlock();

    /* Keep the UI reachable while the station hops to the probed network. */
    ap_start_once();

    bridge_settings_t tmp;
    settings_defaults(&tmp);
    strlcpy(tmp.ssid, ssid, sizeof(tmp.ssid));
    if (password != NULL) {
        strlcpy(tmp.password, password, sizeof(tmp.password));
    }
    tmp.dhcp = true;

    esp_wifi_disconnect();
    esp_err_t err = sta_apply(&tmp);
    if (err == ESP_OK) {
        /* Let the disconnect from the previous AP be delivered first. */
        vTaskDelay(pdMS_TO_TICKS(300));
        lock();
        s_probe_attempted = true;
        unlock();
        err = esp_wifi_connect();
    }

    bool ok = false;
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    while (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(200));
        lock();
        if (s_probe_got) {
            *out = s_probe_lease;
            ok = true;
            unlock();
            break;
        }
        bool failed = s_probe_failed;
        unlock();
        if (failed) {
            break;
        }
        if (esp_timer_get_time() >= deadline) {
            break;
        }
    }

    lock();
    s_probe_active = false;
    unlock();

    /* Restore the configured network and credentials. */
    esp_wifi_disconnect();
    sta_apply(&orig);
    if (orig.ssid[0] != '\0') {
        lock();
        s_last_attempt_us = esp_timer_get_time();
        unlock();
        esp_wifi_connect();
    }

    xSemaphoreGive(s_probe_lock);

    if (!ok) {
        ESP_LOGW(TAG, "DHCP probe for \"%s\" failed", ssid);
        return err != ESP_OK ? err : ESP_ERR_TIMEOUT;
    }
    ESP_LOGI(TAG, "DHCP probe for \"%s\": %s/%s gw %s", ssid,
             out->ip, out->netmask, out->gateway);
    return ESP_OK;
}
