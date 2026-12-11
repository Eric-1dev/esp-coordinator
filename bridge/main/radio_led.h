#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Runtime status-LED control of the radio, over the NCP link:
 *  SET_LED (0x009F), payload u8 mode (0=off, 1=on). The radio persists
 *  the choice in its own NVS; the bridge also remembers it locally so the
 *  web UI can show the last commanded state. */
esp_err_t radio_led_init(void);

bool radio_led_available(void);

/** Send SET_LED with the given mode. Fire-and-forget like NCP_RESET: the
 *  matching response is matched by tsn on the radio side; the shared UART
 *  link serialises the write. */
esp_err_t radio_led_request(bool on);

#ifdef __cplusplus
}
#endif
