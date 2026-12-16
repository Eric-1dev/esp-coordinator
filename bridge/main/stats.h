#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** One history sample: bytes seen per interval in each direction. */
typedef struct {
    uint32_t rx;      /**< radio -> host bytes (UART RX) */
    uint32_t tx;      /**< host -> radio bytes (UART TX) */
    uint32_t dropped; /**< bytes lost (no TCP client / UART overflow) */
} traffic_sample_t;

/** Start the 60 s sampler. Cheap: ~17 KB BSS + one esp_timer. */
esp_err_t traffic_stats_init(void);

/** Count bytes flowing radio -> host. Call from the UART RX path. */
void traffic_note_rx(unsigned n);

/** Count bytes flowing host -> radio. Call from the TCP recv path. */
void traffic_note_tx(unsigned n);

/** Count bytes lost (UART overflow / no TCP client). */
void traffic_note_dropped(unsigned n);

/**
 * Copy up to `max` oldest-to-newest samples into `dst`.
 * Returns the number of samples available (may exceed `max`).
 */
size_t traffic_copy_history(traffic_sample_t *dst, size_t max);

/** Snapshot of the cumulative counters since boot (for /metrics). */
void traffic_get_totals(uint32_t *rx, uint32_t *tx, uint32_t *dropped);

#ifdef __cplusplus
}
#endif
