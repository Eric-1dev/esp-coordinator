#pragma once

// Wire format for the GET_STRUCTURED_BACKUP (0x009B) and
// RESTORE_STRUCTURED_BACKUP (0x009C) NCP commands.
//
// Image layout (after the generic_response_t / cmd_t framing):
//
//   Header (8 bytes):
//     magic[4] = 'Z','B','S','B'
//     version  = uint8 (current = 1)
//     flags    = uint8 (reserved, must be 0)
//     payload_len = uint16 LE (size of the TLV section that follows)
//
//   TLV section: sequence of records, each record:
//     tag : uint8
//     len : uint16 LE
//     value: len bytes
//
// All multi-byte integers are little-endian. Image is processed strictly
// sequentially — host MUST NOT reorder TLVs across the device-table boundary
// since RESTORE applies them in arrival order.
//
// v2 (2026-12-17): the device table moved from one TAG_DEVICE_TABLE (0x10)
// TLV to a sequence of TAG_DEVICE_TABLE_CHUNK (0x11) TLVs, each carrying up
// to MAX_DEVICES_PER_CHUNK device_record_t records. Chunks arrive in order
// and MUST be concatenated by the host in arrival order. This lifts the
// ~64-record cap of v1 (whose 1 KB single TLV no longer fit the NCP frame
// budget at ~200 nodes) — v2 images grow with the neighbor table and are
// bounded by MAX_DEVICES (256) records total. RESTORE accepts both v1 and
// v2 headers; the device table is informational host-side only and is never
// applied by the firmware (TAG_DEVICE_TABLE / TAG_DEVICE_TABLE_CHUNK are
// both skipped on apply).
//
// Transfer protocol: the legacy 0x009B/0x009C commands stay single-shot
// (wire-compatible with existing hosts) and are frame-size-limited to
// MAX_LEGACY_IMAGE_SIZE — a single-shot GET truncates trailing device-table
// chunks (flags bit0 marks that). Full-size images (~200 nodes) move over
// the firmware-extension pair GET_STRUCTURED_BACKUP_CHUNK (0x009F) /
// RESTORE_STRUCTURED_BACKUP_CHUNK (0x00A0), mirroring the raw-NVRAM
// 0x0099/0x009A chunked protocol:
//   0x009F REQ:  offset u32 LE
//       RSP:  status(cat+stat) + total u32 LE + chunk_len u32 LE + data
//   0x00A0 REQ:  offset u32 LE + total u32 LE + data[<=1004]
//       RSP:  status; the NCP commits (NVS store + zb_storage erase +
//             reboot) when the accumulated bytes reach total.
//
// TC link key is intentionally not part of the image (no public getter in
// esp-zigbee-lib). Restore reuses the well-known ZigBeeAlliance09 constant;
// custom-TC-keyed networks require manual re-pair of affected devices.
// APS per-peer frame counters are likewise not exported — devices that
// strictly enforce APS-level replay rejection may briefly re-sync.

#include <cstdint>

namespace backup_structured {

static constexpr uint8_t MAGIC[4] = { 'Z', 'B', 'S', 'B' };
static constexpr uint8_t VERSION  = 2;
// Oldest image version RESTORE/apply_pending_restore accept. v1 differs from
// v2 only in the device-table encoding (single 0x10 TLV vs chunked 0x11);
// since device tables are never applied by the firmware, both are accepted.
static constexpr uint8_t MIN_VERSION = 1;

struct header_t {
    uint8_t  magic[4];
    uint8_t  version;
    uint8_t  flags;
    uint16_t payload_len;
} __attribute__((packed));
static_assert(sizeof(header_t) == 8);

enum tlv_tag_t : uint8_t {
    TAG_PAN_ID            = 0x01,  // uint16 LE
    TAG_EXT_PAN_ID        = 0x02,  // 8 bytes, ZBOSS-native byte order
    TAG_CHANNEL           = 0x03,  // uint8
    TAG_NWK_UPDATE_ID     = 0x04,  // uint8
    TAG_COORD_IEEE        = 0x05,  // 8 bytes
    TAG_NWK_KEY           = 0x06,  // 16 bytes
    TAG_NWK_KEY_SEQ       = 0x07,  // uint8
    TAG_NWK_FRAME_COUNTER = 0x08,  // uint32 LE
    TAG_DEVICE_TABLE      = 0x10,  // v1: array of device_record_t (one TLV)
    TAG_DEVICE_TABLE_CHUNK = 0x11, // v2: array of device_record_t, one chunk;
                                   // chunks appear in order, host concatenates
};

struct device_record_t {
    uint8_t  ieee[8];
    uint16_t short_addr;
    uint8_t  rx_on_when_idle;  // 0/1
    uint8_t  relationship;     // ZB_NWK_RELATIONSHIP_*
    uint8_t  device_type;      // 0=coord, 1=router, 2=end-device
    uint8_t  depth;
    uint8_t  lqi;              // informational
    uint8_t  reserved;
} __attribute__((packed));
static_assert(sizeof(device_record_t) == 16);

// Upper bound on the total number of device records in one image (all chunks
// combined). Matches the ZBOSS neighbor-table iteration bound with headroom
// for ~200-node networks.
static constexpr size_t MAX_DEVICES = 256;
// Records per TAG_DEVICE_TABLE_CHUNK TLV. 32 * 16 = 512 bytes of TLV value —
// large enough that a ~64-node network fits in two chunks, small enough that
// every chunk stays well inside the NCP frame budget (MAX_IMAGE_SIZE below).
static constexpr size_t MAX_DEVICES_PER_CHUNK = 32;

// 8 + (network section ~80) + MAX_DEVICES*16 + 3 bytes of TLV header per
// chunk + a little slack.
static constexpr size_t MAX_IMAGE_SIZE =
    8 + 80 + MAX_DEVICES * 16
    + (MAX_DEVICES / MAX_DEVICES_PER_CHUNK) * 3 + 16;

// Largest image the legacy single-shot GET_STRUCTURED_BACKUP (0x009B) can
// return in one NCP frame: TX_BUFFER_SIZE(2048) - frame header(7) - payload
// CRC(2) - cmd header(5) - generic status(2). Networks whose image exceeds
// this MUST use the chunked transfer commands (0x009F/0x00A0, see below);
// a legacy single-shot response sets header_t::flags bit0 when it had to
// drop trailing device-table chunks to fit.
static constexpr size_t MAX_LEGACY_IMAGE_SIZE = 2030;
static constexpr uint8_t FLAG_DEVICE_TABLE_TRUNCATED = 0x01;

} // namespace backup_structured
