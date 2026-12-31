/*
 * Radio task: the single owner of the SX1262.
 *
 *  - Web/button code calls chat_send(): the message goes into the message store
 *    (status "queued") and into a FreeRTOS queue. Nothing here blocks the web server.
 *  - The radio task sleeps until the DIO1 interrupt fires, a send request arrives or a
 *    timer (ACK window, scheduled ACK, beacon) is due.
 *  - Every transmission is preceded by channel activity detection (listen-before-talk).
 *  - Received MSG packets are validated, de-duplicated, stored and acknowledged after a
 *    random delay so that several receivers don't ACK at the same moment.
 *  - Unacknowledged messages are retransmitted (same message ID, RETX flag).
 *  - Spreading factor and bandwidth can be changed at run time, on this board or on all
 *    boards nearby at once (see "changing the LoRa settings" below).
 *  - In Morse mode none of this runs: the task then only calls morse_poll() [morse.c].
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "chat.h"
#include "board.h"
#include "led.h"
#include "location.h"
#include "lora_params.h"
#include "morse.h"
#include "msg_store.h"
#include "settings.h"
#include "sx1262.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "chat";

#define OUTBOX_SLOTS     4
#define ACKJOB_SLOTS     8
#define DEDUP_SLOTS      64
#define TXQ_LEN          6
#define MAX_CAD_BUSY     6       /* after this many busy channel checks, transmit anyway */
#define HEALTH_PERIOD_MS 5000
#define REINIT_PERIOD_MS 5000
#define CFG_TRIES        3       /* announcements / probes when changing the LoRa settings */
#define CFG_COMMITS      3

typedef struct {
    uint32_t seq;
    char name[PKT_NAME_MAX + 1];
    char text[PKT_TEXT_MAX + 1];
} tx_req_t;

typedef struct {
    bool used;
    bool need_tx;           /* true: transmit at due_ms, false: ACK window ends at due_ms */
    uint8_t tries;
    uint8_t busy;
    uint8_t nacked;
    uint32_t acked[CHAT_MAX_PEERS];
    uint32_t seq;
    int64_t due_ms;
    packet_t pkt;
} outbox_t;

typedef struct {
    bool used;
    uint8_t busy;
    uint32_t dst, msg_id;
    int64_t due_ms;
} ackjob_t;

typedef struct {
    uint32_t src, id;
} dedup_t;

static uint32_t s_node_id;
static TaskHandle_t s_task;
static QueueHandle_t s_txq;
static SemaphoreHandle_t s_lock;          /* protects s_status and s_peers */
static chat_status_t s_status;
static chat_peer_t s_peers[CHAT_MAX_PEERS];

/* radio-task private state */
static sx1262_config_t s_cfg;
static outbox_t s_out[OUTBOX_SLOTS];
static ackjob_t s_acks[ACKJOB_SLOTS];
static dedup_t s_dedup[DEDUP_SLOTS];
static int s_dedup_pos;
static uint32_t s_next_msg_id;
static uint32_t s_hello_count;
static int64_t s_hello_due;
static bool s_hello_reply;      /* next HELLO answers a newly heard board */
static uint8_t s_hello_busy;
static int64_t s_led_off_ms;
static int64_t s_next_health_ms;
static int64_t s_next_reinit_ms;
static uint32_t s_ack_air_ms;
static uint32_t s_ack_jitter_ms;
static uint32_t s_ack_window_ms;
static uint32_t s_hello_air_ms;
static uint32_t s_hello_ms;     /* beacon interval on the current settings, 0 = off */
static uint32_t s_cfg_air_ms;

/* Change of the LoRa settings. The board that starts it goes PREPARE -> PROBE -> COMMIT,
 * the boards that follow it go ARMED -> AWAIT. */
typedef enum { SW_IDLE = 0, SW_PREPARE, SW_PROBE, SW_COMMIT, SW_ARMED, SW_AWAIT } sw_phase_t;

static struct {
    sw_phase_t phase;
    uint32_t src, id;           /* who started it, and the ID its packets carry */
    uint8_t sf, old_sf;
    uint32_t bw_hz, old_bw_hz;
    int64_t at_ms;              /* PREPARE/ARMED: switch, PROBE/AWAIT: give up; 0 = not set */
    outbox_t out;               /* starter only: retry and ACK bookkeeping */
    uint32_t expect[CHAT_MAX_PEERS];    /* starter only: boards that have to follow */
    uint8_t nexpect;
    bool saved;
} s_sw;

/* Request from the web server, protected by s_lock */
static struct {
    bool pending, sync;
    uint8_t sf;
    uint32_t bw_hz;
    bool mode_pending, morse;
} s_req;

static bool s_morse;            /* radio task: which mode the radio is in */

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static uint32_t rand_range(uint32_t lo, uint32_t hi)
{
    return hi > lo ? lo + esp_random() % (hi - lo + 1) : lo;
}

static uint32_t max_u32(uint32_t a, uint32_t b)
{
    return a > b ? a : b;
}

static void set_state(const char *state, bool ok)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.radio_state = state;
    s_status.radio_ok = ok;
    xSemaphoreGive(s_lock);
}

#define STAT_INC(field)                                  \
    do {                                                 \
        xSemaphoreTake(s_lock, portMAX_DELAY);           \
        s_status.field++;                                \
        xSemaphoreGive(s_lock);                          \
    } while (0)

static void led(bool on, uint32_t hold_ms)
{
    led_set(on);
    s_led_off_ms = on ? now_ms() + hold_ms : 0;
}

static void IRAM_ATTR on_dio1(void *arg)
{
    BaseType_t woken = pdFALSE;
    if (s_task) {
        vTaskNotifyGiveFromISR(s_task, &woken);
    }
    portYIELD_FROM_ISR(woken);
}

/* ------------------------------------------------------------------ peers / dedup */

/* A peer only counts while we are on the settings we heard it on. Call locked. */
static bool peer_reachable(const chat_peer_t *p)
{
    return p->id && p->sf == s_status.sf && p->bw_hz == s_status.bw_hz;
}

/* Peers heard within this window are expected to acknowledge our messages */
static bool peer_active(const chat_peer_t *p, int64_t now)
{
    int64_t window = s_hello_ms ? 3 * (int64_t)s_hello_ms + 30000 : 5 * 60 * 1000;
    return peer_reachable(p) && now - p->last_ms <= window;
}

