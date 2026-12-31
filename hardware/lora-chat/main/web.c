/*
 * HTTP server
 *   GET  /                   chat page (embedded www/index.html)
 *   GET  /api/poll?since=R   device status + messages changed after revision R (JSON)
 *   POST /api/send           form body name=...&text=...  -> queue a LoRa broadcast or, in Morse mode, beeps
 *   GET  /api/lora           all SF / bandwidth combinations with estimated range (JSON)
 *   POST /api/lora           form body sf=...&bw=...&sync=0|1 -> change the LoRa settings
 *   POST /api/mode           form body morse=0|1 -> switch between LoRa and Morse
 *   POST /api/morse          form body do=channel|width|tone|tune|untune|scan|stop [&v=...]
 *   anything else            302 -> "/" (captive portal) or 404
 *
 * esp_http_server handles all requests in one task, so the static buffers below are safe.
 * Handlers never touch the radio: they only read the message store / status and enqueue.
 */
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "web.h"
#include "app.h"
#include "board.h"
#include "chat.h"
#include "lora_params.h"
#include "morse.h"
#include "msg_store.h"
#include "packet.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

static const char *TAG = "web";

extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");

#define MAX_BODY 1536

static char s_out[1536];
static char s_body[MAX_BODY + 1];
static char s_location[40];

/* ------------------------------------------------------------------ JSON helpers */

typedef struct {
    char *buf;
    size_t cap, len;
} jbuf_t;

static void jb_printf(jbuf_t *b, const char *fmt, ...)
{
    if (b->len >= b->cap - 1) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b->buf + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    if (n > 0) {
        b->len += (size_t)n;
        if (b->len > b->cap - 1) {
            b->len = b->cap - 1;
        }
    }
}

/* Append a JSON string literal. Input is valid UTF-8 without control chars,
 * but escape them anyway so the output is always valid JSON. */
static void jb_str(jbuf_t *b, const char *s)
{
    jb_printf(b, "\"");
    for (const uint8_t *p = (const uint8_t *)s; *p; p++) {
        if (b->len + 8 >= b->cap) {
            break;
        }
        if (*p == '"' || *p == '\\') {
            b->buf[b->len++] = '\\';
            b->buf[b->len++] = (char)*p;
        } else if (*p < 0x20) {
            b->len += (size_t)snprintf(b->buf + b->len, b->cap - b->len, "\\u%04x", *p);
        } else {
            b->buf[b->len++] = (char)*p;
        }
    }
    b->buf[b->len] = '\0';
    jb_printf(b, "\"");
}

static esp_err_t jb_flush(httpd_req_t *req, jbuf_t *b)
{
    esp_err_t err = ESP_OK;
    if (b->len) {
        err = httpd_resp_send_chunk(req, b->buf, (ssize_t)b->len);
    }
    b->len = 0;
    return err;
}

static esp_err_t reply(httpd_req_t *req, const char *status, const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t reply_err(httpd_req_t *req, const char *status, const char *msg)
{
    jbuf_t b = { s_out, sizeof(s_out), 0 };
    jb_printf(&b, "{\"ok\":false,\"err\":");
    jb_str(&b, msg);
    jb_printf(&b, "}");
    ESP_LOGW(TAG, "%s %s -> %s: %s", req->method == HTTP_POST ? "POST" : "GET", req->uri, status, msg);
    return reply(req, status, s_out);
}

/* ------------------------------------------------------------------ handlers */

static esp_err_t index_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, (const char *)index_html_start, index_html_end - index_html_start);
}

static const char *cfg_phase_str(chat_cfg_phase_t p)
{
    switch (p) {
    case CHAT_CFG_IDLE:       return "idle";
    case CHAT_CFG_ANNOUNCING: return "announcing";
    case CHAT_CFG_SCHEDULED:  return "scheduled";
    case CHAT_CFG_VERIFYING:  return "verifying";
    }
    return "?";
}

