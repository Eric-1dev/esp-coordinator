#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Event kinds (bit 7 reserved for internal flags). */
typedef enum {
    EV_BOOT = 0,
    EV_TCP_CONNECT,
    EV_TCP_DISCONNECT,
    EV_OTA,
    EV_WARN,
} event_kind_t;

/* 72 bytes fits "Zigbee2MQTT подключился (192.168.100.42:53124)" (60 bytes)
 * with room to spare; 32 records cost ~2.3 KB of static RAM. */
#define EVENT_DETAIL_MAX 72

typedef struct {
    uint32_t ts;                      /**< seconds since boot */
    uint8_t kind;                     /**< event_kind_t */
    char detail[EVENT_DETAIL_MAX];    /**< short human-readable text (NUL-terminated) */
} event_record_t;

/** Start the event log and record the boot event. */
void events_init(void);

/** Append an event; detail is printf-formatted, truncated to 71 bytes on a
 *  UTF-8 character boundary. */
void events_log(event_kind_t kind, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/**
 * Copy up to `max` oldest-to-newest records into `dst`.
 * Returns the number of events available in total (may exceed `max`).
 */
size_t events_copy(event_record_t *dst, size_t max);

/**
 * Wall-clock offset published by the SNTP module once time is known:
 * epoch = record.ts + base (see ntp_time_base()).
 */
void events_set_time_base(int64_t base);
int64_t events_time_base(void);

#ifdef __cplusplus
}
#endif
