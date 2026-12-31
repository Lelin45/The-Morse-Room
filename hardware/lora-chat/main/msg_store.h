#pragma once
/*
 * Thread-safe ring buffer of recent chat messages (sent and received).
 * Every change bumps a global revision counter so web clients can poll
 * "everything that changed since revision N".
 */
#include <stdbool.h>
#include <stdint.h>
#include "packet.h"

#define STORE_CAPACITY  60
#define STORE_MAX_ACKERS 6

typedef enum {
    MSG_ST_RECEIVED = 0,
    MSG_ST_QUEUED,      /* waiting in the TX queue */
    MSG_ST_SENDING,     /* channel check / transmitting */
    MSG_ST_SENT,        /* on air, waiting for ACKs */
    MSG_ST_DELIVERED,   /* at least one device acknowledged */
    MSG_ST_NOACK,       /* all attempts sent, nobody acknowledged */
    MSG_ST_FAILED,      /* could not be transmitted */
    MSG_ST_STOPPED,     /* stopped by the user before it was (completely) sent */
} msg_status_t;

typedef enum {
    MSG_KIND_LORA = 0,
    MSG_KIND_MORSE_ONCE,    /* received beeps, only one of the two copies was heard */
    MSG_KIND_MORSE_TWICE,   /* both copies heard and combined; also used for sent messages */
    MSG_KIND_MORSE_MATCH,   /* both copies heard, and each one says the same */
} msg_kind_t;

typedef struct {
    uint32_t seq;           /* local, monotonically increasing */
    uint32_t rev;           /* store revision of the last change */
    uint32_t up_ms;         /* device uptime when created */
    uint32_t src;           /* originating node ID */
    uint32_t msg_id;        /* over-the-air message ID (0 until assigned) */
    int16_t rssi;           /* received only */
    int8_t snr_x4;          /* received only, 0.25 dB units */
    uint8_t outgoing;
    uint8_t status;         /* msg_status_t */
    uint8_t kind;           /* msg_kind_t */
    uint8_t tries;
    uint8_t nackers;
    uint32_t ackers[STORE_MAX_ACKERS];
    char name[PKT_NAME_MAX + 1];
    char text[PKT_TEXT_MAX + 1];
} chat_msg_t;

void        store_init(void);
/* Copies *m, assigns seq/rev/up_ms. Returns the new seq. */
uint32_t    store_add(const chat_msg_t *m);
/* Update status (and optionally msg_id / tries; pass 0 / -1 to keep). */
bool        store_set_status(uint32_t seq, msg_status_t st, uint32_t msg_id, int tries);
/* Record an ACK for our outgoing message `msg_id` from node `acker`.
 * Returns the number of distinct ackers, or -1 if the message is unknown. */
int         store_add_ack(uint32_t msg_id, uint32_t acker);
/* Iterate messages in seq order whose rev > since_rev. Start with *cursor = 0. */
bool        store_next(uint32_t since_rev, uint32_t *cursor, chat_msg_t *out);
uint32_t    store_revision(void);
/* The last received messages, newest first. Returns how many (<= max). */
int         store_last_received(chat_msg_t *out, int max);
const char *store_status_str(uint8_t st);
