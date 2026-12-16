#include "tcp_bridge.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include "events.h"
#include "uart_link.h"

#include "stats.h"

static const char *TAG = "tcp";

/* Single NCP host: one client at a time. A second connection waits in the
 * listen backlog until the first one disconnects. */
static int s_client = -1;
static SemaphoreHandle_t s_lock;
static bool s_maintenance;

/* Info about the current client for the status API. */
static char s_peer[16];
static uint32_t s_since;
static atomic_uint s_rx_total;
static atomic_uint s_tx_total;

bool tcp_bridge_connected(void)
{
    if (s_lock == NULL) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool conn = s_client >= 0;
    xSemaphoreGive(s_lock);
    return conn;
}

void tcp_bridge_client_info(tcp_client_info_t *out)
{
    if (s_lock == NULL) {
        out->connected = false;
        out->peer[0] = '\0';
        out->since = 0;
        out->rx = 0;
        out->tx = 0;
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    out->connected = s_client >= 0;
    strlcpy(out->peer, out->connected ? s_peer : "", sizeof(out->peer));
    out->since = s_since;
    xSemaphoreGive(s_lock);
    out->rx = atomic_load(&s_rx_total);
    out->tx = atomic_load(&s_tx_total);
}

void tcp_bridge_disconnect(void)
{
    if (s_lock == NULL) {
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_client >= 0) {
        /* The reader loop sees EOF/error, clears s_client and closes it. */
        shutdown(s_client, SHUT_RDWR);
    }
    xSemaphoreGive(s_lock);
}

esp_err_t tcp_bridge_maintenance_begin(void)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_maintenance = true;
    if (s_client >= 0) {
        shutdown(s_client, SHUT_RDWR);
    }
    xSemaphoreGive(s_lock);

    /* Wait for the reader loop to drop the old client. The maintenance flag
     * already prevents it from forwarding any further RX bytes, so a timeout
     * only delays cleanup; it cannot interleave traffic with the session. */
    for (int i = 0; i < 50 && tcp_bridge_connected(); i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (tcp_bridge_connected()) {
        ESP_LOGW(TAG, "old client did not disconnect before maintenance");
    } else {
        ESP_LOGI(TAG, "maintenance mode: TCP client paused");
    }
    return ESP_OK;
}

void tcp_bridge_maintenance_end(void)
{
    if (s_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool was = s_maintenance;
    s_maintenance = false;
    xSemaphoreGive(s_lock);
    if (was) {
        ESP_LOGI(TAG, "maintenance mode ended: accepting TCP clients");
    }
}

int tcp_bridge_send(const void *data, size_t len)
{
    const uint8_t *p = data;
    size_t off = 0;
    int rc = -1;

    if (s_lock == NULL || xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return -1;
    }

    /* Maintenance owns the NCP link: never forward stale radio bytes to an
     * old/half-closed socket while backup/restore is in progress. */
    if (s_maintenance) {
        xSemaphoreGive(s_lock);
        return -1;
    }

    if (s_client >= 0) {
        while (off < len) {
            int n = send(s_client, p + off, len - off, 0);
            if (n <= 0) {
                ESP_LOGW(TAG, "send failed: errno %d", errno);
                /* Wake the reader loop so it closes the socket exactly once. */
                shutdown(s_client, SHUT_RDWR);
                break;
            }
            off += (size_t)n;
            atomic_fetch_add(&s_tx_total, (unsigned)n);
        }
        rc = (off == len) ? 0 : -1;
    }

    xSemaphoreGive(s_lock);
    return rc;
}

static int create_server(uint16_t port)
{
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        ESP_LOGE(TAG, "socket: errno %d", errno);
        return -1;
    }

    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port = htons(port),
    };
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind :%u failed: errno %d", port, errno);
        close(srv);
        return -1;
    }
    if (listen(srv, 1) != 0) {
        ESP_LOGE(TAG, "listen: errno %d", errno);
        close(srv);
        return -1;
    }

    ESP_LOGI(TAG, "listening on :%u", port);
    return srv;
}

static void server_task(void *arg)
{
    const uint16_t port = (uint16_t)(uintptr_t)arg;
    uint8_t buf[1024];

    for (;;) {
        int srv = create_server(port);
        if (srv < 0) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        for (;;) {
            struct sockaddr_in peer;
            socklen_t peer_len = sizeof(peer);
            int c = accept(srv, (struct sockaddr *)&peer, &peer_len);
            if (c < 0) {
                ESP_LOGW(TAG, "accept: errno %d", errno);
                vTaskDelay(pdMS_TO_TICKS(200));
                continue;
            }

            int yes = 1;
            setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
            setsockopt(c, SOL_SOCKET, SO_KEEPALIVE, &yes, sizeof(yes));
            struct timeval snd_timeout = { .tv_sec = 5, .tv_usec = 0 };
            setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &snd_timeout, sizeof(snd_timeout));

            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_maintenance) {
                xSemaphoreGive(s_lock);
                ESP_LOGI(TAG, "client rejected: maintenance in progress");
                shutdown(c, SHUT_RDWR);
                close(c);
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            s_client = c;
            snprintf(s_peer, sizeof(s_peer), "%s:%u", inet_ntoa(peer.sin_addr),
                     ntohs(peer.sin_port));
            s_since = (uint32_t)(esp_timer_get_time() / 1000000LL);
            xSemaphoreGive(s_lock);

            ESP_LOGI(TAG, "client %s connected", s_peer);
            events_log(EV_TCP_CONNECT, "Zigbee2MQTT подключился (%s)", s_peer);

            for (;;) {
                int n = recv(c, buf, sizeof(buf), 0);
                if (n > 0) {
                    /* Serialize with maintenance mode: once it starts, the
                     * old reader must not inject a late chunk into UART. */
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    const bool allow = !s_maintenance;
                    if (allow) {
                        uart_link_write(buf, n);
                        traffic_note_tx((unsigned)n);
                        atomic_fetch_add(&s_rx_total, (unsigned)n);
                    }
                    xSemaphoreGive(s_lock);
                    if (!allow) {
                        break;
                    }
                    continue;
                }
                if (n < 0) {
                    ESP_LOGW(TAG, "recv: errno %d", errno);
                }
                break;
            }

            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_client == c) {
                s_client = -1;
            }
            s_peer[0] = '\0';
            xSemaphoreGive(s_lock);

            shutdown(c, SHUT_RDWR);
            close(c);
            ESP_LOGI(TAG, "client disconnected");
            events_log(EV_TCP_DISCONNECT, "Zigbee2MQTT отключился");
        }
    }
}

esp_err_t tcp_bridge_start(uint16_t port)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    BaseType_t ok = xTaskCreatePinnedToCore(server_task, "tcp_srv", 4096,
                                            (void *)(uintptr_t)port, 10, NULL, 0);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
