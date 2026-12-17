#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Snapshot of the radio's GET_DIAGNOSTICS (0x009E) reply. Field order and
 * meaning follow radio/main/commands_impl.h (diag_resp_t). */
typedef struct {
    bool valid;                /**< a reply has been received at least once */
    uint32_t uptime_sec;       /**< radio uptime */
    uint32_t min_free_heap;    /**< radio minimum free heap since boot */
    uint32_t host_rx_bytes;    /**< host->NCP bytes since boot */
    uint32_t ncp_tx_bytes;     /**< NCP->host bytes since boot */
    uint32_t ncp_tx_drops;     /**< NCP->host frames dropped */
    uint8_t reset_reason;      /**< esp_reset_reason() of the radio */
    uint8_t safe_mode;         /**< boot-guard safe mode active */
    uint8_t boot_fail_count;   /**< consecutive early-boot failures */
    uint8_t zboss_alive;       /**< ZBOSS reached SKIP_STARTUP this boot */
    uint8_t net_state;         /**< coarse "network is up" flag */
} radio_diag_t;

/* Everything the web UI needs about the poller itself. */
typedef struct {
    bool reachable;            /**< last poll reached the radio */
    bool alert;                /**< health problem detected (drives the LED) */
    uint32_t fail_streak;      /**< consecutive failed polls */
    uint32_t age_sec;          /**< seconds since the last successful poll */
    char alert_reason[64];     /**< short human-readable reason, "" if none */
    radio_diag_t diag;         /**< diag.valid tells if the data are real */
} radio_diag_state_t;

/** Start the periodic poller task (30 s cadence, best-effort). */
void radio_diag_init(void);

/** Snapshot of the last poll result for the status API. */
void radio_diag_state(radio_diag_state_t *out);

/** Trigger a poll right now (skipped when a TCP client owns the link).
 *  Returns the same codes as radio_ncp_diag_poll(). */
esp_err_t radio_diag_poll_now(void);

#ifdef __cplusplus
}
#endif
