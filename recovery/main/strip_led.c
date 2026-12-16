/*
 * Recovery-mode LED indicator: a red comet walking along the WS2812B strip,
 * one end to the other and back, forever. Same tail falloff as the bridge's
 * CHASE effect, but red and ping-pong instead of chasing around a ring.
 *
 * Kept deliberately minimal (no NVS, no buttons, no effect menu): the only
 * job is to signal that the board is in recovery. Same RMT bytes-encoder
 * setup as the bridge's strip_led driver, same GPIO32 data line.
 */
#include "strip_led.h"

#include <string.h>

#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "recovery_led";

/* Keep in sync with the bridge project's BRIDGE_STRIP_LED_COUNT. */
#define LED_COUNT 13
#define LED_GPIO 32

/* WS2812 timing at a 10 MHz RMT clock (tick = 100 ns); same values the
 * bridge/radio drivers use, tolerances are wide (+/-150 ns). */
#define WS_T0H 4    /* 0.4 us */
#define WS_T0L 8    /* 0.8 us */
#define WS_T1H 8    /* 0.8 us */
#define WS_T1L 4    /* 0.4 us */

#define LED_BRIGHT_PERCENT 50  /* ~10 mA for the brightest pixel */
#define LED_STEP_MS 50         /* head advances one pixel per step (bridge pace) */
#define LED_END_PAUSE_MS 150   /* brief linger at the ends so the turn is visible */

/* Comet tail: same discrete falloff as the bridge's CHASE effect -- bright
 * head plus three trailing pixels. Keep in sync with bridge/strip_led.c. */
static const uint8_t TRAIL[] = { 255, 140, 60, 20 };
#define TRAIL_LEN ((int)(sizeof(TRAIL) / sizeof(TRAIL[0])))

static rmt_channel_handle_t s_chan = NULL;
static rmt_encoder_handle_t s_enc = NULL;
static uint8_t s_frame[LED_COUNT * 3]; /* GRB order */

/* rmt_transmit rejects config==NULL; zeroed struct = line low afterwards
 * (WS2812 idle between updates). */
static rmt_transmit_config_t s_tx_cfg = {};

static void send_frame(void)
{
    /* Non-DMA RMT on classic ESP32 streams the source through the channel's
     * ping-pong memory, so a whole strip frame fits in one transmit call.
     * The short busy-wait serialises consecutive updates. */
    if (rmt_transmit(s_chan, s_enc, s_frame, sizeof(s_frame), &s_tx_cfg) == ESP_OK) {
        rmt_tx_wait_all_done(s_chan, 10);
    }
}

/* Paint the comet: scaled TRAIL[] profile starting at the head, trailing
 * behind the direction of travel (dir = +1 towards higher indices, -1
 * back), so the tail flips when the head turns around at an end. */
static void render_comet(int head, int dir, uint8_t red)
{
    for (int i = 0; i < LED_COUNT; i++) {
        int d = (head - i) * dir; /* pixels behind the head */
        uint8_t v = 0;
        if (d >= 0 && d < TRAIL_LEN) {
            v = (uint8_t)(((unsigned)TRAIL[d] * red + 127) / 255);
        }
        s_frame[i * 3 + 0] = 0;  /* G */
        s_frame[i * 3 + 1] = v;  /* R */
        s_frame[i * 3 + 2] = 0;  /* B */
    }
}

static void led_task(void *arg)
{
    (void)arg;
    /* Ping-pong index: 0,1,..,N-1,N-2,..,1, then repeat. */
    const int period = 2 * (LED_COUNT - 1);
    const uint8_t red = (uint8_t)(((unsigned)255 * LED_BRIGHT_PERCENT + 50) / 100);
    int beat = 0;

    for (;;) {
        bool forward = beat < LED_COUNT;
        int pos = forward ? beat : period - beat;

        render_comet(pos, forward ? 1 : -1, red);
        send_frame();

        bool at_end = (pos == 0) || (pos == LED_COUNT - 1);
        vTaskDelay(pdMS_TO_TICKS(at_end ? LED_END_PAUSE_MS : LED_STEP_MS));

        beat = (beat + 1) % period;
    }
}

esp_err_t recovery_led_init(void)
{
    if (s_chan != NULL) {
        return ESP_OK;
    }

    rmt_tx_channel_config_t cfg = {};
    cfg.gpio_num = (gpio_num_t)LED_GPIO;
    cfg.clk_src = RMT_CLK_SRC_DEFAULT;
    cfg.resolution_hz = 10 * 1000 * 1000; /* 100 ns tick */
    cfg.mem_block_symbols = 64;
    cfg.trans_queue_depth = 1;
    cfg.flags.with_dma = false;
    cfg.flags.invert_out = false;

    esp_err_t err = rmt_new_tx_channel(&cfg, &s_chan);
    if (err != ESP_OK) {
        /* Degrade, don't fail the boot: the indicator is cosmetic, the
         * recovery web UI must come up regardless. */
        ESP_LOGE(TAG, "rmt_new_tx_channel(%d): %s -- indicator disabled",
                 LED_GPIO, esp_err_to_name(err));
        s_chan = NULL;
        return err;
    }

    rmt_bytes_encoder_config_t enc_cfg = {};
    enc_cfg.bit0.level0 = 1; enc_cfg.bit0.duration0 = WS_T0H;
    enc_cfg.bit0.level1 = 0; enc_cfg.bit0.duration1 = WS_T0L;
    enc_cfg.bit1.level0 = 1; enc_cfg.bit1.duration0 = WS_T1H;
    enc_cfg.bit1.level1 = 0; enc_cfg.bit1.duration1 = WS_T1L;
    enc_cfg.flags.msb_first = 1;
    err = rmt_new_bytes_encoder(&enc_cfg, &s_enc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rmt_new_bytes_encoder: %s -- indicator disabled",
                 esp_err_to_name(err));
        rmt_del_channel(s_chan);
        s_chan = NULL;
        return err;
    }

    err = rmt_enable(s_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rmt_enable: %s -- indicator disabled", esp_err_to_name(err));
        rmt_del_encoder(s_enc);
        rmt_del_channel(s_chan);
        s_enc = NULL;
        s_chan = NULL;
        return err;
    }

    /* All-off frame first: the strip powers up with undefined pixel state. */
    memset(s_frame, 0, sizeof(s_frame));
    send_frame();

    if (xTaskCreate(led_task, "rec_led", 3072, NULL, 3, NULL) != pdTRUE) {
        ESP_LOGE(TAG, "led task create failed -- indicator disabled");
        rmt_del_encoder(s_enc);
        rmt_del_channel(s_chan);
        s_enc = NULL;
        s_chan = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
