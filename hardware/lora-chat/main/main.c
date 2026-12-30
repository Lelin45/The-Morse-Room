/*
 * LoRa Chat for Heltec WiFi LoRa 32 V3
 *
 * Each board is an independent node:
 *   phone --Wi-Fi AP / HTTP--> this board --LoRa broadcast--> every board in range --> their phones
 *
 * Tasks:
 *   radio  (core 1, prio 6) - owns the SX1262: TX queue, RX, ACK/retry, de-duplication  [chat.c]
 *   httpd  (default)        - chat page + JSON API, never touches the radio            [web.c]
 *   dns    (prio 3)         - captive portal DNS                                       [dns_server.c]
 *   main   (this)           - OLED status screen + PRG button test message
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "board.h"
#include "chat.h"
#include "dns_server.h"
#include "msg_store.h"
#include "oled.h"
#include "web.h"
#include "driver/gpio.h"
#include "esp_chip_info.h"
#include "esp_event.h"
#include "esp_flash.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "main";

app_identity_t g_app;
static volatile int s_clients;

int app_wifi_clients(void)
{
    return s_clients;
}

/* ------------------------------------------------------------------ hardware info */

static void log_hardware(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    uint32_t flash_mb = flash / (1024 * 1024);
    ESP_LOGI(TAG, "chip %s rev v%d.%d, %d cores, %" PRIu32 " MB flash, free heap %" PRIu32 " B",
             CONFIG_IDF_TARGET, chip.revision / 100, chip.revision % 100, chip.cores, flash_mb,
             esp_get_free_heap_size());
    if (flash_mb != BOARD_EXPECTED_FLASH_MB) {
        ESP_LOGW(TAG, "Heltec WiFi LoRa 32 V3 has %d MB flash but %" PRIu32 " MB was detected. "
                 "If this is a V4 board, its external PA/LNA front end is NOT driven by this firmware.",
                 BOARD_EXPECTED_FLASH_MB, flash_mb);
    }
}

static void make_identity(void)
{
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
    g_app.node_id = ((uint32_t)mac[2] << 24) | ((uint32_t)mac[3] << 16) | ((uint32_t)mac[4] << 8) | mac[5];
    snprintf(g_app.short_id, sizeof(g_app.short_id), "%02X%02X", mac[4], mac[5]);
    int n = snprintf(g_app.ssid, sizeof(g_app.ssid), "%s%s", CONFIG_LORACHAT_AP_SSID_PREFIX, g_app.short_id);
    if (n >= (int)sizeof(g_app.ssid)) {
        ESP_LOGW(TAG, "SSID prefix too long - truncated to 32 characters");
    }
    ESP_LOGI(TAG, "node ID %08" PRIX32 " (MAC " MACSTR ")", g_app.node_id, MAC2STR(mac));
}

/* ------------------------------------------------------------------ Wi-Fi AP */

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *e = data;
        s_clients++;
        ESP_LOGI(TAG, "phone connected    " MACSTR " (aid %d) - %d connected", MAC2STR(e->mac), e->aid, s_clients);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *e = data;
        if (s_clients > 0) {
            s_clients--;
        }
        ESP_LOGI(TAG, "phone disconnected " MACSTR " - %d connected", MAC2STR(e->mac), s_clients);
    } else if (base == IP_EVENT && id == IP_EVENT_AP_STAIPASSIGNED) {
        ip_event_ap_staipassigned_t *e = data;
        ESP_LOGI(TAG, "phone got IP " IPSTR " - open http://%s/", IP2STR(&e->ip), g_app.ip_str);
    }
}

static void wifi_start_ap(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *ap = esp_netif_create_default_wifi_ap();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED, wifi_event, NULL));

    wifi_config_t wc = { 0 };
    memcpy(wc.ap.ssid, g_app.ssid, strlen(g_app.ssid));
    wc.ap.ssid_len = strlen(g_app.ssid);
    wc.ap.channel = CONFIG_LORACHAT_AP_CHANNEL;
    wc.ap.max_connection = CONFIG_LORACHAT_AP_MAX_CLIENTS;
    wc.ap.pmf_cfg.required = false;
    const char *pw = CONFIG_LORACHAT_AP_PASSWORD;
    size_t pwlen = strlen(pw);
    if (pwlen >= 8 && pwlen < sizeof(wc.ap.password)) {
        memcpy(wc.ap.password, pw, pwlen);
        wc.ap.authmode = WIFI_AUTH_WPA2_PSK;
        g_app.open_network = false;
    } else {
        if (pwlen) {
            ESP_LOGW(TAG, "AP password must be 8-63 characters - starting an OPEN network instead");
        }
        wc.ap.authmode = WIFI_AUTH_OPEN;
        g_app.open_network = true;
    }
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());

    esp_netif_ip_info_t ip;
    ESP_ERROR_CHECK(esp_netif_get_ip_info(ap, &ip));
    g_app.ap_ip = ip.ip.addr;
    snprintf(g_app.ip_str, sizeof(g_app.ip_str), IPSTR, IP2STR(&ip.ip));
    ESP_LOGI(TAG, "Wi-Fi AP \"%s\" (%s) on channel %d, address %s",
             g_app.ssid, g_app.open_network ? "open" : "WPA2", CONFIG_LORACHAT_AP_CHANNEL, g_app.ip_str);
}