static const char *cfg_result_str(chat_cfg_result_t r)
{
    switch (r) {
    case CHAT_CFG_NONE:          return "none";
    case CHAT_CFG_LOCAL:         return "local";
    case CHAT_CFG_SYNCED:        return "synced";
    case CHAT_CFG_NOT_CONFIRMED: return "notconfirmed";
    case CHAT_CFG_REVERTED:      return "reverted";
    case CHAT_CFG_RADIO_ERROR:   return "radioerror";
    }
    return "?";
}

static const char *morse_state_str(morse_state_t s)
{
    switch (s) {
    case MORSE_ST_OFF:       return "off";
    case MORSE_ST_LEARNING:  return "learning";
    case MORSE_ST_LISTENING: return "listening";
    case MORSE_ST_HEARING:   return "hearing";
    case MORSE_ST_CHECKING:  return "checking";
    case MORSE_ST_STEADY:    return "steady";
    case MORSE_ST_SENDING:   return "sending";
    case MORSE_ST_TONE:      return "tone";
    case MORSE_ST_TUNING:    return "tuning";
    case MORSE_ST_SCANNING:  return "scanning";
    }
    return "?";
}

static void morse_json(jbuf_t *b)
{
    static morse_status_t mo;
    morse_get_status(&mo, true);
    jb_printf(b, ",\"mo\":{\"st\":\"%s\",\"ch\":%u,\"width\":%u,\"freq\":%" PRIu32 ",\"off\":%d,\"noise\":%.1f,\"level\":%.1f"
              ",\"peak\":%.1f,\"left\":%" PRIu32 ",\"q\":%d,\"sent\":%" PRIu32 ",\"heard\":%" PRIu32 ",\"rej\":%" PRIu32
              ",\"tunes\":%" PRIu32 ",\"tuneok\":%s",
              morse_state_str(mo.state), mo.channel, mo.width, mo.freq_hz, mo.offset_hz, mo.noise, mo.level, mo.peak,
              mo.left_ms, mo.queued, mo.sent, mo.heard, mo.rejected, mo.tune_count, mo.tune_ok ? "true" : "false");
    jb_printf(b, ",\"live\":");
    jb_str(b, mo.live);
    jb_printf(b, ",\"now\":");
    jb_str(b, mo.sending);
    jb_printf(b, ",\"chans\":[");
    for (int i = 0; i < MORSE_CHANNELS; i++) {
        jb_printf(b, "%s{\"freq\":%" PRIu32, i ? "," : "", morse_channel_hz(i));
        if (mo.scan_valid) {
            jb_printf(b, ",\"avg\":%.1f,\"max\":%.1f", mo.scan[i].avg, mo.scan[i].max);
        }
        jb_printf(b, "}");
    }
    jb_printf(b, "]}");
}