/* Returns true if this node was not known yet on the current settings */
static bool peer_heard(uint32_t id, const char *name, int16_t rssi, int8_t snr_x4)
{
    bool is_new = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int slot = -1, oldest = 0;
    for (int i = 0; i < CHAT_MAX_PEERS; i++) {
        if (s_peers[i].id == id) {
            slot = i;
            break;
        }
        if (s_peers[i].id == 0 && slot < 0) {
            slot = i;
        }
        if (s_peers[i].last_ms < s_peers[oldest].last_ms) {
            oldest = i;
        }
    }
    if (slot < 0) {
        slot = oldest;
    }
    chat_peer_t *p = &s_peers[slot];
    if (p->id != id) {
        memset(p, 0, sizeof(*p));
        p->id = id;
        is_new = true;
        ESP_LOGI(TAG, "new peer %08" PRIX32 " (RSSI %d dBm)", id, rssi);
    }
    if (!peer_reachable(p)) {
        is_new = true;
        p->sf = s_status.sf;
        p->bw_hz = s_status.bw_hz;
    }
    if (name && name[0]) {
        strlcpy(p->name, name, sizeof(p->name));
    }
    p->rssi = rssi;
    p->snr_x4 = snr_x4;
    p->last_ms = now_ms();
    s_status.last_rssi = rssi;
    s_status.last_snr_x4 = snr_x4;
    s_status.last_rx_ms = p->last_ms;
    xSemaphoreGive(s_lock);
    return is_new;
}

/* How many recently heard peers have not acknowledged this message yet.
 * Retransmission continues (within the retry limit) until this reaches 0. */
static int missing_acks(const outbox_t *o)
{
    int missing = 0;
    int64_t now = now_ms();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < CHAT_MAX_PEERS; i++) {
        const chat_peer_t *p = &s_peers[i];
        if (!peer_active(p, now)) {
            continue;
        }
        bool acked = false;
        for (int k = 0; k < o->nacked; k++) {
            if (o->acked[k] == p->id) {
                acked = true;
                break;
            }
        }
        missing += acked ? 0 : 1;
    }
    xSemaphoreGive(s_lock);
    return missing;
}

static bool dedup_seen(uint32_t src, uint32_t id)
{
    for (int i = 0; i < DEDUP_SLOTS; i++) {
        if (s_dedup[i].src == src && s_dedup[i].id == id) {
            return true;
        }
    }
    s_dedup[s_dedup_pos].src = src;
    s_dedup[s_dedup_pos].id = id;
    s_dedup_pos = (s_dedup_pos + 1) % DEDUP_SLOTS;
    return false;
}

/* ------------------------------------------------------------------ transmit helpers */

static void radio_failed(const char *why)
{
    ESP_LOGE(TAG, "radio error: %s - will re-initialise", why);
    set_state("error", false);
    s_next_reinit_ms = now_ms() + 1000;
}

/* Listen-before-talk. Returns true if we may transmit now. */
static bool channel_clear(uint8_t *busy_count)
{
    bool busy = false;
    if (sx1262_channel_busy(&busy) != ESP_OK) {
        return true; /* CAD problem: don't block sending */
    }
    if (busy && *busy_count < MAX_CAD_BUSY) {
        (*busy_count)++;
        STAT_INC(cad_busy);
        ESP_LOGI(TAG, "channel busy (CAD), backing off (%u/%d)", *busy_count, MAX_CAD_BUSY);
        sx1262_start_rx();
        return false;
    }
    return true;
}

/* Encode + transmit + return to RX. */
static esp_err_t send_packet(const packet_t *p)
{
    uint8_t buf[PKT_MAX_LEN];
    size_t len = pkt_encode(p, buf, sizeof(buf));
    if (len == 0) {
        ESP_LOGE(TAG, "encode failed (type %u)", p->type);
        sx1262_start_rx();
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t air = sx1262_airtime_ms((uint8_t)len);
    set_state("tx", true);
    led(true, 0);
    int64_t t0 = now_ms();
    esp_err_t err = sx1262_transmit(buf, (uint8_t)len, air * 2 + 500);
    int64_t dt = now_ms() - t0;
    led(false, 0);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "TX %-5s id=%08" PRIX32 " %u B, airtime %" PRIu32 " ms (took %" PRId64 " ms)%s",
                 pkt_type_str(p->type), p->id, (unsigned)len, air, dt,
                 (p->flags & PKT_FLAG_RETX) ? " [retransmission]" :
                 (p->flags & PKT_FLAG_REPLY) ? " [reply]" : "");
        STAT_INC(tx_ok);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.air_ms = air;
        s_status.took_ms = (uint32_t)dt;
        xSemaphoreGive(s_lock);
    } else {
        STAT_INC(tx_fail);
        if (err == ESP_ERR_TIMEOUT) {
            radio_failed("TX did not complete");
            return err;
        }
    }
    if (sx1262_start_rx() != ESP_OK) {
        radio_failed("cannot re-enter RX after TX");
        return ESP_FAIL;
    }
    set_state("rx", true);
    return err;
}

/* ------------------------------------------------------------------ radio settings */

/* Everything that depends on how long packets are on the air */
static void update_timing(void)
{
    s_ack_air_ms = sx1262_airtime_ms(PKT_HDR_LEN + 4 + PKT_CRC_LEN);
    s_ack_jitter_ms = 4 * s_ack_air_ms + 200;
    s_ack_window_ms = s_ack_jitter_ms + 3 * s_ack_air_ms + 600;
    s_cfg_air_ms = sx1262_airtime_ms(PKT_HDR_LEN + PKT_CFG_BODY + PKT_CRC_LEN);
    s_hello_air_ms = sx1262_airtime_ms(PKT_HDR_LEN + PKT_CRC_LEN);
    /* On slow settings a HELLO takes seconds: stretch the interval so that beacons never
     * use more than 1 % of the airtime. */
    s_hello_ms = CONFIG_LORACHAT_HELLO_INTERVAL_S * 1000u;
    if (s_hello_ms) {
        s_hello_ms = max_u32(s_hello_ms, 100 * s_hello_air_ms);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.sf = s_cfg.sf;
    s_status.bw_hz = s_cfg.bw_hz;
    s_status.hello_s = s_hello_ms / 1000;
    s_status.air_ms = s_status.took_ms = 0;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "airtime: ACK %" PRIu32 " ms, max MSG %" PRIu32 " ms; ACK window %" PRIu32 " ms, HELLO every %" PRIu32 " s",
             s_ack_air_ms, sx1262_airtime_ms(PKT_MAX_LEN), s_ack_window_ms, s_hello_ms / 1000);
}

static bool radio_bringup(void)
{
    set_state("init", false);
    esp_err_t err = sx1262_init(&s_cfg, on_dio1, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SX1262 init failed: %s", esp_err_to_name(err));
        set_state("error", false);
        return false;
    }
    if (s_morse) {
        err = morse_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "cannot start Morse mode: %s", esp_err_to_name(err));
            set_state("error", false);
            return false;
        }
        set_state("rx", true);
        return true;
    }
    update_timing();
    /* First HELLO a few seconds after boot or after a radio recovery; always a normal
     * (non-reply) HELLO so every board that does not know us yet answers it. */
    s_hello_due = now_ms() + rand_range(2000, max_u32(6000, 6 * s_hello_air_ms));
    s_hello_reply = false;
    set_state("rx", true);
    ESP_LOGI(TAG, "radio ready - listening");
    return true;
}

