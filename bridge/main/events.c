#include "events.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#define EVENTS_MAX 32

static const char *TAG = "events";

/* Small lock-protected ring; written rarely (connects, OTA), read by the
 * HTTPD worker when the UI asks. */
static event_record_t s_events[EVENTS_MAX];
static size_t s_head; /* next write slot */
static size_t s_len;
static SemaphoreHandle_t s_lock;

/* Wall-clock bridge: epoch = uptime_sec + base, set by the SNTP module on
 * the first sync. Events recorded before the sync get a shifted-but-sane
 * epoch (standard behaviour for devices without a battery-backed RTC). */
static volatile int64_t s_time_base;

void events_set_time_base(int64_t base)
{
    s_time_base = base;
}

int64_t events_time_base(void)
{
    return s_time_base;
}

static const char *kind_str(uint8_t kind)
{
    switch (kind) {
    case EV_BOOT: return "boot";
    case EV_TCP_CONNECT: return "connect";
    case EV_TCP_DISCONNECT: return "disconnect";
    case EV_OTA: return "ota";
    case EV_WARN: return "warn";
    default: return "event";
    }
}

static void events_push(event_kind_t kind, const char *detail)
{
    if (s_lock == NULL) {
        return;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    event_record_t *e = &s_events[s_head];
    e->ts = (uint32_t)(esp_timer_get_time() / 1000000LL);
    e->kind = (uint8_t)kind;
    strlcpy(e->detail, detail, sizeof(e->detail));
    s_head = (s_head + 1) % EVENTS_MAX;
    if (s_len < EVENTS_MAX) {
        s_len++;
    }
    xSemaphoreGive(s_lock);
}

void events_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        ESP_LOGW(TAG, "no memory for event log");
        return;
    }
    events_log(EV_BOOT, "мост запущен");
}

/* vsnprintf/strlcpy cut at a byte boundary, which can split a multi-byte
 * UTF-8 character and leave a broken byte in the JSON/UI. Drop the
 * incomplete (or invalid) tail so stored details stay valid UTF-8. */
static void utf8_trim_invalid(char *s)
{
    size_t len = strlen(s);
    size_t i = 0;

    while (i < len) {
        unsigned char c = (unsigned char)s[i];
        size_t need;

        if (c < 0x80) {
            need = 1;
        } else if ((c & 0xE0) == 0xC0) {
            need = 2;
        } else if ((c & 0xF0) == 0xE0) {
            need = 3;
        } else if ((c & 0xF8) == 0xF0) {
            need = 4;
        } else {
            break; /* stray continuation byte or invalid lead */
        }
        if (i + need > len) {
            break; /* sequence cut by truncation */
        }
        size_t k = 1;
        while (k < need && ((unsigned char)s[i + k] & 0xC0) == 0x80) {
            k++;
        }
        if (k < need) {
            break; /* malformed continuation */
        }
        i += need;
    }
    s[i] = '\0';
}

void events_log(event_kind_t kind, const char *fmt, ...)
{
    char detail[EVENT_DETAIL_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    utf8_trim_invalid(detail);

    ESP_LOGI(TAG, "%s: %s", kind_str(kind), detail);
    events_push(kind, detail);
}

size_t events_copy(event_record_t *dst, size_t max)
{
    if (s_lock == NULL || max == 0) {
        return 0;
    }

    size_t n = 0;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return 0;
    }
    size_t start = (s_len < EVENTS_MAX) ? 0 : s_head; /* oldest slot */
    for (size_t i = 0; i < s_len && n < max; i++) {
        dst[n++] = s_events[(start + i) % EVENTS_MAX];
    }
    xSemaphoreGive(s_lock);
    return n;
}
