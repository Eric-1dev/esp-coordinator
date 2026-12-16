#include "stats.h"

#include <stdatomic.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#define STATS_INTERVAL_SEC 60
#define STATS_POINTS (24 * 60) /* 24 h of per-minute samples */

static const char *TAG = "stats";

static atomic_uint_fast32_t s_rx_total;
static atomic_uint_fast32_t s_tx_total;
static atomic_uint_fast32_t s_dropped_total;

/* Ring buffer of per-minute deltas. Sampled from the esp_timer task; read
 * from the HTTPD worker, so take the short-lived lock for consistency. */
static traffic_sample_t s_hist[STATS_POINTS];
static size_t s_hist_head; /* index of the next write slot */
static size_t s_hist_len;
static SemaphoreHandle_t s_hist_lock;

static uint32_t s_last_rx;
static uint32_t s_last_tx;
static uint32_t s_last_dropped;

void traffic_note_rx(unsigned n)
{
    atomic_fetch_add(&s_rx_total, (uint_fast32_t)n);
}

void traffic_note_tx(unsigned n)
{
    atomic_fetch_add(&s_tx_total, (uint_fast32_t)n);
}

void traffic_note_dropped(unsigned n)
{
    atomic_fetch_add(&s_dropped_total, (uint_fast32_t)n);
}

static uint32_t totals_snapshot(uint32_t *tx, uint32_t *dropped)
{
    *tx = (uint32_t)atomic_load(&s_tx_total);
    *dropped = (uint32_t)atomic_load(&s_dropped_total);
    return (uint32_t)atomic_load(&s_rx_total);
}

void traffic_get_totals(uint32_t *rx, uint32_t *tx, uint32_t *dropped)
{
    *rx = totals_snapshot(tx, dropped);
}

static void sample_cb(void *arg)
{
    (void)arg;

    uint32_t tx, dropped;
    uint32_t rx = totals_snapshot(&tx, &dropped);

    traffic_sample_t s = {
        .rx = rx - s_last_rx,
        .tx = tx - s_last_tx,
        .dropped = dropped - s_last_dropped,
    };
    s_last_rx = rx;
    s_last_tx = tx;
    s_last_dropped = dropped;

    if (s_hist_lock == NULL || xSemaphoreTake(s_hist_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    s_hist[s_hist_head] = s;
    s_hist_head = (s_hist_head + 1) % STATS_POINTS;
    if (s_hist_len < STATS_POINTS) {
        s_hist_len++;
    }
    xSemaphoreGive(s_hist_lock);
}

size_t traffic_copy_history(traffic_sample_t *dst, size_t max)
{
    if (s_hist_lock == NULL || max == 0) {
        return 0;
    }

    size_t n = 0;
    if (xSemaphoreTake(s_hist_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return 0;
    }
    size_t start = (s_hist_len < STATS_POINTS)
                       ? 0
                       : s_hist_head; /* oldest slot */
    for (size_t i = 0; i < s_hist_len && n < max; i++) {
        dst[n++] = s_hist[(start + i) % STATS_POINTS];
    }
    xSemaphoreGive(s_hist_lock);
    return n;
}

esp_err_t traffic_stats_init(void)
{
    s_hist_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_hist_lock != NULL, ESP_ERR_NO_MEM, TAG, "hist lock");

    uint32_t tx, dropped;
    s_last_rx = totals_snapshot(&tx, &dropped);
    s_last_tx = tx;
    s_last_dropped = dropped;

    const esp_timer_create_args_t args = {
        .callback = sample_cb,
        .name = "stats",
    };
    esp_timer_handle_t timer;
    ESP_RETURN_ON_ERROR(esp_timer_create(&args, &timer), TAG, "timer create");
    ESP_RETURN_ON_ERROR(esp_timer_start_periodic(timer, STATS_INTERVAL_SEC * 1000000ULL),
                        TAG, "timer start");

    ESP_LOGI(TAG, "traffic history: %d s interval, %d points", STATS_INTERVAL_SEC,
             STATS_POINTS);
    return ESP_OK;
}
