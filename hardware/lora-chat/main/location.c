#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "location.h"

static bool digit(char c)
{
    return c >= '0' && c <= '9';
}

/* A decimal number at s: -90.12345. Returns its length or 0. */
static size_t number(const char *s, double limit, char out[LOC_LEN])
{
    size_t n = s[0] == '-' || s[0] == '+' ? 1 : 0, whole = 0, dec = 0;
    while (digit(s[n + whole])) {
        whole++;
    }
    if (whole < 1 || whole > 3 || s[n + whole] != '.') {
        return 0;
    }
    n += whole + 1;
    while (digit(s[n + dec])) {
        dec++;
    }
    if (dec < 3) {
        return 0;
    }
    size_t keep = n + (dec > 5 ? 5 : dec), from = s[0] == '+' ? 1 : 0;
    memcpy(out, s + from, keep - from);
    out[keep - from] = '\0';
    double v = strtod(out, NULL);
    return v >= -limit && v <= limit ? n + dec : 0;
}

bool location_find(const char *text, char lat[LOC_LEN], char lon[LOC_LEN])
{
    for (const char *p = text; *p; p++) {
        if (p > text && (digit(p[-1]) || p[-1] == '.' || p[-1] == '-' || p[-1] == '+')) {
            continue;       /* in the middle of a number */
        }
        size_t n = number(p, 90, lat);
        if (!n) {
            continue;
        }
        const char *q = p + n;
        size_t sep = strspn(q, ", ");
        size_t m = sep ? number(q + sep, 180, lon) : 0;
        if (m && q[sep + m] != '.' && !digit(q[sep + m])) {
            return true;
        }
    }
    return false;
}
