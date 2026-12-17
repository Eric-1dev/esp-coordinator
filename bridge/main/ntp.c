#include "ntp.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "esp_sntp.h"
#include "esp_timer.h"

#include "events.h"

static const char *TAG = "ntp";

/* Current SNTP configuration; s_running mirrors esp_sntp_enabled(). */
static char s_server[65];
static char s_tz[33];
static bool s_running;
static bool s_link_up;

static volatile int64_t s_time_base; /* epoch - uptime_sec, 0 until sync */

static void sync_cb(struct timeval *tv)
{
    (void)tv;
    const int64_t base = (int64_t)time(NULL) -
                         (esp_timer_get_time() / 1000000LL);
    if (base > 0) {
        s_time_base = base;
        events_set_time_base(base);
        ESP_LOGI(TAG, "time synced: %lld", (long long)time(NULL));
    }
}

void ntp_apply(const char *server, const char *tz)
{
    if (server == NULL || server[0] == '\0') {
        server = "pool.ntp.org";
    }
    if (tz == NULL || tz[0] == '\0') {
        tz = "UTC0";
    }

    if (s_running && strcmp(s_server, server) == 0 &&
        strcmp(s_tz, tz) == 0) {
        return; /* nothing changed */
    }

    strlcpy(s_server, server, sizeof(s_server));
    strlcpy(s_tz, tz, sizeof(s_tz));
    setenv("TZ", s_tz, 1);
    tzset();

    if (s_running) {
        esp_sntp_stop();
        s_running = false;
    }

    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_set_time_sync_notification_cb(sync_cb);
    esp_sntp_setservername(0, s_server);
    esp_sntp_init();
    s_running = true;
    ESP_LOGI(TAG, "SNTP started: server=%s tz=%s", s_server, s_tz);
}

void ntp_network_up(void)
{
    if (s_link_up) {
        return; /* first GOT_IP is enough, restarts are handled elsewhere */
    }
    s_link_up = true;
    if (!s_running) {
        /* Called before the UI had a chance to configure anything: start
         * with the factory defaults, /api/time can restart it later. */
        ntp_apply("pool.ntp.org", "MSK-3");
    }
}

bool ntp_synced(void)
{
    return s_time_base > 0;
}

int64_t ntp_time_base(void)
{
    return s_time_base;
}
