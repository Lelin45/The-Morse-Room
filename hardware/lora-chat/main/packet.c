#include <string.h>
#include "packet.h"

static void put32(uint8_t *b, uint32_t v)
{
    b[0] = v;
    b[1] = v >> 8;
    b[2] = v >> 16;
    b[3] = v >> 24;
}

static void put16(uint8_t *b, uint16_t v)
{
    b[0] = v & 0xFF;
    b[1] = v >> 8;
}

static uint16_t get16(const uint8_t *b)
{
    return (uint16_t)(b[0] | (b[1] << 8));
}

static uint32_t get32(const uint8_t *b)
{
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

uint16_t pkt_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

bool utf8_valid(const char *str, size_t len)
{
    const uint8_t *s = (const uint8_t *)str;
    size_t i = 0;
    while (i < len) {
        uint8_t c = s[i];
        size_t n;
        uint32_t cp;
        if (c < 0x80) {
            i++;
            continue;
        } else if ((c & 0xE0) == 0xC0) {
            n = 1; cp = c & 0x1F;
        } else if ((c & 0xF0) == 0xE0) {
            n = 2; cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            n = 3; cp = c & 0x07;
        } else {
            return false;
        }
        if (i + n >= len) {
            return false; /* truncated sequence */
        }
        for (size_t k = 1; k <= n; k++) {
            if ((s[i + k] & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (s[i + k] & 0x3F);
        }
        /* reject overlong encodings, surrogates and out-of-range code points */
        if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000) ||
            (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) {
            return false;
        }
        i += n + 1;
    }
    return true;
}

size_t utf8_clip(const char *s, size_t max_bytes)
{
    size_t len = strlen(s);
    if (len <= max_bytes) {
        return len;
    }
    size_t n = max_bytes;
    /* back up over continuation bytes so we cut before a lead byte */
    while (n > 0 && ((uint8_t)s[n] & 0xC0) == 0x80) {
        n--;
    }
    return n;
}

size_t text_sanitize(char *s)
{
    size_t len = strlen(s);
    for (size_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)s[i];
        if (c < 0x20 || c == 0x7F) {
            s[i] = ' ';
        }
    }
    size_t start = 0;
    while (start < len && s[start] == ' ') {
        start++;
    }
    while (len > start && s[len - 1] == ' ') {
        len--;
    }
    memmove(s, s + start, len - start);
    s[len - start] = '\0';
    return len - start;
}

size_t pkt_encode(const packet_t *p, uint8_t *buf, size_t cap)
{
    size_t n = PKT_HDR_LEN;
    size_t name_len = 0, text_len = 0;

    switch (p->type) {
    case PKT_TYPE_MSG:
        name_len = strnlen(p->name, PKT_NAME_MAX + 1);
        text_len = strnlen(p->text, PKT_TEXT_MAX + 1);
        if (name_len > PKT_NAME_MAX || text_len == 0 || text_len > PKT_TEXT_MAX) {
            return 0;
        }
        n += 2 + name_len + text_len;
        break;
    case PKT_TYPE_ACK:
        n += 4;
        break;
    case PKT_TYPE_HELLO:
        break;
    case PKT_TYPE_CFG:
        n += PKT_CFG_BODY;
        break;
    default:
        return 0;
    }
    n += PKT_CRC_LEN;
    if (n > cap) {
        return 0;
    }

    buf[0] = PKT_MAGIC0;
    buf[1] = PKT_MAGIC1;
    buf[2] = (PKT_VERSION << 4) | (p->type & 0x0F);
    buf[3] = p->flags;
    put32(&buf[4], p->src);
    put32(&buf[8], p->id);
    size_t o = PKT_HDR_LEN;
    if (p->type == PKT_TYPE_MSG) {
        buf[o++] = (uint8_t)name_len;
        buf[o++] = (uint8_t)text_len;
        memcpy(&buf[o], p->name, name_len);
        o += name_len;
        memcpy(&buf[o], p->text, text_len);
        o += text_len;
    } else if (p->type == PKT_TYPE_ACK) {
        put32(&buf[o], p->ack_dst);
        o += 4;
    } else if (p->type == PKT_TYPE_CFG) {
        uint32_t t = p->cfg_time_ms / 10;
        t = t > 0xFFFF ? 0xFFFF : t;
        buf[o++] = p->cfg_stage;
        buf[o++] = p->cfg_sf;
        put16(&buf[o], (uint16_t)(p->cfg_bw_hz / 100));
        put16(&buf[o + 2], (uint16_t)t);
        o += 4;
    }
    uint16_t crc = pkt_crc16(buf, o);
    buf[o++] = crc & 0xFF;
    buf[o++] = crc >> 8;
    return o;
}

pkt_err_t pkt_decode(const uint8_t *buf, size_t len, packet_t *out)
{
    memset(out, 0, sizeof(*out));
    if (len < PKT_HDR_LEN + PKT_CRC_LEN) {
        return PKT_ERR_SHORT;
    }
    if (buf[0] != PKT_MAGIC0 || buf[1] != PKT_MAGIC1) {
        return PKT_ERR_MAGIC;
    }
    if ((buf[2] >> 4) != PKT_VERSION) {
        return PKT_ERR_VERSION;
    }
    out->type = buf[2] & 0x0F;
    out->flags = buf[3];
    out->src = get32(&buf[4]);
    out->id = get32(&buf[8]);

    size_t expect;
    switch (out->type) {
    case PKT_TYPE_MSG:
        if (len < PKT_HDR_LEN + 2 + PKT_CRC_LEN) {
            return PKT_ERR_LENGTH;
        }
        if (buf[12] > PKT_NAME_MAX || buf[13] == 0 || buf[13] > PKT_TEXT_MAX) {
            return PKT_ERR_LENGTH;
        }
        expect = PKT_HDR_LEN + 2 + buf[12] + buf[13] + PKT_CRC_LEN;
        break;
    case PKT_TYPE_ACK:
        expect = PKT_HDR_LEN + 4 + PKT_CRC_LEN;
        break;
    case PKT_TYPE_HELLO:
        expect = PKT_HDR_LEN + PKT_CRC_LEN;
        break;
    case PKT_TYPE_CFG:
        expect = PKT_HDR_LEN + PKT_CFG_BODY + PKT_CRC_LEN;
        break;
    default:
        return PKT_ERR_TYPE;
    }
    if (len != expect) {
        return PKT_ERR_LENGTH;
    }
    uint16_t crc = buf[len - 2] | (buf[len - 1] << 8);
    if (crc != pkt_crc16(buf, len - 2)) {
        return PKT_ERR_CRC;
    }
    if (out->src == 0) {
        return PKT_ERR_CONTENT;
    }

    if (out->type == PKT_TYPE_MSG) {
        size_t nl = buf[12], tl = buf[13];
        const char *name = (const char *)&buf[14];
        const char *text = name + nl;
        if (!utf8_valid(name, nl) || !utf8_valid(text, tl)) {
            return PKT_ERR_CONTENT;
        }
        memcpy(out->name, name, nl);
        out->name[nl] = '\0';
        memcpy(out->text, text, tl);
        out->text[tl] = '\0';
        if (memchr(out->text, '\0', tl) || memchr(out->name, '\0', nl)) {
            return PKT_ERR_CONTENT; /* embedded NUL */
        }
        text_sanitize(out->name);
        if (text_sanitize(out->text) == 0) {
            return PKT_ERR_CONTENT;
        }
    } else if (out->type == PKT_TYPE_ACK) {
        out->ack_dst = get32(&buf[12]);
    } else if (out->type == PKT_TYPE_CFG) {
        out->cfg_stage = buf[12];
        out->cfg_sf = buf[13];
        out->cfg_bw_hz = get16(&buf[14]) * 100u;
        out->cfg_time_ms = get16(&buf[16]) * 10u;
    }
    return PKT_OK;
}

const char *pkt_err_str(pkt_err_t e)
{
    switch (e) {
    case PKT_OK:          return "ok";
    case PKT_ERR_SHORT:   return "too short";
    case PKT_ERR_MAGIC:   return "bad magic (foreign LoRa traffic)";
    case PKT_ERR_VERSION: return "unsupported version";
    case PKT_ERR_TYPE:    return "unknown type";
    case PKT_ERR_LENGTH:  return "length mismatch";
    case PKT_ERR_CRC:     return "CRC mismatch";
    case PKT_ERR_CONTENT: return "invalid content";
    }
    return "?";
}

const char *pkt_type_str(uint8_t type)
{
    switch (type) {
    case PKT_TYPE_MSG:   return "MSG";
    case PKT_TYPE_ACK:   return "ACK";
    case PKT_TYPE_HELLO: return "HELLO";
    case PKT_TYPE_CFG:   return "CFG";
    }
    return "?";
}