static esp_err_t poll_get(httpd_req_t *req)
{
    uint32_t since = 0;
    char q[64], v[16];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "since", v, sizeof(v)) == ESP_OK) {
        since = strtoul(v, NULL, 10);
    }

    /* Read the revision BEFORE collecting messages so no change can be missed. */
    uint32_t rev = store_revision();
    chat_status_t st;
    chat_get_status(&st);
    chat_peer_t peers[CHAT_MAX_PEERS];
    int np = chat_get_peers(peers, CHAT_MAX_PEERS, 15 * 60 * 1000);
    int64_t now = esp_timer_get_time() / 1000;

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    jbuf_t b = { s_out, sizeof(s_out), 0 };
    jb_printf(&b, "{\"node\":\"%08" PRIX32 "\",\"sid\":\"%s\",\"ssid\":", g_app.node_id, g_app.short_id);
    jb_str(&b, g_app.ssid);
    jb_printf(&b, ",\"up\":%" PRId64 ",\"wifi\":%d,\"q\":%d,\"rev\":%" PRIu32, now, app_wifi_clients(), st.queued, rev);
    jb_printf(&b, ",\"radio\":{\"ok\":%s,\"state\":\"%s\",\"freq\":%" PRIu32 ",\"sf\":%u,\"bw\":%" PRIu32
              ",\"cr\":%u,\"pwr\":%d,\"hello\":%" PRIu32 ",\"air\":%" PRIu32 ",\"took\":%" PRIu32 "}",
              st.radio_ok ? "true" : "false", st.radio_state, st.freq_hz, st.sf, st.bw_hz, st.cr, st.power_dbm,
              st.hello_s, st.air_ms, st.took_ms);
    const chat_cfg_status_t *c = &st.cfg;
    jb_printf(&b, ",\"cfg\":{\"phase\":\"%s\",\"sf\":%u,\"bw\":%" PRIu32 ",\"by\":\"%08" PRIX32 "\",\"left\":%" PRId64
              ",\"exp\":%u,\"ack\":%u,\"count\":%" PRIu32 ",\"res\":\"%s\",\"saved\":%s,\"miss\":\"%04" PRIX32 "\"}",
              cfg_phase_str(c->phase), c->sf, c->bw_hz, c->by, c->deadline_ms > now ? c->deadline_ms - now : (int64_t)0,
              c->expected, c->confirmed, c->count, cfg_result_str(c->result), c->saved ? "true" : "false",
              c->missing & 0xFFFF);
    jb_printf(&b, ",\"cnt\":{\"tx\":%" PRIu32 ",\"txf\":%" PRIu32 ",\"rx\":%" PRIu32 ",\"crc\":%" PRIu32
              ",\"bad\":%" PRIu32 ",\"dup\":%" PRIu32 ",\"ackt\":%" PRIu32 ",\"ackr\":%" PRIu32 ",\"busy\":%" PRIu32 "}",
              st.tx_ok, st.tx_fail, st.rx_ok, st.rx_crc, st.rx_invalid, st.rx_dup, st.ack_tx, st.ack_rx, st.cad_busy);
    if (st.last_rx_ms) {
        jb_printf(&b, ",\"last\":{\"rssi\":%d,\"snr4\":%d,\"ago\":%" PRId64 "}",
                  st.last_rssi, st.last_snr_x4, now - st.last_rx_ms);
    } else {
        jb_printf(&b, ",\"last\":null");
    }
    if (jb_flush(req, &b) != ESP_OK) {
        return ESP_FAIL;
    }
    jb_printf(&b, ",\"mode\":\"%s\",\"switching\":%s", st.morse ? "morse" : "lora", st.mode_changing ? "true" : "false");
    if (st.loc.at_ms) {
        jb_printf(&b, ",\"loc\":{\"lat\":\"%s\",\"lon\":\"%s\",\"ago\":%" PRId64 ",\"name\":", st.loc.lat, st.loc.lon, now - st.loc.at_ms);
        jb_str(&b, st.loc.name);
        jb_printf(&b, "}");
    }
    morse_json(&b);
    jb_printf(&b, ",\"peers\":[");
    for (int i = 0; i < np; i++) {
        if (jb_flush(req, &b) != ESP_OK) {  /* a full peer list does not fit into one buffer */
            return ESP_FAIL;
        }
        jb_printf(&b, "%s{\"node\":\"%08" PRIX32 "\",\"sid\":\"%04" PRIX32 "\",\"rssi\":%d,\"snr4\":%d,\"ago\":%" PRId64
                  ",\"act\":%s,\"name\":",
                  i ? "," : "", peers[i].id, peers[i].id & 0xFFFF, peers[i].rssi, peers[i].snr_x4,
                  now - peers[i].last_ms, peers[i].active ? "true" : "false");
        jb_str(&b, peers[i].name);
        jb_printf(&b, "}");
    }
    jb_printf(&b, "],\"msgs\":[");
    if (jb_flush(req, &b) != ESP_OK) {
        return ESP_FAIL;
    }

    uint32_t cursor = 0;
    chat_msg_t m;
    bool first = true;
    while (store_next(since, &cursor, &m)) {
        jb_printf(&b, "%s{\"seq\":%" PRIu32 ",\"rev\":%" PRIu32 ",\"out\":%u,\"node\":\"%08" PRIX32
                  "\",\"sid\":\"%04" PRIX32 "\",\"up\":%" PRIu32 ",\"st\":\"%s\",\"kind\":%u,\"tries\":%u,\"acks\":%u",
                  first ? "" : ",", m.seq, m.rev, m.outgoing, m.src, m.src & 0xFFFF, m.up_ms,
                  store_status_str(m.status), m.kind, m.tries, m.nackers);
        if (!m.outgoing) {
            jb_printf(&b, ",\"rssi\":%d,\"snr4\":%d", m.rssi, m.snr_x4);
        }
        jb_printf(&b, ",\"name\":");
        jb_str(&b, m.name);
        jb_printf(&b, ",\"text\":");
        jb_str(&b, m.text);
        jb_printf(&b, "}");
        if (jb_flush(req, &b) != ESP_OK) {
            return ESP_FAIL;
        }
        first = false;
    }
    jb_printf(&b, "]}");
    if (jb_flush(req, &b) != ESP_OK) {
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* In-place application/x-www-form-urlencoded decoding. Returns decoded length. */
static size_t url_decode(char *s)
{
    char *w = s;
    for (const char *r = s; *r; r++) {
        if (*r == '+') {
            *w++ = ' ';
        } else if (*r == '%' && hexval(r[1]) >= 0 && hexval(r[2]) >= 0) {
            *w++ = (char)(hexval(r[1]) * 16 + hexval(r[2]));
            r += 2;
        } else {
            *w++ = *r;
        }
    }
    *w = '\0';
    return (size_t)(w - s);
}

/* Fetch + decode + validate one form field. Returns false on malformed input. */
static bool form_field(const char *body, const char *key, char *out, size_t cap, bool *present)
{
    *present = false;
    out[0] = '\0';
    esp_err_t err = httpd_query_key_value(body, key, out, cap);
    if (err == ESP_ERR_NOT_FOUND) {
        return true;
    }
    if (err != ESP_OK) {
        return false; /* truncated */
    }
    *present = true;
    size_t n = url_decode(out);
    if (strlen(out) != n) {
        return false; /* embedded NUL */
    }
    return utf8_valid(out, n);
}

/* Read the whole request body (at most MAX_BODY bytes) into s_body. */
static esp_err_t read_body(httpd_req_t *req)
{
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, s_body + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            return ESP_FAIL;
        }
        got += (size_t)r;
    }
    s_body[got] = '\0';
    return ESP_OK;
}