/* Put the running radio on another spreading factor / bandwidth. s_cfg always holds what
 * the radio is supposed to run, so an automatic re-initialisation keeps the settings too. */
static bool set_radio(uint8_t sf, uint32_t bw_hz)
{
    memset(s_acks, 0, sizeof(s_acks));  /* meant for boards on the previous settings */
    s_cfg.sf = sf;
    s_cfg.bw_hz = bw_hz;
    if (sx1262_set_modulation(sf, bw_hz) != ESP_OK) {
        ESP_LOGW(TAG, "changing the modulation failed - re-initialising the radio");
        s_next_reinit_ms = now_ms() + REINIT_PERIOD_MS;
        return radio_bringup();
    }
    update_timing();
    set_state("rx", true);
    return true;
}

/* ------------------------------------------------------------------ changing the LoRa settings
 *
 * Boards only hear each other on identical settings, so moving a group has to be all or
 * nothing. The board on which the user picked new settings (the starter) does this:
 *   1. PREPARE, on the old settings: "switch to X in T ms", repeated until every board heard
 *      recently has acknowledged. If one of them does not, nothing is changed.
 *   2. At the agreed moment all boards switch. PROBE, on the new settings: every board has
 *      to acknowledge again, which proves that the new link is good enough for all of them.
 *   3. COMMIT: everyone saves the new settings.
 * If a board does not answer, the starter sends CANCEL and everyone stays on or returns to
 * the old settings. Whoever misses that returns by itself when step 3 does not come in time.
 * Messages and beacons wait while a change is running. */

