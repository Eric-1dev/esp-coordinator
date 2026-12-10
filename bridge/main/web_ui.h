#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Start the configuration web UI and its JSON API on port 80. */
esp_err_t web_ui_start(void);

#ifdef __cplusplus
}
#endif
