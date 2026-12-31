#pragma once
/*
 * Receiving Morse beeps from signal strength readings. Pure code, no hardware access.
 *
 * The radio delivers the average signal strength of every 10 ms (a "bin") in 1/100 dBm.
 *   morse_det_*   follows the noise level, notices beeps, and says where a message starts and ends
 *   morse_decode  works out the text of a recorded message
 * Because the sender's timing is fixed and exact, the decoder does not measure how long each
 * beep lasted. It averages over whole units, adds the two copies of the message together and
 * then looks for the text that fits all of it best. Letters without a clear winner become '?'.
 * Everything far below the beeps counts as silence, so the constant weak interference near a
 * computer does not disturb a loud message.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "morse_code.h"

#define MORSE_BIN_MS    10
#define MORSE_UNIT_BINS (MORSE_UNIT_MS / MORSE_BIN_MS)

#define MORSE_PRE_UNITS 10      /* recorded before the first noticed beep */
#define MORSE_END_UNITS 24      /* silence that ends a message (longer than MORSE_COPY_GAP) */
#define MORSE_REC_UNITS (2 * MORSE_UNITS_MAX + MORSE_COPY_GAP + MORSE_PRE_UNITS + MORSE_END_UNITS + 12)
#define MORSE_REC_BINS  (MORSE_REC_UNITS * MORSE_UNIT_BINS)

typedef enum {
    MORSE_DET_LEARNING = 0,     /* measuring the noise */
    MORSE_DET_IDLE,
    MORSE_DET_MESSAGE,          /* beeps, being recorded */
    MORSE_DET_PAUSE,            /* silence after beeps: end of the first copy, or of everything */
    MORSE_DET_STEADY,           /* a beep that does not end: test signal or interference */
} morse_det_state_t;

typedef struct {
    morse_det_state_t state;
    float noise;                /* dBm */
    float sigma;                /* spread of the noise, averaged over one unit, dB */
    float level;                /* last unit, dBm */
    bool key;                   /* beep right now (for the LED) */
    uint32_t start, end;        /* bin numbers of the message, end is valid after morse_det_push() == true */
    /* private */
    uint32_t n, last_hit, steady_since, onset;
    int learned, fast, steady;
    float top;                  /* how loud this message is, dBm */
    bool rising, moved;
    float learn[16];
    float hist[3 * MORSE_UNIT_BINS], raw[MORSE_UNIT_BINS];
    float sum4, sum8, sum24, sumraw, var;
} morse_det_t;

void morse_det_init(morse_det_t *d);
/* Continue after the radio has done something else. Keeps the noise level. */
void morse_det_resume(morse_det_t *d);
/* Feed one bin. Returns true when a message has just ended: bins [start, end) hold it. */
bool morse_det_push(morse_det_t *d, int16_t cdbm);

typedef struct {
    char text[MORSE_TEXT_MAX + 1];
    uint8_t letters, unsure;    /* unsure = letters shown as '?' */
    uint8_t copies;             /* 2: both copies heard and added together */
    bool match;                 /* both copies say the same, letter by letter */
    float level;                /* average strength of the beeps, dBm */
    float snr;                  /* the same above the noise, dB */
    float evidence;             /* how much better the text explains the recording than silence */
} morse_result_t;

/* Decode bins [start, start + nbins) of a ring buffer. live: message still running, one copy.
 * Returns false if this does not look like Morse at our speed. Not reentrant. */
bool morse_decode(const int16_t *ring, size_t ring_len, uint32_t start, size_t nbins,
                  float noise, float sigma, bool live, morse_result_t *out);
