#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Enable software radio reset. No GPIO is involved: the bridge injects an
 * NCP_RESET request into the UART link, exactly as a host would. This works
 * without any wire to the radio's RST/EN button.
 */
esp_err_t radio_reset_init(void);

/** True when software radio reset is available (always after init). */
bool radio_reset_available(void);

/**
 * Send an NCP_RESET (options = 0) request to the radio over UART. The radio
 * acknowledges the frame, restarts, and emits its boot-ready frame.
 * Blocks only for the short UART write; the reboot itself is asynchronous.
 */
esp_err_t radio_reset_request(void);

#ifdef __cplusplus
}
#endif
