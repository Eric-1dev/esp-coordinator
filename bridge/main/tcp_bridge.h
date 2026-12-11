#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Start the raw TCP server (single client, NCP passthrough). */
esp_err_t tcp_bridge_start(uint16_t port);

/** Send bytes to the connected host. Returns 0 on success, -1 if no client. */
int tcp_bridge_send(const void *data, size_t len);

bool tcp_bridge_connected(void);

/** Close the current client (if any) so the host reconnects cleanly. */
void tcp_bridge_disconnect(void);

#ifdef __cplusplus
}
#endif
