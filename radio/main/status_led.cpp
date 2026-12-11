#include "status_led.h"

#include "sdkconfig.h"
#ifdef CONFIG_NCP_STATUS_LED

#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <driver/rmt_tx.h>
#include <driver/gpio.h>
#include <esp_log.h>
#include <nvs.h>

#include "boot_guard.h"
#include "zb_ncp.h"

static const char* TAG = "LED";

// WS2812 timing at a 10 MHz RMT clock (tick = 100 ns). Tolerances are wide
// (+/-150 ns); these sit mid-window for the T0H/T1H spec.
static constexpr uint16_t WS_T0H = 4;   // 0.4 us
static constexpr uint16_t WS_T0L = 8;   // 0.8 us
static constexpr uint16_t WS_T1H = 8;   // 0.8 us
static constexpr uint16_t WS_T1L = 4;   // 0.4 us

// Colors are GRB order on WS2812.
struct rgb_t { uint8_t g, r, b; };
static constexpr rgb_t COL_BOOTING{0x20, 0x20, 0x20};  // white-ish, slow blink
static constexpr rgb_t COL_SAFE    {0x00, 0x80, 0x00};  // red, fast blink
static constexpr rgb_t COL_NONET   {0x00, 0x00, 0x80};  // blue, slow blink
static constexpr rgb_t COL_NET_UP  {0x00, 0x60, 0x00};  // green, solid

static rmt_channel_handle_t s_chan = nullptr;
static rmt_encoder_handle_t s_enc = nullptr;

// Runtime enable flag (SET_LED 0x009F). Defaults to the build option, then
// follows the NVS-persisted user choice; the LED task sends black once when
// it turns dark so the WS2812 never keeps displaying a stale color.
static std::atomic<uint8_t> s_enabled{ CONFIG_NCP_STATUS_LED ? 1 : 0 };
static constexpr const char* NVS_NS = "status_led";
static constexpr const char* NVS_KEY = "enable";

static void nvs_save(uint8_t v) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, NVS_KEY, v);
        nvs_commit(h);
        nvs_close(h);
    }
    // Failure here is cosmetic (the choice just does not survive reboot);
    // never block the command path on it.
}

static void nvs_load() {
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, NVS_KEY, &v) == ESP_OK) {
            s_enabled.store(v ? 1 : 0, std::memory_order_relaxed);
        }
        nvs_close(h);
    }
}
// rmt_transmit rejects config==NULL (ESP_ERR_INVALID_ARG); zeroed struct =
// end-of-transfer level low (WS2812 idle line between updates), no loop count.
static rmt_transmit_config_t s_tx_cfg = {};

static void send_color(const rgb_t& c) {
    // One WS2812 wants 24 data bits (GRB). rmt_transmit is async; a short
    // busy-wait afterwards keeps consecutive updates serialized. The latch
    // (>50 us low) is provided by the 500 ms task period.
    uint8_t frame[3] = { c.g, c.r, c.b };
    if (rmt_transmit(s_chan, s_enc, frame, sizeof(frame), &s_tx_cfg) == ESP_OK) {
        rmt_tx_wait_all_done(s_chan, 10);
    }
}