static void sw_publish(void)
{
    uint32_t missing = 0;
    uint8_t nmissing = 0;
    for (int i = 0; i < s_sw.nexpect; i++) {
        bool acked = false;
        for (int k = 0; k < s_sw.out.nacked; k++) {
            acked |= s_sw.out.acked[k] == s_sw.expect[i];
        }
        if (!acked) {
            missing = s_sw.expect[i];
            nmissing++;
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    chat_cfg_status_t *c = &s_status.cfg;
    c->phase = s_sw.phase == SW_IDLE ? CHAT_CFG_IDLE : s_sw.phase == SW_PREPARE ? CHAT_CFG_ANNOUNCING :
               s_sw.phase == SW_ARMED ? CHAT_CFG_SCHEDULED : CHAT_CFG_VERIFYING;
    c->sf = s_sw.sf;
    c->bw_hz = s_sw.bw_hz;
    c->by = s_sw.src;
    c->deadline_ms = s_sw.at_ms;
    c->expected = s_sw.nexpect;
    c->confirmed = s_sw.nexpect - nmissing;
    c->missing = missing;
    xSemaphoreGive(s_lock);
}

static bool sw_all_confirmed(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool all = s_status.cfg.confirmed == s_status.cfg.expected;
    xSemaphoreGive(s_lock);
    return all;
}

static void sw_finish(chat_cfg_result_t result)
{
    static const char *const text[] = {
        [CHAT_CFG_LOCAL] = "changed on this board only",
        [CHAT_CFG_SYNCED] = "changed together with the boards nearby",
        [CHAT_CFG_NOT_CONFIRMED] = "not changed: not every board confirmed",
        [CHAT_CFG_REVERTED] = "link check failed, back on the previous settings",
        [CHAT_CFG_RADIO_ERROR] = "radio error, back on the previous settings",
    };
    ESP_LOGI(TAG, "LoRa settings: %s; now SF%u, BW %.1f kHz", text[result], s_cfg.sf, s_cfg.bw_hz / 1000.0);
    s_sw.phase = SW_IDLE;
    s_sw.at_ms = 0;
    sw_publish();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.cfg.result = result;
    s_status.cfg.saved = s_sw.saved;
    s_status.cfg.count++;
    xSemaphoreGive(s_lock);
    /* Show up in everyone's device list on the settings we ended up with */
    s_hello_due = now_ms() + rand_range(1000, max_u32(4000, 6 * s_hello_air_ms));
    s_hello_reply = false;
}

static void sw_save(void)
{
    s_sw.saved = settings_save_lora(s_sw.sf, s_sw.bw_hz) == ESP_OK;
}

static void sw_give_up(chat_cfg_result_t result)
{
    set_radio(s_sw.old_sf, s_sw.old_bw_hz);
    sw_finish(result);
}

/* Time the starter allows for collecting everybody's ACK, including retries */
static uint32_t sw_window_ms(void)
{
    return CFG_TRIES * (s_cfg_air_ms + s_ack_window_ms + 400) + 2 * s_ack_air_ms + 1000;
}

static void sw_begin(uint8_t sf, uint32_t bw_hz, bool sync)
{
    memset(&s_sw, 0, sizeof(s_sw));
    s_sw.src = s_node_id;
    s_sw.sf = sf;
    s_sw.bw_hz = bw_hz;
    s_sw.old_sf = s_cfg.sf;
    s_sw.old_bw_hz = s_cfg.bw_hz;
    if (sync) {
        int64_t now = now_ms();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (int i = 0; i < CHAT_MAX_PEERS; i++) {
            if (peer_active(&s_peers[i], now)) {
                s_sw.expect[s_sw.nexpect++] = s_peers[i].id;
            }
        }
        xSemaphoreGive(s_lock);
    }
    if (s_sw.nexpect == 0) {
        if (set_radio(sf, bw_hz)) {
            sw_save();
            sw_finish(CHAT_CFG_LOCAL);
        } else {
            sw_give_up(CHAT_CFG_RADIO_ERROR);
        }
        return;
    }
    s_sw.phase = SW_PREPARE;
    s_sw.id = s_next_msg_id++;
    if (s_next_msg_id == 0) {
        s_next_msg_id = 1;
    }
    ESP_LOGI(TAG, "LoRa settings: asking %u board(s) to switch to SF%u, BW %.1f kHz", s_sw.nexpect, sf, bw_hz / 1000.0);
    sw_publish();
}

/* The agreed moment has come */
static void sw_switch(void)
{
    bool starter = s_sw.phase == SW_PREPARE;
    if (!set_radio(s_sw.sf, s_sw.bw_hz)) {
        sw_give_up(CHAT_CFG_RADIO_ERROR);
        return;
    }
    memset(&s_sw.out, 0, sizeof(s_sw.out));
    int64_t now = now_ms();
    s_sw.at_ms = now + 500 + sw_window_ms();
    if (starter) {
        s_sw.phase = SW_PROBE;
        s_sw.out.due_ms = now + 500;    /* the others may switch a little later than we do */
    } else {
        s_sw.phase = SW_AWAIT;
        s_sw.at_ms += CFG_COMMITS * (s_cfg_air_ms + 4 * s_ack_air_ms + 200) + 5000;
    }
    sw_publish();
}

static bool sw_transmit(uint8_t stage, uint32_t time_ms)
{
    packet_t p = { .type = PKT_TYPE_CFG, .flags = s_sw.out.tries ? PKT_FLAG_RETX : 0, .src = s_node_id, .id = s_sw.id,
                   .cfg_stage = stage, .cfg_sf = s_sw.sf, .cfg_bw_hz = s_sw.bw_hz, .cfg_time_ms = time_ms };
    s_sw.out.tries++;
    s_sw.out.busy = 0;
    return send_packet(&p) == ESP_OK;
}

/* PREPARE or PROBE until everyone has answered, or call the change off.
 * Returns true if it used the radio. */
static bool sw_ask(int64_t now)
{
    outbox_t *o = &s_sw.out;
    if (now < o->due_ms || sw_all_confirmed()) {
        return false;
    }
    if (o->tries >= CFG_TRIES || (s_sw.at_ms && now + s_cfg_air_ms + s_ack_window_ms > s_sw.at_ms)) {
        /* No more tries, or too late for the answers to get back in time */
        bool switched = s_sw.phase == SW_PROBE;
        if (now + s_cfg_air_ms + 100 < s_sw.at_ms) {
            sw_transmit(PKT_CFG_CANCEL, 0);
        }
        if (switched) {
            sw_give_up(CHAT_CFG_REVERTED);
        } else {
            sw_finish(CHAT_CFG_NOT_CONFIRMED);
        }
        return true;
    }
    if (!channel_clear(&o->busy)) {
        o->due_ms = now + rand_range(s_ack_air_ms, 3 * s_ack_air_ms);
        return true;
    }
    now = now_ms();
    bool ok;
    if (s_sw.phase == SW_PREPARE) {
        if (!s_sw.at_ms) {
            s_sw.at_ms = now + sw_window_ms();
        }
        ok = sw_transmit(PKT_CFG_PREPARE, (uint32_t)(s_sw.at_ms - now) - s_cfg_air_ms);
    } else {
        ok = sw_transmit(PKT_CFG_PROBE, 0);
    }
    o->due_ms = now_ms() + (ok ? s_ack_window_ms + rand_range(0, 400) : 1000);
    sw_publish();
    return true;
}

/* Drives a running change and starts requested ones. Returns true if it used the radio. */
static bool sw_service(int64_t now)
{
    outbox_t *o = &s_sw.out;
    switch (s_sw.phase) {
    case SW_IDLE: {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        typeof(s_req) req = s_req;
        s_req.pending = false;
        xSemaphoreGive(s_lock);
        if (req.pending) {
            sw_begin(req.sf, req.bw_hz, req.sync);
        }
        return false;
    }
    case SW_PREPARE:
        if (s_sw.at_ms && now >= s_sw.at_ms) {
            if (sw_all_confirmed()) {
                sw_switch();
            } else {
                sw_finish(CHAT_CFG_NOT_CONFIRMED);
            }
            return false;
        }
        return sw_ask(now);
    case SW_PROBE:
        if (sw_all_confirmed()) {
            sw_save();
            s_sw.phase = SW_COMMIT;
            o->tries = 0;
            o->due_ms = now;
        } else if (now >= s_sw.at_ms) {
            sw_give_up(CHAT_CFG_REVERTED);
            return false;
        } else {
            return sw_ask(now);
        }
        /* fall through */
    case SW_COMMIT:
        if (now < o->due_ms) {
            return false;
        }
        if (o->tries >= CFG_COMMITS) {
            sw_finish(CHAT_CFG_SYNCED);
            return false;
        }
        if (!channel_clear(&o->busy)) {
            o->due_ms = now + rand_range(s_ack_air_ms, 3 * s_ack_air_ms);
        } else {
            sw_transmit(PKT_CFG_COMMIT, 0);
            o->due_ms = now_ms() + s_ack_air_ms + 200;
        }
        return true;
    case SW_ARMED:
        if (now >= s_sw.at_ms) {
            sw_switch();
        }
        return false;
    case SW_AWAIT:
        if (now >= s_sw.at_ms) {
            sw_give_up(CHAT_CFG_REVERTED);
        }
        return false;
    }
    return false;
}

static void sw_commit(void)
{
    sw_save();
    sw_finish(CHAT_CFG_SYNCED);
}

/* A board we are waiting for has answered PREPARE / PROBE */
static void sw_acked(uint32_t from)
{
    outbox_t *o = &s_sw.out;
    for (int k = 0; k < o->nacked; k++) {
        if (o->acked[k] == from) {
            return;
        }
    }
    if (o->nacked < CHAT_MAX_PEERS) {
        o->acked[o->nacked++] = from;
    }
    sw_publish();
}

static void schedule_ack(uint32_t dst, uint32_t msg_id);

/* CFG packet from another board */
static void sw_packet(const packet_t *p)
{
    bool ours = p->src == s_sw.src && p->id == s_sw.id;
    if (!APP_REMOTE_LORA_CFG) {
        ESP_LOGW(TAG, "LoRa settings change from %08" PRIX32 " ignored (disabled in menuconfig)", p->src);
        return;
    }
    switch (p->cfg_stage) {
    case PKT_CFG_PREPARE:
        if (!lora_params_valid(p->cfg_sf, p->cfg_bw_hz)) {
            ESP_LOGW(TAG, "LoRa settings change from %08" PRIX32 " ignored: SF%u / %" PRIu32 " Hz is not supported",
                     p->src, p->cfg_sf, p->cfg_bw_hz);
            return;
        }
        if (s_sw.phase == SW_ARMED && ours) {
            schedule_ack(p->src, p->id);    /* it missed our first ACK */
            return;
        }
        if (s_sw.phase != SW_IDLE &&
            ((s_sw.phase != SW_PREPARE && s_sw.phase != SW_ARMED) || p->src < s_sw.src)) {
            /* Two boards started a change at the same time: the higher node ID wins everywhere */
            ESP_LOGW(TAG, "LoRa settings change from %08" PRIX32 " ignored: one is already running", p->src);
            return;
        }
        memset(&s_sw, 0, sizeof(s_sw));
        s_sw.phase = SW_ARMED;
        s_sw.src = p->src;
        s_sw.id = p->id;
        s_sw.sf = p->cfg_sf;
        s_sw.bw_hz = p->cfg_bw_hz;
        s_sw.old_sf = s_cfg.sf;
        s_sw.old_bw_hz = s_cfg.bw_hz;
        s_sw.at_ms = now_ms() + p->cfg_time_ms;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_req.pending = false;
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "LoRa settings: %08" PRIX32 " switches everyone to SF%u, BW %.1f kHz in %" PRIu32 " ms",
                 p->src, p->cfg_sf, p->cfg_bw_hz / 1000.0, p->cfg_time_ms);
        schedule_ack(p->src, p->id);
        sw_publish();
        break;
    case PKT_CFG_PROBE:
        if (s_sw.phase == SW_AWAIT && ours) {
            schedule_ack(p->src, p->id);
        }
        break;
    case PKT_CFG_COMMIT:
        if (s_sw.phase == SW_AWAIT && ours) {
            sw_commit();
        }
        break;
    case PKT_CFG_CANCEL:
        if (s_sw.phase == SW_AWAIT && ours) {
            sw_give_up(CHAT_CFG_REVERTED);
        } else if (s_sw.phase == SW_ARMED && ours) {
            sw_finish(CHAT_CFG_NOT_CONFIRMED);
        }
        break;
    }
}

/* ------------------------------------------------------------------ receive */

static void schedule_ack(uint32_t dst, uint32_t msg_id)
{
    int slot = -1;
    for (int i = 0; i < ACKJOB_SLOTS; i++) {
        if (s_acks[i].used && s_acks[i].dst == dst && s_acks[i].msg_id == msg_id) {
            return; /* already scheduled */
        }
        if (!s_acks[i].used && slot < 0) {
            slot = i;
        }
    }
    if (slot < 0) {
        int oldest = 0;
        for (int i = 1; i < ACKJOB_SLOTS; i++) {
            if (s_acks[i].due_ms < s_acks[oldest].due_ms) {
                oldest = i;
            }
        }
        slot = oldest;
        ESP_LOGW(TAG, "ACK queue full, dropping oldest");
    }
    s_acks[slot] = (ackjob_t){
        .used = true,
        .dst = dst,
        .msg_id = msg_id,
        .due_ms = now_ms() + rand_range(60, 60 + s_ack_jitter_ms),
    };
}

static void handle_packet(const uint8_t *buf, uint8_t len, int16_t rssi, int8_t snr_x4)
{
    packet_t p;
    pkt_err_t e = pkt_decode(buf, len, &p);
    if (e != PKT_OK) {
        ESP_LOGW(TAG, "RX dropped %u B packet: %s (RSSI %d dBm, SNR %.2f dB)",
                 len, pkt_err_str(e), rssi, snr_x4 / 4.0);
        STAT_INC(rx_invalid);
        return;
    }
    if (p.src == s_node_id) {
        ESP_LOGW(TAG, "RX packet claims our own node ID %08" PRIX32 " - ignored", p.src);
        STAT_INC(rx_invalid);
        return;
    }
    STAT_INC(rx_ok);
    led(true, 40);

    if (s_sw.phase == SW_AWAIT && p.src == s_sw.src && (p.type == PKT_TYPE_MSG || p.type == PKT_TYPE_HELLO)) {
        sw_commit();    /* back to normal traffic on the new settings: we only missed its COMMITs */
    }

    switch (p.type) {
    case PKT_TYPE_MSG: {
        peer_heard(p.src, p.name, rssi, snr_x4);
        if (dedup_seen(p.src, p.id)) {
            ESP_LOGI(TAG, "RX MSG   id=%08" PRIX32 " from %08" PRIX32 " is a duplicate%s - re-ACK only",
                     p.id, p.src, (p.flags & PKT_FLAG_RETX) ? " (retransmission)" : "");
            STAT_INC(rx_dup);
            schedule_ack(p.src, p.id);
            break;
        }
        ESP_LOGI(TAG, "RX MSG   id=%08" PRIX32 " from %08" PRIX32 " \"%s\": \"%s\" (RSSI %d dBm, SNR %.2f dB)",
                 p.id, p.src, p.name, p.text, rssi, snr_x4 / 4.0);
        chat_msg_t m = {
            .src = p.src,
            .msg_id = p.id,
            .rssi = rssi,
            .snr_x4 = snr_x4,
            .outgoing = 0,
            .status = MSG_ST_RECEIVED,
        };
        strlcpy(m.name, p.name, sizeof(m.name));
        strlcpy(m.text, p.text, sizeof(m.text));
        store_add(&m);
        chat_note_location(p.name, p.text);
        led_blink_text(p.text);
        schedule_ack(p.src, p.id);
        break;
    }
    case PKT_TYPE_ACK: {
        peer_heard(p.src, NULL, rssi, snr_x4);
        if (p.ack_dst != s_node_id) {
            ESP_LOGI(TAG, "RX ACK   id=%08" PRIX32 " from %08" PRIX32 " for node %08" PRIX32 " - not ours",
                     p.id, p.src, p.ack_dst);
            break;
        }
        STAT_INC(ack_rx);
        if ((s_sw.phase == SW_PREPARE || s_sw.phase == SW_PROBE) && p.id == s_sw.id) {
            ESP_LOGI(TAG, "RX ACK   from %08" PRIX32 " for the settings change (RSSI %d dBm)", p.src, rssi);
            sw_acked(p.src);
            break;
        }
        int n = store_add_ack(p.id, p.src);
        ESP_LOGI(TAG, "RX ACK   id=%08" PRIX32 " from %08" PRIX32 " (RSSI %d dBm) -> %d device(s) confirmed",
                 p.id, p.src, rssi, n);
        for (int i = 0; i < OUTBOX_SLOTS; i++) {
            outbox_t *o = &s_out[i];
            if (!o->used || o->pkt.id != p.id) {
                continue;
            }
            bool known = false;
            for (int k = 0; k < o->nacked; k++) {
                known |= o->acked[k] == p.src;
            }
            if (!known && o->nacked < CHAT_MAX_PEERS) {
                o->acked[o->nacked++] = p.src;
            }
            if (missing_acks(o) == 0) {
                ESP_LOGI(TAG, "id=%08" PRIX32 " confirmed by all %u known device(s)", o->pkt.id, o->nacked);
                o->used = false; /* everyone has it: stop retransmitting */
            }
        }
        break;
    }
    case PKT_TYPE_HELLO:
        ESP_LOGI(TAG, "RX HELLO from %08" PRIX32 "%s (RSSI %d dBm, SNR %.2f dB)", p.src,
                 (p.flags & PKT_FLAG_REPLY) ? " [reply]" : "", rssi, snr_x4 / 4.0);
        if (peer_heard(p.src, NULL, rssi, snr_x4) && !(p.flags & PKT_FLAG_REPLY) &&
            CONFIG_LORACHAT_HELLO_INTERVAL_S > 0) {
            /* A board just appeared (usually right after its boot): introduce ourselves
             * within a few seconds instead of making it wait a whole HELLO interval.
             * The answer is flagged as a reply and replies are never answered, so this
             * cannot cascade; the random delay spreads the answers of several boards.
             * Until our own first HELLO is out it stays a normal one, so the boards
             * that have not heard of us yet still answer it. */
            int64_t soon = now_ms() + rand_range(1000, max_u32(4000, 6 * s_hello_air_ms));
            if (s_hello_due > soon) {
                s_hello_due = soon;
                s_hello_reply = s_hello_count > 0;
            }
        }
        break;
    case PKT_TYPE_CFG:
        ESP_LOGI(TAG, "RX CFG   id=%08" PRIX32 " from %08" PRIX32 " stage %u: SF%u, BW %.1f kHz (RSSI %d dBm, SNR %.2f dB)",
                 p.id, p.src, p.cfg_stage, p.cfg_sf, p.cfg_bw_hz / 1000.0, rssi, snr_x4 / 4.0);
        peer_heard(p.src, NULL, rssi, snr_x4);
        sw_packet(&p);
        break;
    }
}

static void service_irq(void)
{
    for (int guard = 0; guard < 4 && sx1262_dio1_active(); guard++) {
        uint16_t irq = 0;
        if (sx1262_get_irq(&irq) != ESP_OK) {
            radio_failed("SPI error reading IRQ");
            return;
        }
        sx1262_clear_irq(irq);
        if (irq & SX1262_IRQ_RX_DONE) {
            if (irq & SX1262_IRQ_CRC_ERR) {
                ESP_LOGW(TAG, "RX CRC error (corrupted packet)");
                STAT_INC(rx_crc);
                continue;
            }
            uint8_t buf[256];
            uint8_t len = 0;
            int16_t rssi = 0;
            int8_t snr = 0;
            if (sx1262_read_packet(buf, sizeof(buf), &len, &rssi, &snr) == ESP_OK) {
                handle_packet(buf, len, rssi, snr);
            }
        } else if (irq & SX1262_IRQ_HEADER_ERR) {
            ESP_LOGW(TAG, "RX header error");
            STAT_INC(rx_crc);
        }
    }
}

/* ------------------------------------------------------------------ TX scheduling */

static void accept_requests(int64_t now)
{
    for (int i = 0; i < OUTBOX_SLOTS; i++) {
        if (s_out[i].used) {
            continue;
        }
        tx_req_t req;
        if (xQueueReceive(s_txq, &req, 0) != pdTRUE) {
            return;
        }
        outbox_t *o = &s_out[i];
        memset(o, 0, sizeof(*o));
        o->used = true;
        o->need_tx = true;
        o->seq = req.seq;
        o->due_ms = now;
        o->pkt.type = PKT_TYPE_MSG;
        o->pkt.src = s_node_id;
        o->pkt.id = s_next_msg_id++;
        if (s_next_msg_id == 0) {
            s_next_msg_id = 1;
        }
        strlcpy(o->pkt.name, req.name, sizeof(o->pkt.name));
        strlcpy(o->pkt.text, req.text, sizeof(o->pkt.text));
        store_set_status(o->seq, MSG_ST_SENDING, o->pkt.id, 0);
        ESP_LOGI(TAG, "queued MSG id=%08" PRIX32 " (seq %" PRIu32 "): \"%s\"", o->pkt.id, o->seq, o->pkt.text);
    }
}

static void expire_ack_windows(int64_t now)
{
    for (int i = 0; i < OUTBOX_SLOTS; i++) {
        outbox_t *o = &s_out[i];
        if (!o->used || o->need_tx || now < o->due_ms) {
            continue;
        }
        int missing = missing_acks(o);
        if (o->nacked > 0 && missing == 0) {
            o->used = false; /* all known devices confirmed */
        } else if (o->tries <= CONFIG_LORACHAT_MAX_RETRIES) {
            if (missing > 0) {
                ESP_LOGW(TAG, "id=%08" PRIX32 ": %d known device(s) have not ACKed after try %u - retransmitting",
                         o->pkt.id, missing, o->tries);
            } else {
                ESP_LOGW(TAG, "id=%08" PRIX32 ": no ACK after try %u - retransmitting", o->pkt.id, o->tries);
            }
            o->need_tx = true;
            o->busy = 0;
            o->pkt.flags |= PKT_FLAG_RETX;
            o->due_ms = now + rand_range(0, 400);
            store_set_status(o->seq, o->nacked ? MSG_ST_DELIVERED : MSG_ST_SENDING, 0, o->tries);
        } else {
            if (o->nacked == 0) {
                ESP_LOGW(TAG, "id=%08" PRIX32 ": no ACK after %u tries - giving up", o->pkt.id, o->tries);
                store_set_status(o->seq, MSG_ST_NOACK, 0, o->tries);
            } else {
                ESP_LOGW(TAG, "id=%08" PRIX32 ": confirmed by %u device(s), %d known device(s) never ACKed",
                         o->pkt.id, o->nacked, missing);
            }
            o->used = false;
        }
    }
}

/* Pick and run at most one due transmission. ACKs first, then messages, then beacon.
 * While the LoRa settings are being changed only ACKs go out. */
static void run_tx(int64_t now)
{
    ackjob_t *ack = NULL;
    for (int i = 0; i < ACKJOB_SLOTS; i++) {
        if (s_acks[i].used && now >= s_acks[i].due_ms && (!ack || s_acks[i].due_ms < ack->due_ms)) {
            ack = &s_acks[i];
        }
    }
    if (ack) {
        if ((s_sw.phase == SW_PREPARE || s_sw.phase == SW_ARMED) && s_sw.at_ms && now + s_ack_air_ms >= s_sw.at_ms) {
            ack->used = false;  /* would still be on the air when everybody switches */
            return;
        }
        if (!channel_clear(&ack->busy)) {
            ack->due_ms = now + rand_range(s_ack_air_ms, 3 * s_ack_air_ms);
            return;
        }
        packet_t p = { .type = PKT_TYPE_ACK, .src = s_node_id, .id = ack->msg_id, .ack_dst = ack->dst };
        ack->used = false;
        if (send_packet(&p) == ESP_OK) {
            STAT_INC(ack_tx);
        }
        return;
    }
    if (s_sw.phase != SW_IDLE) {
        return;
    }

    outbox_t *o = NULL;
    for (int i = 0; i < OUTBOX_SLOTS; i++) {
        if (s_out[i].used && s_out[i].need_tx && now >= s_out[i].due_ms && (!o || s_out[i].due_ms < o->due_ms)) {
            o = &s_out[i];
        }
    }
    if (o) {
        if (!channel_clear(&o->busy)) {
            uint32_t air = sx1262_airtime_ms(PKT_MAX_LEN);
            o->due_ms = now + rand_range(200, 200 + air);
            return;
        }
        o->tries++;
        esp_err_t err = send_packet(&o->pkt);
        if (err == ESP_OK) {
            o->need_tx = false;
            o->due_ms = now_ms() + s_ack_window_ms;
            store_set_status(o->seq, o->nacked ? MSG_ST_DELIVERED : MSG_ST_SENT, 0, o->tries);
        } else if (o->tries <= CONFIG_LORACHAT_MAX_RETRIES) {
            o->due_ms = now_ms() + 1000;
        } else {
            store_set_status(o->seq, MSG_ST_FAILED, 0, o->tries);
            o->used = false;
        }
        return;
    }

    if (CONFIG_LORACHAT_HELLO_INTERVAL_S > 0 && now >= s_hello_due) {
        if (!channel_clear(&s_hello_busy)) {
            s_hello_due = now + rand_range(500, max_u32(2000, 3 * s_hello_air_ms));
            return;
        }
        s_hello_busy = 0;
        packet_t p = { .type = PKT_TYPE_HELLO, .flags = s_hello_reply ? PKT_FLAG_REPLY : 0,
                       .src = s_node_id, .id = ++s_hello_count };
        s_hello_reply = false;
        send_packet(&p);
        s_hello_due = now_ms() + rand_range(s_hello_ms - s_hello_ms / 10, s_hello_ms + s_hello_ms / 10);
    }
}

static int64_t next_deadline(int64_t now)
{
    int64_t next = now + 1000;
#define CONSIDER(t) do { if ((t) < next) next = (t); } while (0)
    for (int i = 0; i < ACKJOB_SLOTS; i++) {
        if (s_acks[i].used) CONSIDER(s_acks[i].due_ms);
    }
    if (s_sw.phase == SW_IDLE) {
        for (int i = 0; i < OUTBOX_SLOTS; i++) {
            if (s_out[i].used) CONSIDER(s_out[i].due_ms);
        }
        if (CONFIG_LORACHAT_HELLO_INTERVAL_S > 0) CONSIDER(s_hello_due);
    } else {
        /* messages and beacons are on hold: their (possibly past) due times don't count */
        if (s_sw.at_ms) CONSIDER(s_sw.at_ms);
        if (s_sw.phase == SW_COMMIT ||
            ((s_sw.phase == SW_PREPARE || s_sw.phase == SW_PROBE) && !sw_all_confirmed())) {
            CONSIDER(s_sw.out.due_ms);
        }
    }
    if (s_led_off_ms) CONSIDER(s_led_off_ms);
    CONSIDER(s_next_health_ms);
#undef CONSIDER
    return next;
}

/* ------------------------------------------------------------------ radio task */

static void fail_pending(void)
{
    tx_req_t req;
    while (xQueueReceive(s_txq, &req, 0) == pdTRUE) {
        store_set_status(req.seq, MSG_ST_FAILED, 0, 0);
    }
    for (int i = 0; i < OUTBOX_SLOTS; i++) {
        if (s_out[i].used && s_out[i].need_tx) {
            store_set_status(s_out[i].seq, MSG_ST_FAILED, 0, s_out[i].tries);
            s_out[i].used = false;
        }
    }
}

/* Everything that was on its way over LoRa ends here */
static void drop_lora_work(void)
{
    for (int i = 0; i < OUTBOX_SLOTS; i++) {
        if (s_out[i].used && (s_out[i].tries == 0 || s_out[i].nacked == 0)) {
            store_set_status(s_out[i].seq, s_out[i].tries ? MSG_ST_NOACK : MSG_ST_FAILED, 0, s_out[i].tries);
        }
        s_out[i].used = false;
    }
    fail_pending();
    memset(s_acks, 0, sizeof(s_acks));
}

/* Switch between LoRa and Morse if the web page or the button asked for it */
static void mode_service(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool go = s_req.mode_pending && s_sw.phase == SW_IDLE && !s_req.pending;
    bool morse = s_req.morse;
    if (go) {
        s_req.mode_pending = false;
        s_status.mode_changing = false;
        s_status.morse = morse;
    }
    xSemaphoreGive(s_lock);
    if (!go || morse == s_morse) {
        return;
    }
    ESP_LOGI(TAG, "switching to %s", morse ? "Morse" : "LoRa");
    led_blink_stop();
    if (morse) {
        drop_lora_work();
    } else {
        morse_stop();
    }
    s_morse = morse;
    settings_save_mode(morse);
    s_next_reinit_ms = now_ms() + REINIT_PERIOD_MS;
    radio_bringup();
}

static void radio_start(void)
{
    radio_bringup();
    s_next_reinit_ms = now_ms() + REINIT_PERIOD_MS;
    s_next_health_ms = now_ms() + HEALTH_PERIOD_MS;
}

/* One iteration of the radio task. Returns how long (ms) it may sleep before the next one;
 * the DIO1 interrupt or chat_send() wake it earlier. */
static uint32_t radio_poll(void)
{
    int64_t now = now_ms();
    if (s_led_off_ms && now >= s_led_off_ms) {
        led(false, 0);
    }
    mode_service();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = s_status.radio_ok;
    xSemaphoreGive(s_lock);
    if (!ok) {
        fail_pending();
        if (s_sw.phase == SW_IDLE) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_req.pending) {        /* the radio went down after chat_set_lora() accepted it */
                s_req.pending = false;
                s_status.cfg.phase = CHAT_CFG_IDLE;
                s_status.cfg.result = CHAT_CFG_RADIO_ERROR;
                s_status.cfg.saved = false;
                s_status.cfg.count++;
            }
            xSemaphoreGive(s_lock);
        }
        if (now >= s_next_reinit_ms) {
            s_next_reinit_ms = now + REINIT_PERIOD_MS;
            ESP_LOGW(TAG, "trying to re-initialise the radio...");
            if (radio_bringup()) {
                return 0;
            }
        }
        return 1000;
    }

    if (s_morse) {
        esp_err_t err = morse_poll();
        if (err != ESP_OK) {
            radio_failed("Morse mode");
        }
        return 1;
    }

    service_irq();
    if (!sw_service(now_ms())) {
        if (s_sw.phase == SW_IDLE) {
            accept_requests(now);
            expire_ack_windows(now);
        }
        run_tx(now_ms());
    }

    if (now >= s_next_health_ms) {
        s_next_health_ms = now + HEALTH_PERIOD_MS;
        bool was_rx = true;
        if (sx1262_ensure_rx(&was_rx) != ESP_OK) {
            radio_failed("health check failed");
        }
    }

    int pending = 0;
    for (int i = 0; i < OUTBOX_SLOTS; i++) {
        pending += (s_out[i].used && s_out[i].need_tx) ? 1 : 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.queued = pending;
    xSemaphoreGive(s_lock);

    if (sx1262_dio1_active()) {
        return 1; /* IRQ still asserted (no new edge will come): look again in 1 ms */
    }
    now = now_ms();
    int64_t wait = next_deadline(now) - now;
    return wait > 0 ? (uint32_t)wait : 0;
}

