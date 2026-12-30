/*
 * Captive-portal DNS responder (UDP/53). Every A query is answered with the soft-AP
 * address, so phones detect a captive portal and open the chat page automatically,
 * and no DNS lookup ever stalls waiting for an internet that does not exist.
 */
#include <string.h>
#include "dns_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "dns";
static uint32_t s_ip;

/* Build the response in place. Returns response length or 0 to ignore the packet. */
static int dns_answer(uint8_t *buf, int len, int cap)
{
    if (len < 12) {
        return 0;
    }
    uint8_t opcode = (buf[2] >> 3) & 0x0F;
    if (buf[2] & 0x80) {
        return 0; /* a response, not a query */
    }
    uint16_t qdcount = (buf[4] << 8) | buf[5];

    int p = 12;
    if (qdcount >= 1) {
        while (p < len && buf[p] != 0) {
            if ((buf[p] & 0xC0) || p + buf[p] + 1 >= len) {
                return 0; /* compression in a question or overrun: malformed */
            }
            p += buf[p] + 1;
        }
        p++; /* root label */
        if (p + 4 > len) {
            return 0;
        }
    }
    uint16_t qtype = qdcount ? (buf[p] << 8) | buf[p + 1] : 0;
    uint16_t qclass = qdcount ? (buf[p + 2] << 8) | buf[p + 3] : 0;
    int qend = qdcount ? p + 4 : 12;

    buf[2] = 0x80 | (opcode << 3) | 0x04 | (buf[2] & 0x01); /* QR, opcode, AA, RD copied */
    buf[3] = 0x80 | (opcode ? 4 : 0);                       /* RA, NOTIMP for non-queries */
    buf[4] = 0; buf[5] = qdcount ? 1 : 0;                   /* echo only the first question */
    buf[6] = 0; buf[7] = 0;                                 /* ANCOUNT */
    memset(&buf[8], 0, 4);                                  /* NSCOUNT, ARCOUNT */

    int n = qend; /* drop any additional records (EDNS) */
    if (opcode == 0 && qdcount && (qtype == 1 || qtype == 255) && qclass == 1 && n + 16 <= cap) {
        static const uint8_t ans[12] = { 0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x04 };
        memcpy(&buf[n], ans, sizeof(ans));
        memcpy(&buf[n + 12], &s_ip, 4); /* already network byte order */
        n += 16;
        buf[7] = 1;
    }
    return n;
}

static void dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket failed");
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind to port 53 failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "captive-portal DNS running");

    uint8_t buf[512];
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int len = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
        if (len <= 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        int n = dns_answer(buf, len, sizeof(buf));
        if (n > 0) {
            sendto(sock, buf, n, 0, (struct sockaddr *)&from, fl);
        }
    }
}

esp_err_t dns_server_start(uint32_t ip)
{
    s_ip = ip;
    return xTaskCreate(dns_task, "dns", 3072, NULL, 3, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
