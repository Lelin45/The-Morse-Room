#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "location.h"
#include "packet.h"

#define CHAT_MAX_PEERS 12

/* Change of the LoRa settings: progress and outcome */
typedef enum {
    CHAT_CFG_IDLE = 0,
    CHAT_CFG_ANNOUNCING,    /* we asked the other boards to switch, collecting their OKs */
    CHAT_CFG_SCHEDULED,     /* another board asked us to switch, waiting for the agreed moment */
    CHAT_CFG_VERIFYING,     /* switched, making sure the boards still hear each other */
} chat_cfg_phase_t;

typedef enum {
    CHAT_CFG_NONE = 0,
    CHAT_CFG_LOCAL,         /* changed on this board only */
    CHAT_CFG_SYNCED,        /* changed on this board and the boards nearby */
    CHAT_CFG_NOT_CONFIRMED, /* a board did not confirm the announcement: nothing changed */
    CHAT_CFG_REVERTED,      /* the link did not work on the new settings: back to the old ones */
    CHAT_CFG_RADIO_ERROR,   /* the radio did not take the settings: back to the old ones */
} chat_cfg_result_t;

typedef struct {
    chat_cfg_phase_t phase;
    uint8_t sf;                 /* requested settings of the current / last change */
    uint32_t bw_hz;
    uint32_t by;                /* node that started it */
    int64_t deadline_ms;        /* uptime at which the current phase ends, 0 = not known yet */
    uint8_t expected, confirmed;/* boards that must answer / have answered in this phase */
    chat_cfg_result_t result;   /* of the last change */
    uint32_t count;             /* finished changes since boot (tells results apart) */
    uint32_t missing;           /* a board that did not answer, 0 = none */
    bool saved;                 /* the new settings were written to flash */
} chat_cfg_status_t;

typedef struct {
    int64_t at_ms;              /* uptime when it was received, 0 = none yet */
    char name[PKT_NAME_MAX + 1];
    char lat[LOC_LEN], lon[LOC_LEN];
} chat_location_t;

typedef struct {
    bool morse;                 /* Morse mode (see morse.h) instead of LoRa */
    bool mode_changing;
    bool radio_ok;
    const char *radio_state;    /* "init", "rx", "tx", "error" */
    uint32_t freq_hz;
    uint32_t bw_hz;             /* bw_hz and sf: what the radio is running right now */
    uint8_t sf, cr;
    int8_t power_dbm;
    uint32_t hello_s;           /* beacon interval in use, 0 = off */
    uint32_t air_ms, took_ms;   /* last transmission on these settings: calculated / measured */
    chat_cfg_status_t cfg;
    uint32_t tx_ok, tx_fail, rx_ok, rx_crc, rx_invalid, rx_dup, ack_tx, ack_rx, cad_busy;
    int16_t last_rssi;
    int8_t last_snr_x4;
    int64_t last_rx_ms;         /* uptime of last valid packet, 0 = never */
    int queued;                 /* messages waiting to be (re)sent */
    chat_location_t loc;        /* last coordinates somebody sent */
} chat_status_t;

typedef struct {
    uint32_t id;
    char name[PKT_NAME_MAX + 1];
    int16_t rssi;
    int8_t snr_x4;
    int64_t last_ms;
    uint8_t sf;                 /* settings on which it was last heard */
    uint32_t bw_hz;
    bool active;                /* heard recently enough to be expected to answer (chat_get_peers only) */
} chat_peer_t;

/* Start the radio task. node_id must be unique and non-zero. */
void      chat_init(uint32_t node_id);

/* Queue a message for broadcast. name/text must be valid, sanitized UTF-8.
 * Returns ESP_ERR_INVALID_STATE if the radio is down, ESP_ERR_NO_MEM if the queue is full. */
esp_err_t chat_send(const char *name, const char *text, uint32_t *seq_out);

void      chat_get_status(chat_status_t *st);

/* Switch this board between LoRa and Morse, and remember it across restarts.
 * ESP_ERR_NOT_FINISHED while the LoRa settings are being changed. */
esp_err_t chat_set_mode(bool morse);

/* Remember the coordinates in a received text, if there are any. */
void      chat_note_location(const char *name, const char *text);

/* Change spreading factor and bandwidth, and remember them across restarts.
 * sync = true also moves every board heard recently, or changes nothing if one of them
 * cannot follow; sync = false changes this board only. Returns immediately: progress and
 * outcome are in chat_status_t.cfg.
 * ESP_ERR_INVALID_ARG: unsupported combination, ESP_ERR_INVALID_STATE: radio is down,
 * ESP_ERR_NOT_FINISHED: another change is still running. */
esp_err_t chat_set_lora(uint32_t sf, uint32_t bw_hz, bool sync);

/* Peers heard on the current LoRa settings within the last `max_age_ms`; returns count. */
int       chat_get_peers(chat_peer_t *out, int max, int64_t max_age_ms);
