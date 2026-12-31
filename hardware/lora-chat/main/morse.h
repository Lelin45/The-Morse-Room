#pragma once
/*
 * Morse mode: the radio sends and hears plain beeps instead of LoRa packets.
 * Both boards must be in Morse mode and on the same channel. There are no receipts and no
 * sender names in this mode, and only one board can send at a time.
 */
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "morse_code.h"

#define MORSE_CHANNELS 5

typedef enum {
    MORSE_ST_OFF = 0,
    MORSE_ST_LEARNING,      /* measuring the noise */
    MORSE_ST_LISTENING,
    MORSE_ST_HEARING,       /* first copy of a message is coming in */
    MORSE_ST_CHECKING,      /* first copy complete, waiting for / receiving the second one */
    MORSE_ST_STEADY,        /* hearing a beep that does not end */
    MORSE_ST_SENDING,
    MORSE_ST_TONE,          /* sending the test signal */
    MORSE_ST_TUNING,        /* looking for the other board's test signal */
    MORSE_ST_SCANNING,      /* comparing the noise of the channels */
} morse_state_t;

typedef struct {
    morse_state_t state;
    uint8_t channel, width;         /* 0 .. MORSE_CHANNELS-1, sx1262_width_t */
    uint32_t freq_hz;
    int offset_hz;                  /* receive offset found by tuning */
    float noise, level, peak;       /* dBm: noise level, now, strongest since the peak was reset */
    char live[MORSE_TEXT_MAX + 1];  /* what the first copy looks like so far */
    char sending[MORSE_TEXT_MAX + 1];
    uint32_t left_ms;               /* until the current action ends */
    int queued;
    uint32_t sent, heard, rejected; /* rejected: beeps that did not make a message */
    uint32_t tune_count;            /* finished searches since boot */
    bool tune_ok;
    bool scan_valid;
    struct { uint32_t freq_hz; float avg, max; } scan[MORSE_CHANNELS];
} morse_status_t;

typedef enum {
    MORSE_CMD_STOP = 0,     /* end the current action and drop everything queued */
    MORSE_CMD_CHANNEL,
    MORSE_CMD_WIDTH,
    MORSE_CMD_TONE,         /* send a steady beep for a minute */
    MORSE_CMD_TUNE,         /* find the other board's steady beep and centre on it */
    MORSE_CMD_UNTUNE,
    MORSE_CMD_SCAN,
} morse_cmd_t;

/* ---- any task */
void        morse_get_status(morse_status_t *st, bool reset_peak);
esp_err_t   morse_command(morse_cmd_t cmd, int value);
/* Queue a text (see morse_prepare() for errors). ESP_ERR_* via *err when the text itself is fine. */
morse_err_t morse_send(const char *input, char bad[12], uint32_t *seq, uint32_t *duration_ms, esp_err_t *err);
uint32_t    morse_channel_hz(int channel);

/* ---- radio task only */
void        morse_init(uint32_t node_id);
esp_err_t   morse_start(void);      /* after sx1262_init(): start listening */
esp_err_t   morse_poll(void);       /* call every millisecond; blocks while sending */
void        morse_stop(void);       /* before going back to LoRa */