static void radio_task(void *arg)
{
    radio_start();
    for (;;) {
        uint32_t wait = radio_poll();
        if (wait) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait));
        }
    }
}

#ifdef CHAT_HOST_SIM
/* Host-simulation hooks: drive the radio task without FreeRTOS threads. */
void chat_sim_start(void) { radio_start(); }
uint32_t chat_sim_poll(void) { return radio_poll(); }
#endif

/* ------------------------------------------------------------------ public API */

void chat_init(uint32_t node_id)
{
    s_node_id = node_id;
    s_next_msg_id = esp_random();
    if (s_next_msg_id == 0) {
        s_next_msg_id = 1;
    }
    s_lock = xSemaphoreCreateMutex();
    s_txq = xQueueCreate(TXQ_LEN, sizeof(tx_req_t));
    configASSERT(s_lock && s_txq);

    s_cfg = (sx1262_config_t){
        .pin_nss = BOARD_LORA_NSS,
        .pin_sck = BOARD_LORA_SCK,
        .pin_mosi = BOARD_LORA_MOSI,
        .pin_miso = BOARD_LORA_MISO,
        .pin_rst = BOARD_LORA_RST,
        .pin_busy = BOARD_LORA_BUSY,
        .pin_dio1 = BOARD_LORA_DIO1,
        .tcxo_1v8 = BOARD_LORA_TCXO_1V8,
        .dio2_rf_switch = BOARD_LORA_DIO2_RFSW,
        .freq_hz = (uint32_t)CONFIG_LORACHAT_FREQ_KHZ * 1000u,
        .power_dbm = CONFIG_LORACHAT_TX_POWER_DBM,
        .sf = CONFIG_LORACHAT_LORA_SF,
        .bw_hz = CONFIG_LORACHAT_LORA_BW_HZ,
        .cr = CONFIG_LORACHAT_LORA_CR,
        .sync_word = CONFIG_LORACHAT_SYNC_WORD,
    };
    /* Settings applied on the web page win over the menuconfig defaults */
    if (settings_load_lora(&s_cfg.sf, &s_cfg.bw_hz)) {
        ESP_LOGI(TAG, "saved LoRa settings: SF%u, BW %.1f kHz", s_cfg.sf, s_cfg.bw_hz / 1000.0);
    } else {
        ESP_LOGI(TAG, "no saved LoRa settings, using the defaults: SF%u, BW %.1f kHz", s_cfg.sf, s_cfg.bw_hz / 1000.0);
    }
    s_morse = settings_load_mode();
    s_status = (chat_status_t){
        .morse = s_morse,
        .radio_state = "init",
        .freq_hz = s_cfg.freq_hz,
        .bw_hz = s_cfg.bw_hz,
        .sf = s_cfg.sf,
        .cr = s_cfg.cr,
        .power_dbm = s_cfg.power_dbm,
    };

    led_init();
    morse_init(node_id);

    /* Core 1: keep the radio away from the Wi-Fi stack on core 0 */
    xTaskCreatePinnedToCore(radio_task, "radio", 8192, NULL, 6, &s_task, 1);
}

