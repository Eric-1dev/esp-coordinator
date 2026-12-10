#include "dns_hijack.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include "wifi_mgr.h"

static const char *TAG = "dns";

static bool s_started;

static size_t skip_name(const uint8_t *buf, size_t len, size_t off)
{
    while (off < len) {
        uint8_t l = buf[off];
        if (l == 0) {
            return off + 1;
        }
        if ((l & 0xC0) == 0xC0) {
            return off + 2;
        }
        if (l > 63) {
            return 0;
        }
        off += 1 + l;
    }
    return 0;
}

static void dns_task(void *arg)
{
    (void)arg;

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket() failed");
        vTaskDelete(NULL);
        return;
    }

    int yes = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port = htons(53),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind :53 failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "captive DNS responder listening on :53");

    uint8_t in[512];
    uint8_t out[512];

    for (;;) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int n = recvfrom(sock, in, sizeof(in), 0,
                         (struct sockaddr *)&peer, &peer_len);
        if (n < 12) {
            continue;
        }

        esp_ip4_addr_t ap_ip;
        if (!wifi_mgr_ap_ip(&ap_ip)) {
            continue;
        }

        /* Only standard queries with at least one question. */
        if ((in[2] & 0x80) || in[4] != 0 || in[5] < 1) {
            continue;
        }

        size_t qend = skip_name(in, (size_t)n, 12);
        if (qend == 0 || qend + 4 > (size_t)n) {
            continue;
        }
        qend += 4; /* QTYPE + QCLASS */
        if (qend + 16 > sizeof(out)) {
            continue;
        }

        memcpy(out, in, qend);
        out[2] |= 0x80;  /* QR = response */
        out[3] = 0x80;   /* RA = 1, RCODE = 0 */
        out[6] = 0x00;
        out[7] = 0x01;   /* ANCOUNT = 1 */
        out[8] = 0x00;
        out[9] = 0x00;
        out[10] = 0x00;
        out[11] = 0x00;

        size_t p = qend;
        out[p++] = 0xC0; /* name -> offset 12 */
        out[p++] = 0x0C;
        out[p++] = 0x00;
        out[p++] = 0x01; /* A */
        out[p++] = 0x00;
        out[p++] = 0x01; /* IN */
        out[p++] = 0x00;
        out[p++] = 0x00;
        out[p++] = 0x00;
        out[p++] = 60;   /* TTL */
        out[p++] = 0x00;
        out[p++] = 0x04;
        memcpy(&out[p], &ap_ip.addr, 4);
        p += 4;

        sendto(sock, out, p, 0, (struct sockaddr *)&peer, peer_len);
    }
}

void dns_hijack_start(void)
{
    if (s_started) {
        return;
    }
    s_started = true;
    xTaskCreate(dns_task, "dns", 3072, NULL, 3, NULL);
}
