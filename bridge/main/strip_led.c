#include "strip_led.h"

#include "sdkconfig.h"
#ifdef CONFIG_BRIDGE_STRIP_LED

#include <string.h>

#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "strip_led";

#define NVS_NS "bridge_led"

/* WS2812 timing at a 10 MHz RMT clock (tick = 100 ns); same values the radio
 * status LED uses -- tolerances are wide (+/-150 ns), these sit mid-window. */
#define WS_T0H 4    /* 0.4 us */
#define WS_T0L 8    /* 0.8 us */
#define WS_T1H 8    /* 0.8 us */
#define WS_T1L 4    /* 0.4 us */

#define RENDER_PERIOD_MS 50
#define IDLE_PERIOD_MS   200
#define BTN_POLL_MS      50
#define BTN_SHORT_MAX_MS 1000

static const char *const EFFECT_NAMES[STRIP_EFFECT_COUNT] = {
    "solid", "rainbow", "flash", "chase", "spark",
};

static rmt_channel_handle_t s_chan = NULL;
static rmt_encoder_handle_t s_enc = NULL;
static bool s_avail = false;

/* Rendered state, guarded by s_lock. */
static int s_on = 1;
static int s_effect = STRIP_EFFECT_SOLID;
static int s_bright = STRIP_BRIGHT_DEFAULT;
static bool s_alert = false; /* health alert: overrides on/effect, not saved */
static SemaphoreHandle_t s_lock = NULL;

/* rmt_transmit rejects config==NULL (ESP_ERR_INVALID_ARG); zeroed struct =
 * line low after the transfer (WS2812 idle between updates). */
static rmt_transmit_config_t s_tx_cfg = {};

static uint8_t s_frame[CONFIG_BRIDGE_STRIP_LED_COUNT * 3];

/* ------------------------------------------------------------------ */
/* NVS persistence (own namespace: settings_save() rewrites all bridge */
/* keys and would clobber LED state with a stale wifi_mgr snapshot).   */
/* ------------------------------------------------------------------ */

static void state_load(void)
{
    s_on = 1;
    s_effect = STRIP_EFFECT_SOLID;
    s_bright = STRIP_BRIGHT_DEFAULT;

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t v;
    if (nvs_get_u8(h, "on", &v) == ESP_OK) {
        s_on = v != 0;
    }
    if (nvs_get_u8(h, "effect", &v) == ESP_OK && v < STRIP_EFFECT_COUNT) {
        s_effect = v;
    }
    /* STRIP_BRIGHT_MIN is 0, so only the upper bound needs checking. */
    if (nvs_get_u8(h, "bright", &v) == ESP_OK && v <= STRIP_BRIGHT_MAX) {
        s_bright = v;
    }
    nvs_close(h);
}

static void state_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u8(h, "on", s_on ? 1 : 0);
    nvs_set_u8(h, "effect", (uint8_t)s_effect);
    nvs_set_u8(h, "bright", (uint8_t)s_bright);
    nvs_commit(h);
    nvs_close(h);
    /* Failure here is cosmetic (the choice just does not survive reboot). */
}

/* ------------------------------------------------------------------ */
/* Colour helpers                                                       */
/* ------------------------------------------------------------------ */

/* Hue wheel 0..255 -> RGB at value v (saturation fixed at max). */
static void hsv_rgb(uint16_t hue, uint16_t v, uint8_t *r, uint8_t *g, uint8_t *b)
{
    uint16_t h = hue & 0xFF;
    uint16_t vv = v & 0xFF;
    uint16_t region = h / 43;
    uint16_t frac = ((h - region * 43) * 255) / 42;
    uint8_t q = (uint8_t)((vv * (255 - frac)) / 255);
    uint8_t t = (uint8_t)((vv * frac) / 255);
    switch (region) {
    case 0:  *r = (uint8_t)vv; *g = t;         *b = 0;            break;
    case 1:  *r = q;           *g = (uint8_t)vv; *b = 0;          break;
    case 2:  *r = 0;           *g = (uint8_t)vv; *b = t;          break;
    case 3:  *r = 0;           *g = q;         *b = (uint8_t)vv;  break;
    case 4:  *r = t;           *g = 0;         *b = (uint8_t)vv;  break;
    default: *r = (uint8_t)vv; *g = 0;         *b = q;            break;
    }
}

