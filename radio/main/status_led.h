#pragma once

#include <cstdint>

// Optional on-board WS2812 status LED (ESP32-H2 SuperMini: GPIO8; ESP32-H2 /
// C6 DevKit boards also route their addressable LED to GPIO8). Enable with
// menuconfig -> "Zigbee Network Co-processor" -> NCP_STATUS_LED.
//
// Why an LED on a headless coordinator: the stick is flashed once and may
// live inside a router case where no host console is reachable. The LED is
// the only local, human-readable statement of where the boot got stuck:
//   - booting (ZBOSS not alive yet, boot deadline armed): white slow blink
//   - safe mode (boot_guard WEDGE-1):                     red fast blink
//   - ZBOSS up, no network on air:                        blue slow blink
//   - network up (ZBOSS signals resumed/formed):          green solid
//
// Implementation notes:
//   - Driven via the RMT peripheral (1 MHz-ish symbol timing for WS2812),
//     no external component dependency.
//   - The GPIO doubles as a strapping pin on several boards (GPIO8 on
//     H2/C6: boot mode + ROM log). The pin is only ever an OUTPUT from
//     app_main onward, never read, never fitted with pulls — strap sampling
//     happens during reset while the pad is high-impedance.
//   - The pattern task polls stack-free state only (boot_guard flags +
//     zb_ncp::net_state()); it never calls into ZBOSS.
namespace status_led {

// Create the pattern task. Call once from app_main, before app::init() so
// the LED already reflects the boot. No-op when NCP_STATUS_LED is off.
void start();

// Apply the NVS-persisted enable flag. Call once from app::init() right
// after nvs_flash_init() (NVS must be mounted; start() runs before that).
// No-op when NCP_STATUS_LED is off.
void nvs_ready();

// Runtime enable/disable (SET_LED 0x009F). The choice is persisted in NVS
// and survives reboot; returns the effective state after the call.
// mode: 0 = off, 1 = on, 2 = revert to the build default (CONFIG_NCP_STATUS_LED).
uint8_t set_mode(uint8_t mode);

// Current effective state (1 = patterns running, 0 = dark).
uint8_t enabled();

}
