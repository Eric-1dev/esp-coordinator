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

uint32_t uart_link_rx_bytes(void);
uint32_t uart_link_dropped_bytes(void);

#ifdef __cplusplus
}
#endif