/* ------------------------------------------------------------------ OLED + button */

static void draw_screen(bool oled_ok)
{
    if (!oled_ok) {
        return;
    }
    chat_status_t st;
    chat_get_status(&st);
    chat_peer_t peers[CHAT_MAX_PEERS];
    int np = chat_get_peers(peers, CHAT_MAX_PEERS, 15 * 60 * 1000);

    oled_clear();
    oled_row(0, "%-16s%5s", g_app.ssid, !st.radio_ok ? "ERR" : strcmp(st.radio_state, "tx") == 0 ? "TX" :
             st.cfg.phase != CHAT_CFG_IDLE ? "SYNC" : "LoRa");
    if (g_app.open_network) {
        oled_row(1, "Wi-Fi: open network");
    } else {
        oled_row(1, "Pass: %s", CONFIG_LORACHAT_AP_PASSWORD);
    }
    oled_row(2, "http://%s", g_app.ip_str);
    oled_row(3, "%.3f SF%u BW%g", st.freq_hz / 1e6, st.sf, st.bw_hz / 1000.0);
    oled_row(4, "TX%-4" PRIu32 " RX%-4" PRIu32 " Ph%d", st.tx_ok, st.rx_ok, app_wifi_clients());
    if (st.last_rx_ms) {
        oled_row(5, "Peers %d  %ddBm", np, st.last_rssi);
    } else {
        oled_row(5, "Peers %d", np);
    }
    if (st.last_text[0]) {
        oled_row(6, "%.21s", st.last_text);
        if (strlen(st.last_text) > OLED_COLS) {
            oled_row(7, "%.21s", st.last_text + OLED_COLS);
        }
    } else {
        oled_row(6, "PRG btn: test msg");
    }
    oled_flush();
}

/* ------------------------------------------------------------------ main */

void app_main(void)
{
    ESP_LOGI(TAG, "=== LoRa Chat for Heltec WiFi LoRa 32 V3 ===");
    log_hardware();

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* Vext powers the OLED (and the LoRa antenna boost circuitry on V3) */
    gpio_config_t vext = { .pin_bit_mask = 1ULL << BOARD_VEXT_CTRL, .mode = GPIO_MODE_OUTPUT };
    gpio_config(&vext);
    gpio_set_level(BOARD_VEXT_CTRL, 0);
    vTaskDelay(pdMS_TO_TICKS(50));

    gpio_config_t btn = {
        .pin_bit_mask = 1ULL << BOARD_BUTTON_PRG,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&btn);

    make_identity();
    store_init();
    chat_init(g_app.node_id);
    wifi_start_ap();
    ESP_ERROR_CHECK(web_start());
    if (APP_CAPTIVE_PORTAL) {
        dns_server_start(g_app.ap_ip);
    }

    bool oled_ok = false;
    if (APP_USE_OLED) {
        oled_ok = oled_init(BOARD_OLED_SDA, BOARD_OLED_SCL, BOARD_OLED_RST, BOARD_OLED_ADDR) == ESP_OK;
    }

    ESP_LOGI(TAG, "ready: join Wi-Fi \"%s\" and open http://%s/", g_app.ssid, g_app.ip_str);

    int64_t next_draw = 0;
    int pressed_ms = 0;
    uint32_t ping_no = 0;
    for (;;) {
        /* PRG button: send a test broadcast (handy for range tests without a phone) */
        if (gpio_get_level(BOARD_BUTTON_PRG) == 0) {
            pressed_ms += 20;
            if (pressed_ms == 60) {
                char name[PKT_NAME_MAX + 1], text[96];
                snprintf(name, sizeof(name), "Node-%s", g_app.short_id);
                snprintf(text, sizeof(text), "Test #%" PRIu32 " from %s (PRG button)", ++ping_no, g_app.ssid);
                esp_err_t e = chat_send(name, text, NULL);
                ESP_LOGI(TAG, "PRG button -> test message: %s", e == ESP_OK ? "queued" : esp_err_to_name(e));
                next_draw = 0;
            }
        } else {
            pressed_ms = 0;
        }

        int64_t now = esp_timer_get_time() / 1000;
        if (now >= next_draw) {
            draw_screen(oled_ok);
            next_draw = now + 1000;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
