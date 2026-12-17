#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "radio_diag.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Raw NVRAM image size: nvs (0x6000) + zb_storage (0x4000). */
#define RADIO_BACKUP_RAW_SIZE   0xA000u
#define RADIO_BACKUP_CHUNK_SIZE 128u
#define RADIO_BACKUP_MAX_DEVICES 64u

typedef struct {
    uint8_t ieee[8];
    uint16_t nwk_address;
} radio_backup_device_t;

/* Parsed GET_STRUCTURED_BACKUP (0x009B) metadata. All fields are optional:
 * an older/blank coordinator may return only part of the TLV set. */
typedef struct {
    bool valid;
    bool has_pan_id;
    uint16_t pan_id;
    bool has_extended_pan_id;
    uint8_t extended_pan_id[8];
    bool has_channel;
    uint8_t channel;
    bool has_nwk_update_id;
    uint8_t nwk_update_id;
    bool has_coordinator_ieee;
    uint8_t coordinator_ieee[8];
    bool has_network_key;
    uint8_t network_key[16];
    bool has_network_key_seq;
    uint8_t network_key_seq;
    bool has_frame_counter;
    uint32_t frame_counter;
    size_t device_count;
    radio_backup_device_t devices[RADIO_BACKUP_MAX_DEVICES];
} radio_backup_info_t;

/** True while a backup/restore session owns the UART link. */
bool radio_backup_busy(void);

/**
 * Take the UART link into a short NCP maintenance session, disconnect the TCP
 * client and read the full raw NVRAM image from the radio (40 KB), plus the
 * optional structured network identity. `raw` must have RADIO_BACKUP_RAW_SIZE
 * bytes; `info` may be NULL.
 *
 * Returns ESP_ERR_INVALID_STATE if another session is busy, ESP_ERR_NOT_FOUND
 * if the radio refuses the backup (not joined / no loadable network),
 * ESP_ERR_TIMEOUT if the radio stops answering, or another esp_err_t on
 * protocol/transport failure. The TCP passthrough is always restored.
 */
esp_err_t radio_backup_read(uint8_t *raw, size_t raw_cap, radio_backup_info_t *info);

/**
 * Restore a 40 KB raw NVRAM image into the radio through RESTORE_NETWORK
 * (0x009A). The radio validates and reboots on success; this call waits for
 * the reboot window before releasing the TCP passthrough so Zigbee2MQTT
 * reconnects to a freshly booted coordinator.
 */
esp_err_t radio_backup_restore(const uint8_t *raw, size_t len);

/**
 * One-shot GET_DIAGNOSTICS (0x009E) probe. Runs only when no TCP host owns
 * the NCP link (returns ESP_ERR_INVALID_STATE otherwise) and is serialized
 * with backup/restore sessions through the same busy flag. On success fills
 * `out` and returns ESP_OK.
 */
esp_err_t radio_ncp_diag_poll(radio_diag_t *out);

#ifdef __cplusplus
}
#endif
