#include <string.h>
#include "morse_code.h"

const morse_char_t MORSE_TABLE[] = {
    {'A', ".-"},    {'B', "-..."},  {'C', "-.-."},  {'D', "-.."},   {'E', "."},     {'F', "..-."},
    {'G', "--."},   {'H', "...."},  {'I', ".."},    {'J', ".---"},  {'K', "-.-"},   {'L', ".-.."},
    {'M', "--"},    {'N', "-."},    {'O', "---"},   {'P', ".--."},  {'Q', "--.-"},  {'R', ".-."},
    {'S', "..."},   {'T', "-"},     {'U', "..-"},   {'V', "...-"},  {'W', ".--"},   {'X', "-..-"},
    {'Y', "-.--"},  {'Z', "--.."},
    {'0', "-----"}, {'1', ".----"}, {'2', "..---"}, {'3', "...--"}, {'4', "....-"},
    {'5', "....."}, {'6', "-...."}, {'7', "--..."}, {'8', "---.."}, {'9', "----."},
    {'.', ".-.-.-"}, {',', "--..--"}, {'?', "..--.."}, {'\'', ".----."}, {'!', "-.-.--"}, {'/', "-..-."},
    {'(', "-.--."}, {')', "-.--.-"}, {'&', ".-..."}, {':', "---..."}, {'=', "-...-"}, {'+', ".-.-."},
    {'-', "-....-"}, {'"', ".-..-."}, {'@', ".--.-."},
};
const int MORSE_TABLE_LEN = sizeof(MORSE_TABLE) / sizeof(MORSE_TABLE[0]);

const char *morse_code_of(char ch)
{
    if (ch >= 'a' && ch <= 'z') {
        ch -= 'a' - 'A';
    }
    for (int i = 0; i < MORSE_TABLE_LEN; i++) {
        if (MORSE_TABLE[i].ch == ch) {
            return MORSE_TABLE[i].code;
        }
    }
    return NULL;
}

/* Phone keyboards replace typed dots, dashes and quotes with typographic ones. Returns the
 * plain equivalent and the number of input bytes it stands for, or NULL. */
static const char *plain(const char *s, int *len)
{
    static const struct { const char *from, *to; } map[] = {
        {"\xE2\x80\xA6", "..."}, {"\xC2\xB7", "."}, {"\xE2\x80\xA2", "."},      /* … · • */
        {"\xE2\x80\x93", "-"}, {"\xE2\x80\x94", "-"}, {"\xE2\x88\x92", "-"},    /* – — − */
        {"\xE2\x80\x98", "'"}, {"\xE2\x80\x99", "'"},                           /* ‘ ’ */
        {"\xE2\x80\x9C", "\""}, {"\xE2\x80\x9D", "\""}, {"\xC2\xA0", " "},      /* “ ” nbsp */
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        size_t n = strlen(map[i].from);
        if (strncmp(s, map[i].from, n) == 0) {
            *len = (int)n;
            return map[i].to;
        }
    }
    return NULL;
}

/* One letter given as dots and dashes, 0 if there is no such letter */
static char letter_of(const char *code, size_t n)
{
    for (int i = 0; i < MORSE_TABLE_LEN; i++) {
        if (strlen(MORSE_TABLE[i].code) == n && strncmp(MORSE_TABLE[i].code, code, n) == 0) {
            return MORSE_TABLE[i].ch;
        }
    }
    return 0;
}

morse_err_t morse_prepare(const char *in, char *out, char bad[12])
{
    char s[4 * MORSE_UNITS_MAX / 5 + 1];    /* plain ASCII version of the input */
    size_t n = 0;
    bool is_code = false, is_text = false;
    out[0] = bad[0] = '\0';

    while (*in) {
        int len = 1;
        const char *p = plain(in, &len);
        char one[2] = { *in == '_' ? '-' : *in == '|' ? '/' : *in, '\0' };
        if (!p) {
            p = one;
            if ((unsigned char)*in >= 0x80) {
                while (((unsigned char)in[len] & 0xC0) == 0x80 && len < 4) {
                    len++;
                }
                memcpy(bad, in, (size_t)len);
                bad[len] = '\0';
                return MORSE_ERR_CHAR;
            }
        }
        if (n + strlen(p) >= sizeof(s)) {
            return MORSE_ERR_LONG;
        }
        for (; *p; p++) {
            s[n++] = (unsigned char)*p <= ' ' ? ' ' : *p;
            if (*p == '.' || *p == '-') {
                is_code = true;
            } else if ((unsigned char)*p > ' ' && *p != '/') {
                is_text = true;
            }
        }
        in += len;
    }
    s[n] = '\0';

    size_t w = 0, letters = 0;
    bool space = false;
    for (size_t i = 0; i < n;) {
        char c = s[i];
        size_t len = 1;
        if (c == ' ' || (is_code && !is_text && c == '/')) {
            /* typed code: one space between letters, a slash or several spaces between words */
            size_t k = 0;
            bool slash = false;
            while (i + k < n && (s[i + k] == ' ' || (is_code && !is_text && s[i + k] == '/'))) {
                slash |= s[i + k++] == '/';
            }
            space = is_text || !is_code || slash || k > 2;
            i += k;
            continue;
        }
        if (is_code && !is_text) {
            len = strcspn(&s[i], " /");
            c = letter_of(&s[i], len);
            if (!c) {
                strncat(bad, &s[i], len < 10 ? len : 10);
                return MORSE_ERR_CODE;
            }
        } else if (c >= 'a' && c <= 'z') {
            c -= 'a' - 'A';
        }
        if (!morse_code_of(c)) {
            bad[0] = c;
            bad[1] = '\0';
            return MORSE_ERR_CHAR;
        }
        if (w + 2 > MORSE_TEXT_MAX) {
            return MORSE_ERR_LONG;
        }
        if (space && w) {
            out[w++] = ' ';
        }
        out[w++] = c;
        out[w] = '\0';
        letters++;
        space = false;
        i += len;
    }
    if (letters < 2) {
        return letters ? MORSE_ERR_SHORT : MORSE_ERR_EMPTY;
    }
    morse_pattern_t p;
    return morse_encode(out, MORSE_UNITS_MAX, &p) ? MORSE_OK : MORSE_ERR_LONG;
}

bool morse_encode(const char *text, unsigned max_units, morse_pattern_t *out)
{
    memset(out, 0, sizeof(*out));
    if (max_units > MORSE_UNITS_MAX) {
        max_units = MORSE_UNITS_MAX;
    }
    bool space = false;
    for (; *text; text++) {
        const char *code = morse_code_of(*text);
        if (!code) {
            space |= *text == ' ';
            continue;
        }
        unsigned len = 0;
        for (const char *c = code; *c; c++) {
            len += *c == '-' ? 4 : 2;
        }
        unsigned at = out->units ? out->units + (space ? MORSE_WORD_GAP : MORSE_LETTER_GAP) : 0;
        if (at + len - 1 > max_units) {
            return false;
        }
        for (const char *c = code; *c; c++) {
            for (int i = *c == '-' ? 3 : 1; i > 0; i--, at++) {
                out->bits[at / 8] |= 1u << (at % 8);
            }
            at++;
        }
        out->units = (uint16_t)(at - 1);
        space = false;
    }
    return true;
}
