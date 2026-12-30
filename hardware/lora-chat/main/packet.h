#pragma once
/*
 * LoRa Chat over-the-air packet format (all multi-byte fields little-endian)
 *
 *  off  size  field
 *   0    2    magic 'L','C'  (0x4C 0x43)
 *   2    1    version (high nibble, = 1) | type (low nibble)
 *   3    1    flags   (bit0 = retransmission, bit1 = HELLO sent in reply to a new board)
 *   4    4    src     sender node ID (from the ESP32 MAC)
 *   8    4    id      MSG: message ID (unique per sender), ACK: ID being acknowledged,
 *                     HELLO: sender's beacon counter
 *  12    ...  type-specific body
 *   n-2  2    CRC-16/CCITT-FALSE over bytes [0, n-2)
 *
 *  MSG   body: name_len(1) text_len(1) name[name_len] text[text_len]   (UTF-8, no NUL)
 *  ACK   body: dst(4) = node ID of the original sender
 *  HELLO body: (empty)
 *  CFG   body: stage(1) sf(1) bandwidth(2, unit 100 Hz) time(2, unit 10 ms)
 *              Moves a group of boards to another SF / bandwidth, see chat.c.
 *              time = delay from the end of this packet to the switch (PREPARE only)
 *
 * The SX1262 hardware CRC already rejects corrupted frames; the magic, version,
 * exact length check and CRC-16 here reject foreign LoRa traffic and malformed packets.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PKT_MAGIC0      0x4C
#define PKT_MAGIC1      0x43
#define PKT_VERSION     1

#define PKT_TYPE_MSG    1
#define PKT_TYPE_ACK    2
#define PKT_TYPE_HELLO  3
#define PKT_TYPE_CFG    4

#define PKT_CFG_PREPARE 1       /* old settings: "switch in <time>"; acknowledged */
#define PKT_CFG_PROBE   2       /* new settings: "can you hear me?"; acknowledged */
#define PKT_CFG_COMMIT  3       /* new settings: everyone answered, keep them */
#define PKT_CFG_CANCEL  4       /* old or new settings: stay on / return to the old ones */
#define PKT_CFG_BODY    6

#define PKT_FLAG_RETX   0x01
#define PKT_FLAG_REPLY  0x02    /* HELLO answering a newly heard board; never answered itself */

#define PKT_HDR_LEN     12
#define PKT_CRC_LEN     2
#define PKT_NAME_MAX    16
#define PKT_TEXT_MAX    200
#define PKT_MAX_LEN     (PKT_HDR_LEN + 2 + PKT_NAME_MAX + PKT_TEXT_MAX + PKT_CRC_LEN)  /* 232 */

typedef struct {
    uint8_t type;
    uint8_t flags;
    uint32_t src;
    uint32_t id;
    uint32_t ack_dst;                 /* ACK only */
    uint8_t cfg_stage, cfg_sf;        /* CFG only */
    uint32_t cfg_bw_hz, cfg_time_ms;  /* CFG only */
    char name[PKT_NAME_MAX + 1];      /* MSG only, NUL-terminated */
    char text[PKT_TEXT_MAX + 1];      /* MSG only, NUL-terminated */
} packet_t;

typedef enum {
    PKT_OK = 0,
    PKT_ERR_SHORT,
    PKT_ERR_MAGIC,
    PKT_ERR_VERSION,
    PKT_ERR_TYPE,
    PKT_ERR_LENGTH,
    PKT_ERR_CRC,
    PKT_ERR_CONTENT,
} pkt_err_t;

/* Returns encoded length, or 0 if the packet is invalid / does not fit. */
size_t pkt_encode(const packet_t *p, uint8_t *buf, size_t cap);

/* Full validation: magic, version, type, exact length, CRC, UTF-8 and non-empty text. */
pkt_err_t pkt_decode(const uint8_t *buf, size_t len, packet_t *out);

const char *pkt_err_str(pkt_err_t e);
const char *pkt_type_str(uint8_t type);

uint16_t pkt_crc16(const uint8_t *data, size_t len);

/* Text helpers shared with the web layer */
bool   utf8_valid(const char *s, size_t len);
/* Replace control characters with spaces and trim; returns new length. */
size_t text_sanitize(char *s);
/* Longest prefix of s that is <= max_bytes and does not split a UTF-8 sequence. */
size_t utf8_clip(const char *s, size_t max_bytes);
