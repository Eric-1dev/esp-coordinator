#include "uart_link.h"

#include <stdatomic.h>

#include "driver/uart.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "tcp_bridge.h"
#include "stats.h"

#define UART_PORT   UART_NUM_1
#define UART_RX_BUF 8192
#define UART_TX_BUF 8192

static const char *TAG = "uart";

static atomic_uint_fast32_t s_rx_bytes;
static atomic_uint_fast32_t s_dropped_bytes;

static void uart_rx_task(void *arg)
{
    (void)arg;
    uint8_t buf[1024];

    for (;;) {
        int n = uart_read_bytes(UART_PORT, buf, sizeof(buf), pdMS_TO_TICKS(100));
        if (n <= 0) {
            continue;
        }

        atomic_fetch_add(&s_rx_bytes, (unsigned)n);
        traffic_note_rx((unsigned)n);

        /* No client: keep draining the radio so its UART never backs up.
         * Z2M re-syncs via NCP queries/backup after (re)connect. */
        if (tcp_bridge_send(buf, n) < 0) {
            atomic_fetch_add(&s_dropped_bytes, (unsigned)n);
            traffic_note_dropped((unsigned)n);
        }
    }
}

esp_err_t uart_link_init(int tx_gpio, int rx_gpio, int baud)
{
    const uart_config_t cfg = {
        .baud_rate = baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    ESP_RETURN_ON_ERROR(uart_driver_install(UART_PORT, UART_RX_BUF, UART_TX_BUF, 0, NULL, 0),
                        TAG, "uart_driver_install failed");
    ESP_RETURN_ON_ERROR(uart_param_config(UART_PORT, &cfg), TAG, "uart_param_config failed");
    ESP_RETURN_ON_ERROR(uart_set_pin(UART_PORT, tx_gpio, rx_gpio,
                                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE),
                        TAG, "uart_set_pin failed");

    ESP_LOGI(TAG, "UART%d ready: TX=%d RX=%d %d 8N1", UART_PORT, tx_gpio, rx_gpio, baud);

    BaseType_t ok = xTaskCreatePinnedToCore(uart_rx_task, "uart_rx", 4096, NULL, 12, NULL, 1);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

int uart_link_write(const uint8_t *data, int len)
{
    return uart_write_bytes(UART_PORT, data, len);
}

uint32_t uart_link_rx_bytes(void)
{
    return (uint32_t)atomic_load(&s_rx_bytes);
}

uint32_t uart_link_dropped_bytes(void)
{
    return (uint32_t)atomic_load(&s_dropped_bytes);
}
