#pragma once

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Set up UART1 for the 115200 8N1 NCP link and start the RX task.
 * TX -> radio RX, RX <- radio TX.
 */
esp_err_t uart_link_init(int tx_gpio, int rx_gpio, int baud);

/** Write bytes to the radio. Returns bytes written or -1. */
int uart_link_write(const uint8_t *data, int len);

/**
 * Route UART RX bytes to `cb` instead of forwarding them to the TCP client.
 * Used by the bridge's short NCP maintenance sessions (backup/restore).
 * The callback runs in the UART RX task and must not block for long.
 * `start` waits for pending TX and drains stale RX bytes before enabling the
 * callback; `stop` waits for an in-flight callback to finish.
 */
typedef void (*uart_link_capture_cb_t)(const uint8_t *data, size_t len, void *ctx);
esp_err_t uart_link_capture_start(uart_link_capture_cb_t cb, void *ctx);
void uart_link_capture_stop(void);

uint32_t uart_link_rx_bytes(void);
uint32_t uart_link_dropped_bytes(void);

#ifdef __cplusplus
}
#endif
