#pragma once
/*
 * Morse code table and conversions between text and the on/off pattern that goes on the air.
 * Pure functions, no hardware access.
 *
 * The speed is fixed on purpose: every board sends and expects exactly the same timing,
 * which is what makes weak beeps decodable (see morse_rx.c).
 *   dot 1 unit on, dash 3 on, between them 1 off, between letters 3 off, between words 7 off
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MORSE_UNIT_MS       80      /* 15 words per minute (PARIS): dot 80 ms, dash 240 ms */
#define MORSE_COPY_GAP      14      /* silent units between the two copies of a message */
#define MORSE_TEXT_MAX      60      /* characters */
#define MORSE_UNITS_MAX     500     /* one copy of the longest message: 40 s */

#define MORSE_LETTER_GAP    3
#define MORSE_WORD_GAP      7
#define MORSE_CHAR_UNITS    21      /* no letter is longer than this */

typedef struct {
    char ch;
    const char *code;               /* ".-" */
} morse_char_t;

extern const morse_char_t MORSE_TABLE[];
extern const int MORSE_TABLE_LEN;

const char *morse_code_of(char ch);                 /* NULL if the character has no code */

typedef struct {
    uint16_t units;
    uint8_t bits[(MORSE_UNITS_MAX + 7) / 8];        /* 1 = beep */
} morse_pattern_t;

static inline bool morse_pattern_on(const morse_pattern_t *p, unsigned unit)
{
    return unit < p->units && (p->bits[unit / 8] >> (unit % 8) & 1);
}

typedef enum {
    MORSE_OK = 0,
    MORSE_ERR_EMPTY,
    MORSE_ERR_SHORT,        /* one letter only: cannot be told apart from interference */
    MORSE_ERR_LONG,
    MORSE_ERR_CHAR,         /* a character without a Morse code */
    MORSE_ERR_CODE,         /* typed dots and dashes that are not a letter */
} morse_err_t;

/* Turn what the user typed into sendable text: upper case, single spaces. Input made only of
 * dots, dashes, spaces and slashes is read as Morse code ("... --- ..." -> "SOS").
 * On MORSE_ERR_CHAR / MORSE_ERR_CODE `bad` holds the offending part. out: MORSE_TEXT_MAX + 1. */
morse_err_t morse_prepare(const char *in, char *out, char bad[12]);

/* Encode text, skipping characters without a code. Stops before a letter that would make the
 * pattern longer than max_units (<= MORSE_UNITS_MAX). Returns false if it had to stop. */
bool morse_encode(const char *text, unsigned max_units, morse_pattern_t *out);
