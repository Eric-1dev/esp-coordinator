#include "radio_led.h"

#include <stddef.h>
#include <stdint.h>

#include "esp_log.h"

#include "uart_link.h"

static const char *TAG = "radio_led";

/* ZBOSS NCP framing (same layout as radio_reset.c; see radio/main/protocol.cpp):
 *   DE AD | packet_len(2, LE) | type | flags | crc8 | crc16(2, LE) | payload
 * packet_len counts everything after the signature. crc8 is CRC-8/KOOP over
 * the four bytes preceding it; crc16 is CRC-16/KERMIT over the payload. */
#define NCP_PACKET_TYPE 0x06 /* ZBOSS_NCP_API_HL */
#define NCP_FLAGS       0xC0 /* first_fragment = last_fragment = 1 */
#define NCP_CMD_SET_LED 0x009F
/* Distinct tsn so the radio-side response matcher never collides with the
 * host's transaction sequence (NCP_RESET uses 0x00 on this link). */
#define NCP_TSN         0x7E

static uint8_t crc8_koop(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xFF;
    while (len--) {
        crc ^= *data++;
        for (int i = 0; i < 8; i++) {
            crc = (crc & 1) ? (uint8_t)((crc >> 1) ^ 0xB2) : (uint8_t)(crc >> 1);
        }
    }
    return (uint8_t)~crc;
}

static uint16_t crc16_kermit(const uint8_t *data, size_t len)
{
    uint16_t crc = 0x0000;
    while (len--) {
        crc ^= *data++;
        for (int i = 0; i < 8; i++) {
            crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0x8408) : (uint16_t)(crc >> 1);
        }
    }
    return crc;
}

static bool s_ready;

esp_err_t radio_led_init(void)
{
    s_ready = true;
    return ESP_OK;
}

bool radio_led_available(void)
{
    return s_ready;
}

esp_err_t radio_led_request(bool on)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    /* command header: version, type = REQUEST, command_id (LE), tsn, then
     * the SET_LED payload: u8 mode (0 = off, 1 = on). */
    uint8_t inner[] = {
        0x00,                   /* protocol version */
        0x00,                   /* type = REQUEST */
        NCP_CMD_SET_LED & 0xFF,
        (NCP_CMD_SET_LED >> 8) & 0xFF,
        NCP_TSN,
        on ? 0x01 : 0x00,       /* mode */
    };

    uint8_t frame[7 + 2 + sizeof(inner)];
    const uint16_t packet_len = (uint16_t)(sizeof(frame) - 2);

    frame[0] = 0xDE;
    frame[1] = 0xAD;
    frame[2] = packet_len & 0xFF;
    frame[3] = (packet_len >> 8) & 0xFF;
    frame[4] = NCP_PACKET_TYPE;
    frame[5] = NCP_FLAGS;
    frame[6] = crc8_koop(&frame[2], 4);

    const uint16_t data_crc = crc16_kermit(inner, sizeof(inner));
    frame[7] = data_crc & 0xFF;
    frame[8] = (data_crc >> 8) & 0xFF;
    memcpy(&frame[9], inner, sizeof(inner));

    int n = uart_link_write(frame, sizeof(frame));
    if (n != (int)sizeof(frame)) {
        ESP_LOGE(TAG, "SET_LED write failed (%d/%u)", n, (unsigned)sizeof(frame));
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "SET_LED mode=%d sent (%u bytes)", on ? 1 : 0,
             (unsigned)sizeof(frame));
    return ESP_OK;
}