esp_err_t chat_send(const char *name, const char *text, uint32_t *seq_out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = s_status.radio_ok && !s_status.morse;
    xSemaphoreGive(s_lock);
    if (!ok) {
        return ESP_ERR_INVALID_STATE;
    }

    chat_msg_t m = { .src = s_node_id, .outgoing = 1, .status = MSG_ST_QUEUED };
    strlcpy(m.name, name, sizeof(m.name));
    strlcpy(m.text, text, sizeof(m.text));

    tx_req_t req;
    strlcpy(req.name, name, sizeof(req.name));
    strlcpy(req.text, text, sizeof(req.text));

    if (uxQueueSpacesAvailable(s_txq) == 0) {
        return ESP_ERR_NO_MEM;
    }
    req.seq = store_add(&m);
    if (xQueueSend(s_txq, &req, 0) != pdTRUE) {
        store_set_status(req.seq, MSG_ST_FAILED, 0, 0);
        return ESP_ERR_NO_MEM;
    }
    xTaskNotifyGive(s_task);
    if (seq_out) {
        *seq_out = req.seq;
    }
    return ESP_OK;
}

esp_err_t chat_set_lora(uint32_t sf, uint32_t bw_hz, bool sync)
{
    if (!lora_params_valid(sf, bw_hz)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_OK;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_status.radio_ok || s_status.morse) {
        err = ESP_ERR_INVALID_STATE;
    } else if (s_req.mode_pending) {
        err = ESP_ERR_NOT_FINISHED;
    } else if (s_status.cfg.phase != CHAT_CFG_IDLE) {
        err = ESP_ERR_NOT_FINISHED;
    } else {
        s_req.pending = true;
        s_req.sync = sync;
        s_req.sf = (uint8_t)sf;
        s_req.bw_hz = bw_hz;
        /* Busy from now on, before the radio task has picked it up */
        s_status.cfg = (chat_cfg_status_t){
            .phase = CHAT_CFG_ANNOUNCING, .sf = (uint8_t)sf, .bw_hz = bw_hz, .by = s_node_id,
            .result = s_status.cfg.result, .count = s_status.cfg.count,
        };
    }
    xSemaphoreGive(s_lock);
    if (err == ESP_OK) {
        xTaskNotifyGive(s_task);
    }
    return err;
}