/* Paint pixel i with a hue/value; brightness percent scales all channels
 * (limits strip current on the shared 5 V rail). GRB byte order. */
static void put_hsv(uint16_t i, uint16_t hue, uint16_t val, int bright)
{
    uint8_t r, g, b;
    hsv_rgb(hue, val, &r, &g, &b);
    s_frame[i * 3 + 0] = (uint8_t)(((unsigned)g * bright + 50) / 100);
    s_frame[i * 3 + 1] = (uint8_t)(((unsigned)r * bright + 50) / 100);
    s_frame[i * 3 + 2] = (uint8_t)(((unsigned)b * bright + 50) / 100);
}

static void put_mono(uint16_t i, uint16_t val, int bright)
{
    uint8_t c = (uint8_t)(((unsigned)val * bright + 50) / 100);
    s_frame[i * 3 + 0] = c;
    s_frame[i * 3 + 1] = c;
    s_frame[i * 3 + 2] = c;
}

static void send_frame(void)
{
    /* Non-DMA RMT on classic ESP32 streams the source through the channel's
     * ping-pong memory, so a whole strip frame fits in one transmit call.
     * The short busy-wait serialises consecutive updates; the >50 us latch
     * gap comes from the task period. */
    if (rmt_transmit(s_chan, s_enc, s_frame, sizeof(s_frame), &s_tx_cfg) == ESP_OK) {
        rmt_tx_wait_all_done(s_chan, 10);
    }
}

/* ------------------------------------------------------------------ */
/* Tasks                                                                */
/* ------------------------------------------------------------------ */

static void render_task(void *arg)
{
    (void)arg;
    uint32_t t = 0;
    bool was_on = true; /* force an off-frame on the first dark iteration */
    uint8_t spark_val[CONFIG_BRIDGE_STRIP_LED_COUNT] = { 0 };
    uint8_t spark_hue[CONFIG_BRIDGE_STRIP_LED_COUNT] = { 0 };

    for (;;) {
        int on, effect, bright;
        bool alert;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        on = s_on;
        effect = s_effect;
        bright = s_bright;
        alert = s_alert;
        xSemaphoreGive(s_lock);

        /* UI scale: the stored 0..100 value maps to real hardware output
         * (100 -> STRIP_BRIGHT_SCALE_PERCENT). */
        bright = (bright * STRIP_BRIGHT_SCALE_PERCENT + 50) / 100;

        if (alert) {
            /* Radio health problem: the whole ring pulses red, overriding
             * the user effect until the situation clears. Not persisted. */
            const uint16_t n = CONFIG_BRIDGE_STRIP_LED_COUNT;
            const uint16_t val = (t % 16) < 8 ? 140 : 40;
            for (uint16_t i = 0; i < n; i++) {
                put_hsv(i, 0, val, bright);
            }
            send_frame();
            was_on = true;
            t++;
            vTaskDelay(pdMS_TO_TICKS(RENDER_PERIOD_MS));
            continue;
        }

        if (!on) {
            /* Go dark exactly once (keep the frame latched in the strip),
             * then idle without touching RMT. */
            if (was_on) {
                memset(s_frame, 0, sizeof(s_frame));
                send_frame();
            }
            was_on = false;
            vTaskDelay(pdMS_TO_TICKS(IDLE_PERIOD_MS));
            continue;
        }
        was_on = true;

        const uint16_t n = CONFIG_BRIDGE_STRIP_LED_COUNT;
        switch (effect) {
        case STRIP_EFFECT_RAINBOW:
            for (uint16_t i = 0; i < n; i++) {
                put_hsv(i, ((i * 256) / n + t * 2) & 0xFF, 255, bright);
            }
            break;

        case STRIP_EFFECT_FLASH: {
            /* Strobe blinks: 1-2 random pixels flare at full value in a
             * random hue for a single frame (~50 ms), everything else stays
             * dark. Blinks fire once per randomised 200-300 ms gap. */
            static uint8_t dark_left = 0;
            uint8_t hits = 0;
            uint16_t hit_idx[2];
            uint8_t hit_hue[2];
            if (dark_left == 0) {
                hits = 1 + (uint8_t)(esp_random() % 2);
                for (uint8_t k = 0; k < hits; k++) {
                    hit_idx[k] = esp_random() % n;
                    hit_hue[k] = (uint8_t)(esp_random() & 0xFF);
                }
                dark_left = 3 + (uint8_t)(esp_random() % 3); /* 4-6 frames to the next blink */
            } else {
                dark_left--;
            }
            for (uint16_t i = 0; i < n; i++) {
                uint16_t val = 0;
                uint16_t hue = 0;
                for (uint8_t k = 0; k < hits; k++) {
                    if (hit_idx[k] == i) {
                        val = 255;
                        hue = hit_hue[k];
                    }
                }
                put_hsv(i, hue, val, bright);
            }
            break;
        }

        case STRIP_EFFECT_CHASE: {
            /* Colourful comet: same head/tail falloff, but the tail carries
             * a hue gradient (32 hues per pixel behind the head) and the
             * head hue slowly cycles through the wheel (~4 s per turn). */
            uint16_t head = t % n;
            uint16_t hue0 = (uint16_t)((t * 3) & 0xFF);
            for (uint16_t i = 0; i < n; i++) {
                uint16_t d = (head + n - i) % n;
                uint16_t val = d == 0 ? 255 : d == 1 ? 140 : d == 2 ? 60 : d == 3 ? 20 : 0;
                put_hsv(i, (uint16_t)((hue0 + d * 32) & 0xFF), val, bright);
            }
            break;
        }

        case STRIP_EFFECT_SPARK: {
            for (uint16_t i = 0; i < n; i++) {
                spark_val[i] = spark_val[i] >= 4 ? (uint8_t)(spark_val[i] * 3 / 4) : 0;
            }
            uint8_t hits = 1 + (uint8_t)(esp_random() % 2);
            for (uint8_t k = 0; k < hits; k++) {
                uint16_t idx = esp_random() % n;
                spark_val[idx] = 255;
                spark_hue[idx] = (uint8_t)(esp_random() & 0xFF);
            }
            for (uint16_t i = 0; i < n; i++) {
                if (spark_val[i]) {
                    put_hsv(i, spark_hue[i], spark_val[i], bright);
                } else {
                    put_mono(i, 0, bright);
                }
            }
            break;
        }

        case STRIP_EFFECT_SOLID:
        default: {
            /* Single hue, slow colour wheel (~38 s per full cycle). */
            uint16_t hue = (t / 3) & 0xFF;
            for (uint16_t i = 0; i < n; i++) {
                put_hsv(i, hue, 255, bright);
            }
            break;
        }
        }

        send_frame();
        t++;
        vTaskDelay(pdMS_TO_TICKS(RENDER_PERIOD_MS));
    }
}

