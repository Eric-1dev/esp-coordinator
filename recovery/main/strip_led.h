#pragma once

#include "esp_err.h"

/* Recovery-mode status indicator on the case LED strip (WS2812B, GPIO32,
 * same wiring as the bridge project): a single red dot ping-pongs from one
 * end of the strip to the other, cyclically. At 50 % brightness this draws
 * only ~10 mA from the 5 V rail, but makes "recovery mode is active" obvious
 * at a glance. Degrades silently if the RMT channel cannot be created. */
esp_err_t recovery_led_init(void);