esp_err_t chat_set_mode(bool morse)
{
    esp_err_t err = ESP_OK;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_status.cfg.phase != CHAT_CFG_IDLE) {
        err = ESP_ERR_NOT_FINISHED;
    } else {
        s_req.mode_pending = true;
        s_req.morse = morse;
        s_status.mode_changing = true;
    }
    xSemaphoreGive(s_lock);
    if (err == ESP_OK) {
        if (!morse) {
            morse_command(MORSE_CMD_STOP, 0);   /* don't wait for the end of a transmission */
        }
        xTaskNotifyGive(s_task);
    }
    return err;
}

void chat_note_location(const char *name, const char *text)
{
    chat_location_t l = { .at_ms = now_ms() };
    if (!location_find(text, l.lat, l.lon)) {
        return;
    }
    strlcpy(l.name, name && name[0] ? name : "?", sizeof(l.name));
    ESP_LOGI(TAG, "%s is at %s, %s", l.name, l.lat, l.lon);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.loc = l;
    xSemaphoreGive(s_lock);
}

void chat_get_status(chat_status_t *st)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *st = s_status;
    xSemaphoreGive(s_lock);
    st->queued += (int)uxQueueMessagesWaiting(s_txq);
}

int chat_get_peers(chat_peer_t *out, int max, int64_t max_age_ms)
{
    int n = 0;
    int64_t now = now_ms();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < CHAT_MAX_PEERS && n < max; i++) {
        if (peer_reachable(&s_peers[i]) && now - s_peers[i].last_ms <= max_age_ms) {
            out[n] = s_peers[i];
            out[n++].active = peer_active(&s_peers[i], now);
        }
    }
    xSemaphoreGive(s_lock);
    return n;
}