/* GPIO4 is also the recovery button, but the bootloader only samples it for
 * the 3 s hold at boot; polling short presses here cannot conflict. */
static void button_task(void *arg)
{
    (void)arg;
    bool pressed = false;
    uint32_t held_ms = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(BTN_POLL_MS));
        bool now = gpio_get_level(CONFIG_BRIDGE_STRIP_LED_BTN_GPIO) == 0;
        if (now) {
            held_ms += BTN_POLL_MS;
        } else {
            if (pressed && held_ms > 0 && held_ms <= BTN_SHORT_MAX_MS) {
                /* Short press: next effect, waking the strip if it was off. */
                int on, effect, bright;
                xSemaphoreTake(s_lock, portMAX_DELAY);
                on = s_on;
                effect = s_effect;
                bright = s_bright;
                xSemaphoreGive(s_lock);
                (void)on;
                (void)bright;
                strip_led_set(1, (effect + 1) % STRIP_EFFECT_COUNT, -1);
            }
            held_ms = 0;
        }
        pressed = now;
    }
}

/* ------------------------------------------------------------------ */
/* Public API                                                           */
/* ------------------------------------------------------------------ */

esp_err_t strip_led_init(void)
{
    if (s_chan != NULL) {
        return ESP_OK;
    }

    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    state_load();

    gpio_config_t btn_cfg = {
        .pin_bit_mask = 1ULL << CONFIG_BRIDGE_STRIP_LED_BTN_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&btn_cfg);

    rmt_tx_channel_config_t cfg = {};
    cfg.gpio_num = (gpio_num_t)CONFIG_BRIDGE_STRIP_LED_GPIO;
    cfg.clk_src = RMT_CLK_SRC_DEFAULT;
    cfg.resolution_hz = 10 * 1000 * 1000; /* 100 ns tick */
    cfg.mem_block_symbols = 64;
    cfg.trans_queue_depth = 1;
    cfg.flags.with_dma = false;
    cfg.flags.invert_out = false;

    esp_err_t err = rmt_new_tx_channel(&cfg, &s_chan);
    if (err != ESP_OK) {
        /* Degrade, don't fail the boot: a missing/wrong LED config must
         * never take down the bridge. */
        ESP_LOGE(TAG, "rmt_new_tx_channel(%d): %s -- strip disabled",
                 (int)CONFIG_BRIDGE_STRIP_LED_GPIO, esp_err_to_name(err));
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
        ESP_LOGE(TAG, "rmt_new_bytes_encoder: %s -- strip disabled",
                 esp_err_to_name(err));
        rmt_del_channel(s_chan);
        s_chan = NULL;
        return err;
    }

    err = rmt_enable(s_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rmt_enable: %s -- strip disabled", esp_err_to_name(err));
        rmt_del_encoder(s_enc);
        rmt_del_channel(s_chan);
        s_enc = NULL;
        s_chan = NULL;
        return err;
    }

    /* All-off frame first: the strip powers up with undefined pixel state. */
    memset(s_frame, 0, sizeof(s_frame));
    send_frame();

    if (xTaskCreate(render_task, "strip_led", 4096, NULL, 3, NULL) != pdTRUE) {
        ESP_LOGE(TAG, "render task create failed -- strip disabled");
        rmt_del_encoder(s_enc);
        rmt_del_channel(s_chan);
        s_enc = NULL;
        s_chan = NULL;
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(button_task, "strip_btn", 2048, NULL, 2, NULL) != pdTRUE) {
        ESP_LOGE(TAG, "button task create failed -- effect button disabled");
    }

    s_avail = true;
    ESP_LOGI(TAG, "WS2812 strip: %d LEDs on GPIO%d, effect button on GPIO%d",
             CONFIG_BRIDGE_STRIP_LED_COUNT, (int)CONFIG_BRIDGE_STRIP_LED_GPIO,
             (int)CONFIG_BRIDGE_STRIP_LED_BTN_GPIO);
    return ESP_OK;
}

