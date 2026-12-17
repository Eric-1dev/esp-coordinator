#include "radio_diag.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "events.h"
#include "radio_backup.h"
#include "strip_led.h"
#include "tcp_bridge.h"

static const char *TAG = "radio_diag";

/* Cadence and behaviour. The poll is best-effort and skipped whenever a TCP
 * host (Zigbee2MQTT) owns the NCP link, so it never competes with the relay
 * traffic; a missed poll is simply retried on the next tick. */
#define DIAG_POLL_PERIOD_MS  30000
#define DIAG_START_DELAY_MS  15000
#define DIAG_ZBOSS_GRACE_SEC 90   /* ZBOSS may legitimately take this long */
#define DIAG_FAIL_ALERT_AFTER 2   /* consecutive failures before alerting */

static SemaphoreHandle_t s_lock;
static radio_diag_state_t s_state;
static uint32_t s_age_base; /* bridge uptime (s) at the last success */

/* Decide whether the current snapshot warrants the LED alert. Conservative
 * on purpose: "network is down" alone is a normal state (e.g. right after a
 * radio reset), so only boot-guard signals and silence count. */
static void eval_alert(radio_diag_state_t *st)
{
    st->alert = false;
    st->alert_reason[0] = '\0';

    if (!st->reachable) {
        if (st->fail_streak >= DIAG_FAIL_ALERT_AFTER) {
            st->alert = true;
            snprintf(st->alert_reason, sizeof(st->alert_reason),
                     "радио не отвечает (%u опросов)", (unsigned)st->fail_streak);
        }
        return;
    }
    if (!st->diag.valid) {
        return;
    }
    if (st->diag.safe_mode) {
        st->alert = true;
        snprintf(st->alert_reason, sizeof(st->alert_reason),
                 "радио в safe mode (boot-guard)");
        return;
    }
    if (st->diag.boot_fail_count) {
        st->alert = true;
        snprintf(st->alert_reason, sizeof(st->alert_reason),
                 "неудачных загрузок подряд: %u", (unsigned)st->diag.boot_fail_count);
        return;
    }
    if (!st->diag.zboss_alive && st->diag.uptime_sec > DIAG_ZBOSS_GRACE_SEC) {
        st->alert = true;
        snprintf(st->alert_reason, sizeof(st->alert_reason),
                 "ZBOSS не поднялся за %u с", (unsigned)st->diag.uptime_sec);
    }
}

static void poll_once(bool *was_alert)
{
    if (tcp_bridge_connected() || radio_backup_busy()) {
        return; /* the host owns the link right now */
    }

    radio_diag_t d;
    esp_err_t err = radio_ncp_diag_poll(&d);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (err == ESP_OK) {
        s_state.diag = d;
        s_state.reachable = true;
        s_state.fail_streak = 0;
        s_state.age_sec = 0;
        s_age_base = (uint32_t)(esp_timer_get_time() / 1000000LL);
    } else {
        s_state.reachable = false;
        s_state.fail_streak++;
        if (s_state.age_sec == 0 && s_state.diag.valid) {
            s_state.age_sec = 1; /* first tick since the last success */
        }
    }
    eval_alert(&s_state);
    const bool alert = s_state.alert;
    const bool became_alert = alert && !*was_alert;
    const bool became_clear = !alert && *was_alert;
    char reason[sizeof(s_state.alert_reason)];
    strlcpy(reason, s_state.alert_reason, sizeof(reason));
    xSemaphoreGive(s_lock);
    *was_alert = alert;

    if (became_alert) {
        ESP_LOGW(TAG, "radio health alert: %s", reason);
        events_log(EV_WARN, "радио: %s", reason);
    } else if (became_clear) {
        ESP_LOGI(TAG, "radio health back to normal");
        events_log(EV_WARN, "радио снова в норме");
    }
    strip_led_alert(alert);
}

static void diag_task(void *arg)
{
    (void)arg;
    bool was_alert = false;

    /* Give the host time to reconnect after a bridge/radio reboot before the
     * first poll, so the very first probe usually finds a free link. */
    vTaskDelay(pdMS_TO_TICKS(DIAG_START_DELAY_MS));

    for (;;) {
        poll_once(&was_alert);
        vTaskDelay(pdMS_TO_TICKS(DIAG_POLL_PERIOD_MS));
    }
}

void radio_diag_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        ESP_LOGW(TAG, "no memory, diagnostics polling disabled");
        return;
    }
    memset(&s_state, 0, sizeof(s_state));

    if (xTaskCreate(diag_task, "radio_diag", 3072, NULL, 2, NULL) != pdTRUE) {
        ESP_LOGW(TAG, "poller task create failed");
    }
}

void radio_diag_state(radio_diag_state_t *out)
{
    if (out == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_state;
    if (s_state.reachable && s_state.diag.valid) {
        out->age_sec = (uint32_t)(esp_timer_get_time() / 1000000LL) - s_age_base;
    }
    xSemaphoreGive(s_lock);
}

esp_err_t radio_diag_poll_now(void)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Manual trigger uses the same guarded path; it is skipped silently when
     * a host is connected, the caller reports that to the user. */
    if (tcp_bridge_connected() || radio_backup_busy()) {
        return ESP_ERR_INVALID_STATE;
    }

    bool was_alert;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    was_alert = s_state.alert;
    xSemaphoreGive(s_lock);

    poll_once(&was_alert);
    return ESP_OK;
}