// Patterns: {color, on_ticks, off_ticks}; 0 ticks = solid on/off.
static void led_task(void*) {
    uint32_t phase = 0;
    bool was_enabled = true;
    while (true) {
        uint8_t en = s_enabled.load(std::memory_order_relaxed);
        if (!en) {
            // Go dark exactly once (keep the frame in the WS2812 latched),
            // then just idle without touching RMT.
            if (was_enabled) {
                send_color({0, 0, 0});
                was_enabled = false;
            }
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        was_enabled = true;

        // State precedence: safe mode > booting > net_state. All inputs are
        // stack-free flags (see status_led.h); safe_mode is sticky per boot.
        bool safe = boot_guard::safe_mode();
        bool alive = boot_guard::zboss_alive();
        uint8_t net = zb_ncp::net_state();

        if (safe) {
            // 2 Hz fast blink
            send_color((phase % 2) ? rgb_t{0, 0, 0} : COL_SAFE);
            vTaskDelay(pdMS_TO_TICKS(250));
        } else if (!alive) {
            // 1 Hz slow blink while the boot deadline is running
            send_color((phase % 2) ? rgb_t{0, 0, 0} : COL_BOOTING);
            vTaskDelay(pdMS_TO_TICKS(500));
        } else if (net) {
            send_color(COL_NET_UP);
            vTaskDelay(pdMS_TO_TICKS(500));
        } else {
            // ZBOSS alive, no network on air: blue slow blink
            send_color((phase % 2) ? rgb_t{0, 0, 0} : COL_NONET);
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        ++phase;
    }
}

void status_led::start() {
    // NOTE: no nvs_load() here -- status_led::start() runs before
    // nvs_flash_init() in app::init(), so the persisted enable flag is
    // loaded later from status_led::nvs_ready(). Until then the build
    // default applies (boot/safe-mode patterns stay visible).
    gpio_num_t pin = (gpio_num_t)CONFIG_NCP_STATUS_LED_GPIO;

    rmt_tx_channel_config_t cfg = {};
    cfg.gpio_num = pin;
    cfg.clk_src = RMT_CLK_SRC_DEFAULT;
    cfg.resolution_hz = 10 * 1000 * 1000;   // 100 ns tick
    cfg.mem_block_symbols = 64;   // H2 RMT requires even and >= 48
    cfg.trans_queue_depth = 1;
    cfg.flags.with_dma = false;
    cfg.flags.invert_out = false;

    esp_err_t err = rmt_new_tx_channel(&cfg, &s_chan);
    if (err != ESP_OK) {
        // Degrade, don't fail the boot: a missing/wrong LED config must never
        // take down the NCP (same policy as the UART transport init).
        ESP_LOGE(TAG, "rmt_new_tx_channel(%d): %d -- LED disabled", pin, err);
        s_chan = nullptr;
        return;
    }

    rmt_bytes_encoder_config_t enc_cfg = {};
    enc_cfg.bit0.level0 = 1; enc_cfg.bit0.duration0 = WS_T0H;
    enc_cfg.bit0.level1 = 0; enc_cfg.bit0.duration1 = WS_T0L;
    enc_cfg.bit1.level0 = 1; enc_cfg.bit1.duration0 = WS_T1H;
    enc_cfg.bit1.level1 = 0; enc_cfg.bit1.duration1 = WS_T1L;
    enc_cfg.flags.msb_first = 1;
    err = rmt_new_bytes_encoder(&enc_cfg, &s_enc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rmt_new_bytes_encoder: %d -- LED disabled", err);
        rmt_del_channel(s_chan);
        s_chan = nullptr;
        return;
    }

    err = rmt_enable(s_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rmt_enable: %d -- LED disabled", err);
        rmt_del_encoder(s_enc);
        rmt_del_channel(s_chan);
        s_enc = nullptr;
        s_chan = nullptr;
        return;
    }

    if (xTaskCreate(&led_task, "status_led", 2048, nullptr, 3, nullptr) != pdTRUE) {
        ESP_LOGE(TAG, "task create failed -- LED disabled");
        return;
    }
    ESP_LOGI(TAG, "WS2812 status LED on GPIO%d", pin);
}

void status_led::nvs_ready() {
    // Called from app::init() right after nvs_flash_init(): apply the
    // persisted user choice. From here on the LED task goes dark on the
    // next tick if the flag was disabled before the reboot.
    nvs_load();
}

uint8_t status_led::set_mode(uint8_t mode) {
    uint8_t v;
    switch (mode) {
    case 0: v = 0; break;
    case 1: v = 1; break;
    case 2: v = CONFIG_NCP_STATUS_LED ? 1 : 0; break;  // build default
    default: return s_enabled.load(std::memory_order_relaxed);  // unknown: no-op
    }
    s_enabled.store(v, std::memory_order_relaxed);
    nvs_save(v);
    ESP_LOGI(TAG, "LED set %s (NVS persisted)", v ? "on" : "off");
    return v;
}

uint8_t status_led::enabled() {
    return s_enabled.load(std::memory_order_relaxed);
}

#else  // !CONFIG_NCP_STATUS_LED

void status_led::start() {}
void status_led::nvs_ready() {}

// Compiled-out LED: accept mode 2 (=build default, i.e. nothing) as a no-op
// success and report 0; hosts query GET_BUILD_INFO bit3 to know the LED
// feature is absent.
uint8_t status_led::set_mode(uint8_t mode) { return 0; }
uint8_t status_led::enabled() { return 0; }

#endif
