#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Configure TZ and (re)start SNTP with the given server. Safe to call
 *  repeatedly; if neither the server nor TZ changed and SNTP already runs,
 *  this is a no-op. Call ntp_network_up() once the netif has an address. */
void ntp_apply(const char *server, const char *tz);

/** Called by wifi_mgr when the station link is up (GOT_IP / static addr). */
void ntp_network_up(void);

/** True once a wall-clock value has been received at least this boot. */
bool ntp_synced(void);

/**
 * Offset (seconds) to convert an event's uptime timestamp into epoch time:
 * epoch = uptime_sec + offset. Valid only when ntp_synced(); may be stale by
 * the drift between syncs (events predate the sync, which is unavoidable).
 */
int64_t ntp_time_base(void);

#ifdef __cplusplus
}
#endif