static esp_err_t send_morse(httpd_req_t *req, const char *text)
{
    char bad[12], msg[80];
    uint32_t seq = 0, ms = 0;
    esp_err_t err = ESP_OK;
    switch (morse_send(text, bad, &seq, &ms, &err)) {
    case MORSE_OK:
        break;
    case MORSE_ERR_EMPTY:
        return reply_err(req, "400 Bad Request", "Message is empty");
    case MORSE_ERR_SHORT:
        return reply_err(req, "400 Bad Request", "Use at least 2 letters: one alone sounds like noise");
    case MORSE_ERR_LONG:
        return reply_err(req, "400 Bad Request", "Too long for Morse. Keep it under about 40 letters");
    case MORSE_ERR_CHAR:
        snprintf(msg, sizeof(msg), "There is no Morse code for %s", bad);
        return reply_err(req, "400 Bad Request", msg);
    case MORSE_ERR_CODE:
        snprintf(msg, sizeof(msg), "%s is not a letter in Morse code", bad);
        return reply_err(req, "400 Bad Request", msg);
    }
    if (err != ESP_OK) {
        return reply_err(req, "503 Service Unavailable", err == ESP_ERR_NO_MEM ? "Other messages are still waiting - try again in a moment"
                                                                              : "The radio is not available");
    }
    ESP_LOGI(TAG, "phone -> Morse: \"%s\" (seq %" PRIu32 ", %" PRIu32 " ms)", text, seq, ms);
    snprintf(s_out, sizeof(s_out), "{\"ok\":true,\"seq\":%" PRIu32 ",\"ms\":%" PRIu32 "}", seq, ms);
    return reply(req, "200 OK", s_out);
}

