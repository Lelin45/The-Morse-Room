/*
 * Morse mode. Two tasks:
 *  - the radio task calls morse_poll() every millisecond. It reads the signal strength, feeds
 *    the detector and does all transmitting. It never waits for the decoder.
 *  - the decoder task turns recorded beeps into text, while the radio task keeps recording.
 */
#include <inttypes.h>
#include <math.h>
#include <string.h>
#include "morse.h"
#include "chat.h"
#include "led.h"
#include "morse_rx.h"
#include "msg_store.h"
#include "settings.h"
#include "sx1262.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "morse";

#define RING_BINS       (MORSE_REC_BINS + 400)      /* 4 s spare for the decoder to read it out */
#define SETTLE_MS       8                           /* receiver start until readings are valid */
#define TONE_MS         60000
#define TUNE_MS         45000
#define TUNE_STEP_HZ    500
#define TUNE_STEPS      33                          /* +/- 8 kHz */
#define SCAN_MS         1500                        /* per channel */
#define HEALTH_MS       5000
#define HOLD_MS         5000                        /* sending waits this long for a signal to turn out to be Morse */

typedef struct {
    uint32_t seq;
    char text[MORSE_TEXT_MAX + 1];
} tx_t;

typedef struct {
    morse_cmd_t cmd;
    int value;
} cmd_t;

typedef struct {
    uint32_t start, bins;
    float noise, sigma;
} job_t;

static uint32_t s_node_id;
static QueueHandle_t s_txq, s_cmdq, s_jobs;
static SemaphoreHandle_t s_lock;                    /* protects s_st and s_live */
static morse_status_t s_st;
static struct { job_t job; bool on, morse, sure; } s_live;  /* what is coming in right now; morse: reads like a message */
static volatile bool s_abort;

/* Written by the radio task only. The decoder reads bins that are already complete. */
static int16_t s_ring[RING_BINS];
static uint32_t s_bins;
static morse_det_t s_det;
static morse_settings_t s_cfg;
static float s_mw[256];
static float s_acc;
static int s_cnt;
static int64_t s_bin_end_us, s_next_health_us;
static bool s_active;

#define LOCKED(code) do { xSemaphoreTake(s_lock, portMAX_DELAY); code; xSemaphoreGive(s_lock); } while (0)

uint32_t morse_channel_hz(int channel)
{
    return (uint32_t)CONFIG_LORACHAT_FREQ_KHZ * 1000u + (channel - MORSE_CHANNELS / 2) * 100000;
}

static uint32_t rx_hz(void)
{
    return morse_channel_hz(s_cfg.channel) + s_cfg.offset_hz;
}

static void set_state(morse_state_t state, uint32_t left_ms)
{
    LOCKED(s_st.state = state; s_st.left_ms = left_ms);
}

static void save(void)
{
    settings_save_morse(&s_cfg);
    LOCKED(s_st.channel = s_cfg.channel; s_st.width = s_cfg.width; s_st.offset_hz = s_cfg.offset_hz;
           s_st.freq_hz = morse_channel_hz(s_cfg.channel));
}

static void sleep_until(int64_t t)
{
    for (;;) {
        int64_t left = t - esp_timer_get_time();
        if (left <= 0) {
            return;
        }
        if (left > 1200) {
            vTaskDelay(pdMS_TO_TICKS((left - 200) / 1000));
        } else {
            esp_rom_delay_us((uint32_t)left);
        }
    }
}

/* ------------------------------------------------------------------ receiving */

static esp_err_t listen(bool forget_noise)
{
    esp_err_t err = sx1262_rssi_start(rx_hz(), s_cfg.width);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    if (forget_noise) {
        morse_det_init(&s_det);
        s_det.n = s_bins;
    } else {
        morse_det_resume(&s_det);
    }
    s_acc = 0;
    s_cnt = 0;
    s_bin_end_us = esp_timer_get_time() + MORSE_BIN_MS * 1000;
    LOCKED(s_live.on = false; s_st.live[0] = '\0');
    led_set(false);
    return ESP_OK;
}

