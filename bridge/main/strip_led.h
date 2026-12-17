#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Number of lighting effects; order is persisted in NVS and mirrored by the
 *  web UI dropdown, so append-only. */
#define STRIP_EFFECT_COUNT 5

typedef enum {
    STRIP_EFFECT_SOLID = 0,  /* single hue, slow colour wheel */
    STRIP_EFFECT_RAINBOW,    /* hue gradient scrolling around the ring */
    STRIP_EFFECT_FLASH,      /* instant random-pixel colour blinks */
    STRIP_EFFECT_CHASE,      /* comet chasing around the ring */
    STRIP_EFFECT_SPARK,      /* random twinkling pixels */
} strip_effect_t;

/** Brightness bounds in percent (limits current draw of the strip). */
#define STRIP_BRIGHT_MIN   0
#define STRIP_BRIGHT_MAX   100
#define STRIP_BRIGHT_DEFAULT 60

/** UI scale: slider/API values are 0..100, but the hardware brightness is
 *  value * STRIP_BRIGHT_SCALE_PERCENT / 100. 100 % in the UI therefore means
 *  70 % real output -- 13 LEDs at full white would draw ~0.78 A, which is
 *  too much for the shared 5 V / 2 A supply. */
#define STRIP_BRIGHT_SCALE_PERCENT 70

/** Initialise the RMT channel, render task and GPIO4 effect button.
 *  Degrades (never fails the boot) if the RMT peripheral cannot be set up;
 *  strip_led_available() then returns false. Must be called after
 *  nvs_flash_init() (the state is persisted in NVS). */
esp_err_t strip_led_init(void);

/** True when the strip driver is running (RMT init succeeded). */
bool strip_led_available(void);

/** Request a state change; any argument < 0 keeps the current value.
 *  Validates ranges, applies the change and persists it in NVS.
 *  The render task picks the change up on its next frame (~50 ms). */
esp_err_t strip_led_set(int on, int effect, int brightness);

/** Snapshot of the current state (any pointer may be NULL). */
void strip_led_state(int *on, int *effect, int *brightness);

/** Health alert override: while active, the strip pulses red regardless of
 *  the user effect (even when the strip was off). Not persisted. */
void strip_led_alert(bool active);

/** True while the health alert override is active. */
bool strip_led_alert_active(void);

/** Stable effect name for the status JSON ("solid", "rainbow", ...). */
const char *strip_effect_name(int effect);

/** Erase the persisted strip state (used by the factory reset). */
esp_err_t strip_led_erase_state(void);

#ifdef __cplusplus
}
#endif