static esp_err_t send_post(httpd_req_t *req)
{
    if (req->content_len == 0 || req->content_len > MAX_BODY) {
        return reply_err(req, "413 Payload Too Large", "Message too long");
    }
    if (read_body(req) != ESP_OK) {
        return ESP_FAIL;
    }

    static char text[3 * PKT_TEXT_MAX + 16];
    static char name[3 * PKT_NAME_MAX + 16];
    bool has_text, has_name;
    if (!form_field(s_body, "text", text, sizeof(text), &has_text) ||
        !form_field(s_body, "name", name, sizeof(name), &has_name)) {
        return reply_err(req, "400 Bad Request", "Malformed or too long input");
    }
    size_t tl = text_sanitize(text);
    if (!has_text || tl == 0) {
        return reply_err(req, "400 Bad Request", "Message is empty");
    }
    chat_status_t st;
    chat_get_status(&st);
    if (st.morse) {
        return send_morse(req, text);
    }
    if (tl > PKT_TEXT_MAX) {
        return reply_err(req, "400 Bad Request", "Message too long (max 200 bytes)");
    }
    text_sanitize(name);
    name[utf8_clip(name, PKT_NAME_MAX)] = '\0';
    text_sanitize(name);
    if (name[0] == '\0') {
        snprintf(name, sizeof(name), "Node-%s", g_app.short_id);
    }

    uint32_t seq = 0;
    esp_err_t err = chat_send(name, text, &seq);
    if (err == ESP_ERR_INVALID_STATE) {
        return reply_err(req, "503 Service Unavailable", "LoRa radio is not available");
    }
    if (err != ESP_OK) {
        return reply_err(req, "503 Service Unavailable", "Send queue is full - try again in a moment");
    }
    ESP_LOGI(TAG, "phone -> LoRa: \"%s\" says \"%s\" (%u bytes, seq %" PRIu32 ")", name, text, (unsigned)tl, seq);
    snprintf(s_out, sizeof(s_out), "{\"ok\":true,\"seq\":%" PRIu32 "}", seq);
    return reply(req, "200 OK", s_out);
}

/* Packet size used for the "short message" airtime: 50 bytes of text, 8-byte name */
#define SHORT_MSG_LEN   (PKT_HDR_LEN + 2 + 8 + 50 + PKT_CRC_LEN)