static void publish_rx(void)
{
    static const morse_state_t map[] = {
        [MORSE_DET_LEARNING] = MORSE_ST_LEARNING, [MORSE_DET_IDLE] = MORSE_ST_LISTENING,
        [MORSE_DET_MESSAGE] = MORSE_ST_HEARING, [MORSE_DET_PAUSE] = MORSE_ST_CHECKING,
        [MORSE_DET_STEADY] = MORSE_ST_STEADY,
    };
    static bool first_done, learning;
    if (learning && s_det.state != MORSE_DET_LEARNING) {
        ESP_LOGI(TAG, "noise %.1f dBm, spread %.2f dB", s_det.noise, s_det.sigma);
    }
    learning = s_det.state == MORSE_DET_LEARNING;
    morse_state_t state = map[s_det.state];
    if (s_det.state == MORSE_DET_PAUSE) {
        first_done = true;
    } else if (s_det.state != MORSE_DET_MESSAGE) {
        first_done = false;
    } else if (first_done) {
        state = MORSE_ST_CHECKING;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (state == MORSE_ST_HEARING && s_st.state != MORSE_ST_HEARING) {
        s_st.live[0] = '\0';
        s_live.morse = s_live.sure = false;
    }
    s_st.state = state;
    s_st.left_ms = 0;
    s_st.noise = s_det.noise;
    s_st.level = s_det.level;
    s_st.peak = fmaxf(s_st.peak, s_det.level);
    s_live.on = state == MORSE_ST_HEARING;
    if (s_live.on) {
        s_live.job = (job_t){ s_det.start, s_bins - s_det.start, s_det.noise, s_det.sigma };
    }
    xSemaphoreGive(s_lock);
}

static void push_bin(float mw)
{
    int16_t v = (int16_t)lrintf(1000.0f * log10f(mw));
    s_ring[s_bins % RING_BINS] = v;
    s_bins++;
    if (morse_det_push(&s_det, v)) {
        job_t j = { s_det.start, s_det.end - s_det.start, s_det.noise, s_det.sigma };
        LOCKED(s_live.on = false);
        if (xQueueSend(s_jobs, &j, 0) != pdTRUE) {
            ESP_LOGW(TAG, "decoder is busy, message lost");
        }
    }
    led_set(s_det.key);
    if (s_bins % MORSE_UNIT_BINS == 0) {
        publish_rx();
    }
}

static esp_err_t sample(void)
{
    uint8_t raw;
    esp_err_t err = sx1262_rssi_read(&raw);
    if (err != ESP_OK) {
        return err;
    }
    int64_t now = esp_timer_get_time();
    if (now >= s_bin_end_us && s_cnt) {
        float mw = s_acc / s_cnt;
        int missed = 0;
        do {        /* normally once; fills up if this task was held up, so the timing stays right */
            push_bin(mw);
            s_bin_end_us += MORSE_BIN_MS * 1000;
        } while (now >= s_bin_end_us && ++missed < 50);
        if (now >= s_bin_end_us) {
            s_bin_end_us = now + MORSE_BIN_MS * 1000;
        }
        s_acc = 0;
        s_cnt = 0;
    }
    s_acc += s_mw[raw];
    s_cnt++;
    return ESP_OK;
}

/* Average strength in dBm over ms milliseconds, and the strongest unit in *max */
static esp_err_t measure(uint32_t ms, float *avg, float *max)
{
    float all = 0, unit = 0;
    int n = 0;
    *max = -200;
    for (uint32_t i = 0; i < ms; i++) {
        uint8_t raw;
        esp_err_t err = sx1262_rssi_read(&raw);
        if (err != ESP_OK) {
            return err;
        }
        all += s_mw[raw];
        unit += s_mw[raw];
        if (++n % MORSE_UNIT_MS == 0) {
            *max = fmaxf(*max, 10 * log10f(unit / MORSE_UNIT_MS));
            unit = 0;
        }
        vTaskDelay(1);
    }
    *avg = 10 * log10f(all / n);
    *max = fmaxf(*max, *avg);
    return ESP_OK;
}

/* ------------------------------------------------------------------ decoder task */

static void decode_task(void *arg)
{
    static morse_result_t r;
    for (;;) {
        job_t j;
        if (xQueueReceive(s_jobs, &j, pdMS_TO_TICKS(600)) != pdTRUE) {
            bool on;
            LOCKED(on = s_live.on; j = s_live.job);
            if (on) {
                bool ok = morse_decode(s_ring, RING_BINS, j.start, j.bins, j.noise, j.sigma, true, &r);
                bool sure = ok && r.evidence >= 80 && r.unsure * 4 <= r.letters;
                LOCKED(if (s_live.on) {
                    s_live.sure |= sure;            /* stays like this until the message ends */
                    s_live.morse = ok || s_live.sure;
                    if (ok) {
                        strlcpy(s_st.live, r.text, sizeof(s_st.live));
                    }
                });
            }
            continue;
        }
        int64_t t0 = esp_timer_get_time();
        bool ok = morse_decode(s_ring, RING_BINS, j.start, j.bins, j.noise, j.sigma, false, &r);
        int ms = (int)((esp_timer_get_time() - t0) / 1000);
        ESP_LOGI(TAG, "RX %s \"%s\": %d letter(s), %d unsure, %d cop%s%s, %.1f dBm, %.1f dB above noise, "
                 "evidence %.0f (%.1f s recorded, decoded in %d ms)", ok ? "message" : "rejected", r.text, r.letters,
                 r.unsure, r.copies, r.copies == 1 ? "y" : "ies", r.match ? " that match" : "", r.level, r.snr, r.evidence,
                 j.bins * MORSE_BIN_MS / 1000.0f, ms);
        LOCKED(if (ok) s_st.heard++; else s_st.rejected++; s_st.live[0] = '\0');
        if (!ok) {
            continue;
        }
        chat_msg_t m = {
            .status = MSG_ST_RECEIVED,
            .kind = r.copies < 2 ? MSG_KIND_MORSE_ONCE : r.match ? MSG_KIND_MORSE_MATCH : MSG_KIND_MORSE_TWICE,
            .rssi = (int16_t)lrintf(r.level),
            .snr_x4 = (int8_t)fminf(r.snr * 4, 127),
        };
        strlcpy(m.name, "Morse", sizeof(m.name));
        strlcpy(m.text, r.text, sizeof(m.text));
        store_add(&m);
        if (r.match && !r.unsure) {         /* a wrong digit would send people to the wrong place */
            chat_note_location(m.name, m.text);
        }
    }
}

/* ------------------------------------------------------------------ transmitting */

static esp_err_t send_text(const tx_t *t)
{
    static morse_pattern_t p;
    morse_encode(t->text, MORSE_UNITS_MAX, &p);
    int period = p.units + MORSE_COPY_GAP, total = period + p.units;
    ESP_LOGI(TAG, "TX \"%s\" twice, %.1f s", t->text, total * MORSE_UNIT_MS / 1000.0f);
    store_set_status(t->seq, MSG_ST_SENDING, 0, 1);
    LOCKED(strlcpy(s_st.sending, t->text, sizeof(s_st.sending)));

    esp_err_t err = sx1262_carrier_prepare(morse_channel_hz(s_cfg.channel));
    int64_t t0 = esp_timer_get_time() + 20000;
    bool on = false;
    for (int u = 0; err == ESP_OK && u <= total && !s_abort; u++) {
        sleep_until(t0 + (int64_t)u * MORSE_UNIT_MS * 1000);        /* exact: errors do not add up */
        bool want = u < total && morse_pattern_on(&p, u % period);
        if (want != on) {
            err = sx1262_carrier(want);
            led_set(want);
            on = want;
            if (want && u == 0 && err == ESP_OK) {
                bool rx, tx;
                esp_rom_delay_us(2000);
                err = sx1262_get_mode(&rx, &tx);
                if (err == ESP_OK && !tx) {
                    ESP_LOGW(TAG, "the radio does not report that it is transmitting");
                }
            }
        }
        set_state(MORSE_ST_SENDING, (total - u) * MORSE_UNIT_MS);
    }
    sx1262_carrier(false);
    led_set(false);
    store_set_status(t->seq, err != ESP_OK ? MSG_ST_FAILED : s_abort ? MSG_ST_STOPPED : MSG_ST_SENT, 0, 1);
    LOCKED(s_st.sending[0] = '\0'; if (err == ESP_OK && !s_abort) s_st.sent++);
    return err;
}

static esp_err_t send_tone(void)
{
    ESP_LOGI(TAG, "TX steady beep, %d s", TONE_MS / 1000);
    esp_err_t err = sx1262_carrier_prepare(morse_channel_hz(s_cfg.channel));
    if (err == ESP_OK) {
        err = sx1262_carrier(true);
    }
    led_set(true);
    for (int left = TONE_MS; err == ESP_OK && left > 0 && !s_abort; left -= 100) {
        set_state(MORSE_ST_TONE, left);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    sx1262_carrier(false);
    led_set(false);
    return err;
}

/* ------------------------------------------------------------------ tuning and noise check */

/* The two radios' idea of 866 MHz differs by up to a few kHz. While the other board sends its
 * steady beep, step through the neighbourhood with the narrow filter and find the middle of
 * the range in which it is heard. */
static esp_err_t tune(void)
{
    static float best[TUNE_STEPS], sorted[TUNE_STEPS];
    for (int i = 0; i < TUNE_STEPS; i++) {
        best[i] = -200;
    }
    esp_err_t err = sx1262_rssi_start(morse_channel_hz(s_cfg.channel), SX1262_WIDTH_4K8);
    int64_t end = esp_timer_get_time() + TUNE_MS * 1000LL;
    int more = -1;                  /* sweeps still to do after the signal was found */
    bool ok = false;
    while (err == ESP_OK && !s_abort && more != 0) {
        int64_t left = (end - esp_timer_get_time()) / 1000;
        if (left <= 0) {
            break;
        }
        set_state(MORSE_ST_TUNING, (uint32_t)left);
        float top = -200;
        for (int i = 0; i < TUNE_STEPS && err == ESP_OK && !s_abort; i++) {
            int off = (i - TUNE_STEPS / 2) * TUNE_STEP_HZ;
            float avg, max;
            err = sx1262_rssi_retune(morse_channel_hz(s_cfg.channel) + off);
            vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
            if (err == ESP_OK) {
                err = measure(16, &avg, &max);
            }
            if (err == ESP_OK) {
                if (more < 0) {
                    best[i] = avg;                      /* still searching: this sweep only */
                } else {
                    best[i] = fmaxf(best[i], avg);
                }
                top = fmaxf(top, best[i]);
            }
        }
        /* Found if part of the range is clearly stronger than the weaker half */
        memcpy(sorted, best, sizeof(sorted));
        for (int i = 1; i < TUNE_STEPS; i++) {
            float v = sorted[i];
            int k = i;
            for (; k > 0 && sorted[k - 1] > v; k--) {
                sorted[k] = sorted[k - 1];
            }
            sorted[k] = v;
        }
        ok = top - sorted[TUNE_STEPS / 4] > 8;
        LOCKED(s_st.level = top; s_st.peak = top);
        more = !ok ? -1 : more < 0 ? 4 : more - 1;
    }
    if (err != ESP_OK || s_abort) {
        return err;
    }
    if (ok) {
        int top = 0, lo, hi;
        for (int i = 1; i < TUNE_STEPS; i++) {
            top = best[i] > best[top] ? i : top;
        }
        for (lo = top; lo > 0 && best[lo - 1] > best[top] - 6; lo--) { }
        for (hi = top; hi < TUNE_STEPS - 1 && best[hi + 1] > best[top] - 6; hi++) { }
        s_cfg.offset_hz = (int16_t)((lo + hi - 2 * (TUNE_STEPS / 2)) * TUNE_STEP_HZ / 2);
        ESP_LOGI(TAG, "found the steady beep at %+d Hz, %.1f dBm (heard from %+d to %+d Hz)", s_cfg.offset_hz, best[top],
                 (lo - TUNE_STEPS / 2) * TUNE_STEP_HZ, (hi - TUNE_STEPS / 2) * TUNE_STEP_HZ);
        save();
    } else {
        ESP_LOGW(TAG, "no steady beep found");
    }
    LOCKED(s_st.tune_ok = ok; s_st.tune_count++);
    return ESP_OK;
}

static esp_err_t scan(void)
{
    esp_err_t err = ESP_OK;
    for (int c = 0; c < MORSE_CHANNELS && err == ESP_OK && !s_abort; c++) {
        set_state(MORSE_ST_SCANNING, (MORSE_CHANNELS - c) * SCAN_MS);
        float avg = 0, max = 0;
        err = sx1262_rssi_start(morse_channel_hz(c) + s_cfg.offset_hz, s_cfg.width);
        vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
        if (err == ESP_OK) {
            err = measure(SCAN_MS, &avg, &max);
        }
        ESP_LOGI(TAG, "channel %d, %.3f MHz: noise %.1f dBm, strongest %.1f dBm", c + 1, morse_channel_hz(c) / 1e6, avg, max);
        LOCKED(s_st.scan[c].freq_hz = morse_channel_hz(c); s_st.scan[c].avg = avg; s_st.scan[c].max = max;
               s_st.scan_valid = c == MORSE_CHANNELS - 1);
    }
    return err;
}

/* ------------------------------------------------------------------ radio task */

static void drop_queue(void)
{
    tx_t t;
    while (xQueueReceive(s_txq, &t, 0) == pdTRUE) {
        store_set_status(t.seq, MSG_ST_STOPPED, 0, 0);
    }
}

void morse_init(uint32_t node_id)
{
    s_node_id = node_id;
    s_lock = xSemaphoreCreateMutex();
    s_txq = xQueueCreate(4, sizeof(tx_t));
    s_cmdq = xQueueCreate(4, sizeof(cmd_t));
    s_jobs = xQueueCreate(2, sizeof(job_t));
    configASSERT(s_lock && s_txq && s_cmdq && s_jobs);
    for (int i = 0; i < 256; i++) {
        s_mw[i] = powf(10, -i / 20.0f);
    }
    if (!settings_load_morse(&s_cfg)) {
        s_cfg = (morse_settings_t){ .channel = MORSE_CHANNELS / 2, .width = SX1262_WIDTH_9K7 };
    }
    s_st = (morse_status_t){ .channel = s_cfg.channel, .width = s_cfg.width, .offset_hz = s_cfg.offset_hz,
                             .freq_hz = morse_channel_hz(s_cfg.channel), .noise = -125, .level = -125, .peak = -200 };
    xTaskCreatePinnedToCore(decode_task, "morse", 6144, NULL, 2, NULL, 0);
}

esp_err_t morse_start(void)
{
    if (!s_active) {
        xQueueReset(s_cmdq);
        s_abort = false;
        s_active = true;
        ESP_LOGI(TAG, "Morse mode: channel %d, %.3f MHz, receive offset %+d Hz, dot %d ms", s_cfg.channel + 1,
                 morse_channel_hz(s_cfg.channel) / 1e6, s_cfg.offset_hz, MORSE_UNIT_MS);
    }
    s_next_health_us = esp_timer_get_time() + HEALTH_MS * 1000;
    esp_err_t err = listen(true);
    if (err == ESP_OK) {
        set_state(MORSE_ST_LEARNING, 0);
    }
    return err;
}

void morse_stop(void)
{
    s_active = false;
    drop_queue();
    LOCKED(s_live.on = false; s_st.state = MORSE_ST_OFF; s_st.left_ms = 0; s_st.live[0] = '\0');
    led_set(false);
}

/* Listen before sending: only one board can be on the air. Interference must not hold a message
 * back, so after a few seconds only something that reads like Morse does. */
static bool may_send(void)
{
    if (s_det.state == MORSE_DET_IDLE || s_det.state == MORSE_DET_STEADY) {
        return true;
    }
    if (s_det.state == MORSE_DET_LEARNING || (s_bins - s_det.start) * MORSE_BIN_MS < HOLD_MS ||
        uxQueueMessagesWaiting(s_txq) == 0) {
        return false;
    }
    bool morse;
    LOCKED(morse = s_live.morse);
    return !morse;
}

esp_err_t morse_poll(void)
{
    cmd_t c;
    if (xQueueReceive(s_cmdq, &c, 0) == pdTRUE) {
        esp_err_t err = ESP_OK;
        bool forget = true;
        s_abort = false;
        switch (c.cmd) {
        case MORSE_CMD_STOP:
            drop_queue();
            return ESP_OK;
        case MORSE_CMD_CHANNEL:
            s_cfg.channel = (uint8_t)c.value;
            save();
            break;
        case MORSE_CMD_WIDTH:
            s_cfg.width = (uint8_t)c.value;
            save();
            break;
        case MORSE_CMD_UNTUNE:
            s_cfg.offset_hz = 0;
            save();
            break;
        case MORSE_CMD_TONE:
            err = send_tone();
            forget = false;
            break;
        case MORSE_CMD_TUNE:
            err = tune();
            forget = false;
            break;
        case MORSE_CMD_SCAN:
            err = scan();
            forget = false;
            break;
        }
        s_next_health_us = esp_timer_get_time() + HEALTH_MS * 1000;
        return err == ESP_OK ? listen(forget) : err;
    }

    tx_t t;
    if (may_send() && xQueueReceive(s_txq, &t, 0) == pdTRUE) {
        s_abort = false;
        esp_err_t err = send_text(&t);
        s_next_health_us = esp_timer_get_time() + HEALTH_MS * 1000;
        return err == ESP_OK ? listen(false) : err;
    }

    if (esp_timer_get_time() > s_next_health_us) {
        s_next_health_us += HEALTH_MS * 1000;
        bool rx, tx;
        esp_err_t err = sx1262_get_mode(&rx, &tx);
        if (err != ESP_OK) {
            return err;
        }
        if (!rx) {
            ESP_LOGW(TAG, "radio stopped listening - restarting it");
            return listen(false);
        }
    }
    return sample();
}

/* ------------------------------------------------------------------ any task */

void morse_get_status(morse_status_t *st, bool reset_peak)
{
    LOCKED(*st = s_st; if (reset_peak) s_st.peak = s_st.level);
    st->queued = (int)uxQueueMessagesWaiting(s_txq);
}

esp_err_t morse_command(morse_cmd_t cmd, int value)
{
    if ((cmd == MORSE_CMD_CHANNEL && (value < 0 || value >= MORSE_CHANNELS)) ||
        (cmd == MORSE_CMD_WIDTH && (value < 0 || value >= SX1262_WIDTHS))) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_active) {
        return ESP_ERR_INVALID_STATE;
    }
    if (cmd == MORSE_CMD_STOP) {
        s_abort = true;             /* the radio task looks at this while it is sending or searching */
    }
    cmd_t c = { cmd, value };
    return xQueueSend(s_cmdq, &c, 0) == pdTRUE ? ESP_OK : ESP_ERR_NO_MEM;
}

morse_err_t morse_send(const char *input, char bad[12], uint32_t *seq, uint32_t *duration_ms, esp_err_t *err)
{
    tx_t t;
    morse_err_t e = morse_prepare(input, t.text, bad);
    if (e != MORSE_OK) {
        return e;
    }
    if (!s_active) {
        *err = ESP_ERR_INVALID_STATE;
        return MORSE_OK;
    }
    if (uxQueueSpacesAvailable(s_txq) == 0) {
        *err = ESP_ERR_NO_MEM;
        return MORSE_OK;
    }
    morse_pattern_t p;
    morse_encode(t.text, MORSE_UNITS_MAX, &p);
    if (duration_ms) {
        *duration_ms = (2 * p.units + MORSE_COPY_GAP) * MORSE_UNIT_MS;
    }
    chat_msg_t m = { .src = s_node_id, .outgoing = 1, .status = MSG_ST_QUEUED, .kind = MSG_KIND_MORSE_TWICE };
    strlcpy(m.name, "Morse", sizeof(m.name));
    strlcpy(m.text, t.text, sizeof(m.text));
    t.seq = store_add(&m);
    if (seq) {
        *seq = t.seq;
    }
    *err = ESP_OK;
    if (xQueueSend(s_txq, &t, 0) != pdTRUE) {
        store_set_status(t.seq, MSG_ST_FAILED, 0, 0);
        *err = ESP_ERR_NO_MEM;
    }
    return MORSE_OK;
}
