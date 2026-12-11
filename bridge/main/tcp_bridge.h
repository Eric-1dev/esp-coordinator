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

/** Snapshot of the current TCP client for the status API. */
typedef struct {
    bool connected;
    char peer[16];        /**< "ip:port" of the client, "" if none */
    uint32_t since;       /**< seconds since boot at connect time */
    uint32_t rx;          /**< bytes received from the host (total) */
    uint32_t tx;          /**< bytes sent to the host (total) */
} tcp_client_info_t;

void tcp_bridge_client_info(tcp_client_info_t *out);

/** Close the current client (if any) so the host reconnects cleanly. */
void tcp_bridge_disconnect(void);

#ifdef __cplusplus
}
#endif