static esp_err_t lora_get(httpd_req_t *req)
{
    chat_status_t st;
    chat_get_status(&st);
    const lora_link_t link = {
        .freq_hz = st.freq_hz,
        .tx_dbm = st.power_dbm,
        .ant_gain_dbi = CONFIG_LORACHAT_ANT_GAIN_DBI,
        .ant_height_m = CONFIG_LORACHAT_ANT_HEIGHT_CM / 100.0f,
        .fade_margin_db = CONFIG_LORACHAT_FADE_MARGIN_DB,
    };

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    jbuf_t b = { s_out, sizeof(s_out), 0 };
    jb_printf(&b, "{\"def\":{\"sf\":%d,\"bw\":%d},\"link\":{\"freq\":%" PRIu32 ",\"pwr\":%d,\"cr\":%u,\"gain\":%d"
              ",\"height\":%d,\"margin\":%d,\"horizon\":%" PRIu32 "},\"opts\":[",
              CONFIG_LORACHAT_LORA_SF, CONFIG_LORACHAT_LORA_BW_HZ, st.freq_hz, st.power_dbm, st.cr,
              CONFIG_LORACHAT_ANT_GAIN_DBI, CONFIG_LORACHAT_ANT_HEIGHT_CM, CONFIG_LORACHAT_FADE_MARGIN_DB,
              lora_horizon_m(link.ant_height_m));
    for (uint8_t sf = LORA_SF_MIN; sf <= LORA_SF_MAX; sf++) {
        for (int i = 0; i < LORA_BW_COUNT; i++) {
            uint32_t bw = LORA_BW_HZ[i];
            jb_printf(&b, "%s{\"sf\":%u,\"bw\":%" PRIu32 ",\"range\":%" PRIu32 ",\"sens\":%.1f,\"bps\":%" PRIu32
                      ",\"short\":%" PRIu32 ",\"long\":%" PRIu32 "}",
                      sf == LORA_SF_MIN && i == 0 ? "" : ",", sf, bw, lora_range_m(sf, bw, &link),
                      lora_sensitivity_dbm(sf, bw), lora_bitrate_bps(sf, bw, st.cr),
                      lora_airtime_ms(sf, bw, st.cr, SHORT_MSG_LEN), lora_airtime_ms(sf, bw, st.cr, PKT_MAX_LEN));
        }
        if (jb_flush(req, &b) != ESP_OK) {
            return ESP_FAIL;
        }
    }
    jb_printf(&b, "]}");
    if (jb_flush(req, &b) != ESP_OK) {
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* Unsigned decimal form field, digits only */
static bool form_uint(const char *key, uint32_t *out)
{
    char v[12];
    bool present;
    if (!form_field(s_body, key, v, sizeof(v), &present) || !present || v[0] == '\0' ||
        strspn(v, "0123456789") != strlen(v)) {
        return false;
    }
    *out = strtoul(v, NULL, 10);
    return true;
}

static esp_err_t lora_post(httpd_req_t *req)
{
    if (req->content_len > MAX_BODY) {
        return reply_err(req, "413 Payload Too Large", "Request too long");
    }
    if (read_body(req) != ESP_OK) {
        return ESP_FAIL;
    }
    uint32_t sf, bw, sync;
    if (!form_uint("sf", &sf) || !form_uint("bw", &bw) || !form_uint("sync", &sync) || sync > 1) {
        return reply_err(req, "400 Bad Request", "Malformed request (expected sf, bw and sync)");
    }
    chat_status_t st;
    chat_get_status(&st);
    if (st.cfg.phase == CHAT_CFG_IDLE && st.sf == sf && st.bw_hz == bw) {
        return reply(req, "200 OK", "{\"ok\":true,\"changed\":false}");
    }
    esp_err_t err = chat_set_lora(sf, bw, sync != 0);
    if (err == ESP_ERR_INVALID_ARG) {
        return reply_err(req, "400 Bad Request", "Unsupported spreading factor / bandwidth");
    }
    if (err == ESP_ERR_NOT_FINISHED) {
        return reply_err(req, "409 Conflict", "Another settings change is still running");
    }
    if (st.morse) {
        return reply_err(req, "409 Conflict", "Switch to LoRa first");
    }
    if (err != ESP_OK) {
        return reply_err(req, "503 Service Unavailable", "LoRa radio is not available");
    }
    ESP_LOGI(TAG, "phone -> LoRa settings: SF%" PRIu32 ", %" PRIu32 " Hz, %s", sf, bw, sync ? "all boards nearby" : "this board");
    return reply(req, "200 OK", "{\"ok\":true,\"changed\":true}");
}

static esp_err_t mode_post(httpd_req_t *req)
{
    if (req->content_len > MAX_BODY) {
        return reply_err(req, "413 Payload Too Large", "Request too long");
    }
    if (read_body(req) != ESP_OK) {
        return ESP_FAIL;
    }
    uint32_t morse;
    if (!form_uint("morse", &morse) || morse > 1) {
        return reply_err(req, "400 Bad Request", "Malformed request (expected morse=0 or 1)");
    }
    if (chat_set_mode(morse != 0) != ESP_OK) {
        return reply_err(req, "409 Conflict", "The LoRa settings are being changed - try again in a moment");
    }
    ESP_LOGI(TAG, "phone -> %s mode", morse ? "Morse" : "LoRa");
    return reply(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t morse_post(httpd_req_t *req)
{
    static const struct { const char *name; morse_cmd_t cmd; bool value; } cmds[] = {
        {"stop", MORSE_CMD_STOP, false}, {"channel", MORSE_CMD_CHANNEL, true}, {"width", MORSE_CMD_WIDTH, true},
        {"tone", MORSE_CMD_TONE, false}, {"tune", MORSE_CMD_TUNE, false}, {"untune", MORSE_CMD_UNTUNE, false},
        {"scan", MORSE_CMD_SCAN, false},
    };
    if (req->content_len > MAX_BODY) {
        return reply_err(req, "413 Payload Too Large", "Request too long");
    }
    if (read_body(req) != ESP_OK) {
        return ESP_FAIL;
    }
    char what[12];
    bool present;
    uint32_t v = 0;
    if (form_field(s_body, "do", what, sizeof(what), &present) && present) {
        for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
            if (strcmp(what, cmds[i].name) != 0 || (cmds[i].value && !form_uint("v", &v)) || v > 100) {
                continue;
            }
            esp_err_t err = morse_command(cmds[i].cmd, (int)v);
            if (err == ESP_ERR_INVALID_STATE) {
                return reply_err(req, "409 Conflict", "Switch to Morse first");
            }
            if (err == ESP_ERR_NO_MEM) {
                return reply_err(req, "503 Service Unavailable", "Busy - try again in a moment");
            }
            if (err != ESP_OK) {
                break;
            }
            return reply(req, "200 OK", "{\"ok\":true}");
        }
    }
    return reply_err(req, "400 Bad Request", "Malformed request");
}

static esp_err_t not_found(httpd_req_t *req, httpd_err_code_t code)
{
    if (!APP_CAPTIVE_PORTAL || strncmp(req->uri, "/api/", 5) == 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
        return ESP_OK;
    }
    /* Captive portal: OS connectivity checks (generate_204, hotspot-detect.html, ...)
     * and any other URL are redirected to the chat page. */
    ESP_LOGD(TAG, "redirect %s -> %s", req->uri, s_location);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", s_location);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, "LoRa Chat");
    return ESP_OK;
}

esp_err_t web_start(void)
{
    snprintf(s_location, sizeof(s_location), "http://%s/", g_app.ip_str);

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.max_uri_handlers = 10;
    cfg.max_open_sockets = 10;      /* LWIP_MAX_SOCKETS(16) - 3 internal - 1 DNS - margin */
    cfg.lru_purge_enable = true;    /* phones keep idle sockets open; recycle the oldest */
    cfg.recv_wait_timeout = 5;
    cfg.send_wait_timeout = 5;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }
    static const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = index_get },
        { .uri = "/index.html", .method = HTTP_GET, .handler = index_get },
        { .uri = "/api/poll", .method = HTTP_GET, .handler = poll_get },
        { .uri = "/api/send", .method = HTTP_POST, .handler = send_post },
        { .uri = "/api/lora", .method = HTTP_GET, .handler = lora_get },
        { .uri = "/api/lora", .method = HTTP_POST, .handler = lora_post },
        { .uri = "/api/mode", .method = HTTP_POST, .handler = mode_post },
        { .uri = "/api/morse", .method = HTTP_POST, .handler = morse_post },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(server, &uris[i]);
    }
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, not_found);
    ESP_LOGI(TAG, "web server running at http://%s/", g_app.ip_str);
    return ESP_OK;
}
