#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t node_id;       /* from the chip MAC, used as the LoRa sender ID */
    char short_id[5];       /* last 4 hex digits of the MAC, e.g. "1A2B" */
    char ssid[33];
    char ip_str[16];        /* soft-AP address, normally 192.168.4.1 */
    uint32_t ap_ip;         /* same, lwIP byte order */
    bool open_network;
} app_identity_t;

extern app_identity_t g_app;

int app_wifi_clients(void);