bool strip_led_available(void)
{
    return s_avail;
}

esp_err_t strip_led_set(int on, int effect, int brightness)
{
    if (!s_avail) {
        return ESP_ERR_INVALID_STATE;
    }
    if (effect >= 0 && effect >= STRIP_EFFECT_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    if (brightness >= 0 &&
        (brightness < STRIP_BRIGHT_MIN || brightness > STRIP_BRIGHT_MAX)) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (on >= 0) {
        s_on = on;
    }
    if (effect >= 0) {
        s_effect = effect;
    }
    if (brightness >= 0) {
        s_bright = brightness;
    }
    state_save();
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

void strip_led_state(int *on, int *effect, int *brightness)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (on != NULL) {
        *on = s_on;
    }
    if (effect != NULL) {
        *effect = s_effect;
    }
    if (brightness != NULL) {
        *brightness = s_bright;
    }
    xSemaphoreGive(s_lock);
}

void strip_led_alert(bool active)
{
    if (s_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_alert = active;
    xSemaphoreGive(s_lock);
}

bool strip_led_alert_active(void)
{
    if (s_lock == NULL) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool alert = s_alert;
    xSemaphoreGive(s_lock);
    return alert;
}

const char *strip_effect_name(int effect)
{
    return (effect >= 0 && effect < STRIP_EFFECT_COUNT)
               ? EFFECT_NAMES[effect]
               : "?";
}

esp_err_t strip_led_erase_state(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    nvs_erase_all(h);
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

#else /* !CONFIG_BRIDGE_STRIP_LED */

esp_err_t strip_led_init(void) { return ESP_OK; }
bool strip_led_available(void) { return false; }
esp_err_t strip_led_set(int on, int effect, int brightness)
{
    (void)on; (void)effect; (void)brightness;
    return ESP_ERR_INVALID_STATE;
}
void strip_led_state(int *on, int *effect, int *brightness)
{
    if (on != NULL) *on = 0;
    if (effect != NULL) *effect = 0;
    if (brightness != NULL) *brightness = 0;
}
void strip_led_alert(bool active) { (void)active; }
bool strip_led_alert_active(void) { return false; }
const char *strip_effect_name(int effect) { (void)effect; return "?"; }
esp_err_t strip_led_erase_state(void) { return ESP_OK; }

#endif /* CONFIG_BRIDGE_STRIP_LED */