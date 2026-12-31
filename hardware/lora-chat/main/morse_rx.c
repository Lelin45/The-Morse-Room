#include <math.h>
#include <string.h>
#include "morse_rx.h"

#define UB          MORSE_UNIT_BINS
#define CLIP_DB     20.0f       /* anything stronger counts as "clearly on": fading of strong
                                 * signals and short bursts of interference then do no harm */
#define LOUD_DB     20.0f       /* what is this far below a loud message is not part of it */
#define LOUD_BINS   (4 * UB)    /* a signal shorter than this in total does not count as loud */
#define STEADY_BINS (10 * UB)   /* Morse is never on for longer than 3 units */
#define STEADY_MAX  (90 * 1000 / MORSE_BIN_MS)

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* ------------------------------------------------------------------ detector */

void morse_det_init(morse_det_t *d)
{
    memset(d, 0, sizeof(*d));
    d->noise = d->level = -125.0f;
    d->sigma = 1.0f;
    d->learned = -2;
}

void morse_det_resume(morse_det_t *d)
{
    memset(d->hist, 0, sizeof(d->hist));
    d->sum4 = d->sum8 = d->sum24 = 0;
    d->steady = 0;
    d->key = d->rising = d->moved = false;
    d->top = -200;
    d->last_hit = d->n;
    if (d->state != MORSE_DET_LEARNING) {
        d->state = MORSE_DET_IDLE;
    }
}

static void relearn(morse_det_t *d)
{
    d->state = MORSE_DET_LEARNING;
    d->learned = -2;            /* skip units that are not completely recorded */
}

/* Noise level from 16 units, ignoring the strongest ones (somebody may be sending) */
static void learn(morse_det_t *d, float unit)
{
    int i = d->learned++;
    if (i < 0) {
        return;
    }
    for (; i > 0 && d->learn[i - 1] > unit; i--) {
        d->learn[i] = d->learn[i - 1];
    }
    d->learn[i] = unit;
    if (d->learned < 16) {
        return;
    }
    float m = 0, v = 0;
    for (i = 0; i < 6; i++) {
        m += d->learn[i] / 6;
    }
    for (i = 0; i < 6; i++) {
        v += (d->learn[i] - m) * (d->learn[i] - m) / 6;
    }
    d->sigma = clampf(1.5f * sqrtf(v), 0.4f, 2.0f);
    d->noise = m + 0.7f * d->sigma;     /* these are the lowest ones */
    d->var = d->sigma * d->sigma;
    d->fast = 60 * 1000 / MORSE_UNIT_MS;
    morse_det_resume(d);
    d->state = MORSE_DET_IDLE;
}

/* Follow how loud the message is. The value climbs slowly, so a short burst of something else
 * does not hide a weak message. Returns the level below which everything is silence. */
static float follow_loudness(morse_det_t *d, uint32_t n, float v)
{
    if (d->state != MORSE_DET_MESSAGE && d->state != MORSE_DET_PAUSE && d->state != MORSE_DET_STEADY) {
        d->top = -200;
        d->rising = d->moved = false;
        return -200;
    }
    if (d->top < d->noise) {
        d->top = d->noise;
    }
    if (v > d->top + 15 && !d->rising) {
        d->rising = true;
        d->moved = false;
        d->onset = n;
    } else if (v > d->top - 3 && v < d->top + 3) {
        d->rising = false;
    }
    d->top += clampf(v - d->top, 0, 1);
    float floor_dbm = d->top - LOUD_DB;
    if (d->rising && !d->moved && floor_dbm > d->noise + 3) {
        /* Much louder than what was recorded so far: the message starts here */
        uint32_t back = (MORSE_PRE_UNITS + 3) * UB, start = d->onset > back ? d->onset - back : 0;
        d->moved = true;
        d->steady = 0;
        d->state = MORSE_DET_MESSAGE;
        if ((int32_t)(start - d->start) > 0) {
            d->start = start;
        }
    }
    return floor_dbm;
}

bool morse_det_push(morse_det_t *d, int16_t cdbm)
{
    float v = cdbm / 100.0f;
    uint32_t n = d->n++;

    float *r = &d->raw[n % UB];
    d->sumraw += v - *r;
    *r = v;
    if (n % UB == UB - 1) {         /* start again from exact values now and then: no rounding drift */
        d->sumraw = 0;
        for (int i = 0; i < UB; i++) {
            d->sumraw += d->raw[i];
        }
        d->level = d->sumraw / UB;
    }
    if (d->state == MORSE_DET_LEARNING) {
        d->key = false;
        if (n % UB == UB - 1) {
            learn(d, d->level);
        }
        return false;
    }

    float silent = follow_loudness(d, n, v);
    float x = clampf(v - fmaxf(d->noise, silent), -CLIP_DB, CLIP_DB);
    unsigned len = 3 * UB, pos = n % len;
    d->sum4 += x - d->hist[(pos + len - UB / 2) % len];
    d->sum8 += x - d->hist[(pos + len - UB) % len];
    d->sum24 += x - d->hist[pos];
    d->hist[pos] = x;
    if (pos == len - 1) {
        d->sum4 = d->sum8 = d->sum24 = 0;
        for (unsigned i = 0; i < len; i++) {
            d->sum24 += d->hist[i];
            d->sum8 += i >= len - UB ? d->hist[i] : 0;
            d->sum4 += i >= len - UB / 2 ? d->hist[i] : 0;
        }
    }
    float m4 = d->sum4 / (UB / 2), m8 = d->sum8 / UB, m24 = d->sum24 / len;
    float t8 = fmaxf(4.5f * d->sigma, 1.2f), t24 = fmaxf(3.0f * d->sigma, 0.9f);
    bool hit = m8 > t8 || m24 > t24;
    float tk = fmaxf(6.5f * d->sigma, 4.0f);
    d->key = d->key ? m4 > tk * 0.6f : m4 > tk;

    d->steady = m4 > t8 ? d->steady + 1 : 0;        /* half a unit: fits into the shortest pause */
    if (hit) {
        d->last_hit = n;
    }
    uint32_t quiet = n - d->last_hit;

    switch (d->state) {
    case MORSE_DET_LEARNING:
        break;
    case MORSE_DET_IDLE:
        if (hit) {
            d->state = MORSE_DET_MESSAGE;
            uint32_t back = (MORSE_PRE_UNITS + 3) * UB;
            d->start = n > back ? n - back : 0;
        } else if (n % UB == UB - 1 && m8 < -5 * d->sigma - 3) {
            relearn(d);                     /* suddenly much quieter: it was not noise that was measured */
        } else if (n % UB == UB - 1) {
            float e = m8;                   /* deviation of this unit from the noise level */
            d->noise += e * (d->fast > 0 ? 1 / 16.0f : 1 / 32.0f);     /* settle quickly in the first minute */
            d->fast -= d->fast > 0;
            d->var += (e * e - d->var) / 64;
            d->sigma = clampf(sqrtf(d->var), 0.3f, 3.0f);
        }
        break;
    case MORSE_DET_MESSAGE:
    case MORSE_DET_PAUSE:
        d->state = quiet > (MORSE_COPY_GAP - 5) * UB ? MORSE_DET_PAUSE : MORSE_DET_MESSAGE;
        if (d->steady > STEADY_BINS) {
            d->state = MORSE_DET_STEADY;
            d->steady_since = n;
        } else if (quiet >= MORSE_END_UNITS * UB || n - d->start >= MORSE_REC_BINS - 1) {
            d->end = n + 1;
            d->state = MORSE_DET_IDLE;
            return true;
        }
        break;
    case MORSE_DET_STEADY:
        if (quiet > 8 * UB) {
            d->state = MORSE_DET_IDLE;
        } else if (n - d->steady_since > STEADY_MAX) {
            relearn(d);                     /* permanent signal: this is the new noise level */
        }
        break;
    }
    return false;
}

/* ------------------------------------------------------------------ decoder */

#define N           MORSE_REC_UNITS
#define NONE        (-1e9f)
/* Limits for the evidence of one unit. A beep often gets lost in a fade, but something else
 * rarely looks like a beep, so silence counts for less than a beep does. */
#define LLR_ON      5.0f
#define LLR_OFF     3.0f
#define P_LETTER    4.0f        /* what every letter has to be worth (1 of 26), so that a letter with a
                                 * damaged beep is not read as two or three short ones */
#define P_DIGIT     4.6f        /* the same for the rarer digits and signs */
#define P_SIGN      6.0f
#define P_WORD      0.7f        /* word gaps are rarer than letter gaps */
#define UNSURE      4.0f        /* '?' when another reading is almost as good (e^4 = 55 : 1) */

static float s_u[N], s_x[N];                    /* per unit: average, evidence for "on" */
static float s_sum[N + 1];                      /* s_sum[i] = s_y[0] + ... + s_y[i-1] */
static float s_from[N + 1], s_to[N + 1], s_tail[N + 1], s_b[N + 1];
static uint8_t s_pick[N + 1], s_gap[N + 1];

typedef struct {
    uint8_t len, n;                 /* units; number of beeps */
    uint8_t at[6], w[6];            /* where each beep starts and how long it is */
    float prior;
} shape_t;

static shape_t s_shape[64];
static int s_shapes;

static void shapes_init(void)
{
    for (int i = 0; i < MORSE_TABLE_LEN; i++) {
        shape_t *s = &s_shape[i];
        char c = MORSE_TABLE[i].ch;
        s->prior = c >= 'A' && c <= 'Z' ? -P_LETTER : c >= '0' && c <= '9' ? -P_DIGIT : -P_SIGN;
        unsigned at = 0;
        for (const char *p = MORSE_TABLE[i].code; *p; p++) {
            s->at[s->n] = (uint8_t)at;
            s->w[s->n] = *p == '-' ? 3 : 1;
            at += s->w[s->n++] + 1;
        }
        s->len = (uint8_t)(at - 1);
    }
    s_shapes = MORSE_TABLE_LEN;
}

/* Evidence for letter i starting at unit t: units that should be on minus those that should be off */
static float letter_score(int i, int t)
{
    const shape_t *s = &s_shape[i];
    float on = 0;
    for (int k = 0; k < s->n; k++) {
        int a = t + s->at[k];
        on += s_sum[a + s->w[k]] - s_sum[a];
    }
    return 2 * on - (s_sum[t + s->len] - s_sum[t]) + s->prior;
}

static float silence(int a, int b)
{
    return s_sum[a] - s_sum[b];
}

/* Find the best text for the evidence in s_sum[0..n]. Everything before the first and after
 * the last letter is silence. */
static float best_text(int n, float unsure, morse_result_t *out)
{
    /* s_b[t]: best score of [t, n) if a letter starts at t */
    for (int t = n; t >= 0; t--) {
        s_b[t] = NONE;
        s_pick[t] = 0;
        s_tail[t] = silence(t, n);          /* [t, n) after a letter that ended at t */
        s_gap[t] = 0;
        if (t + MORSE_LETTER_GAP <= n && silence(t, t + MORSE_LETTER_GAP) + s_b[t + MORSE_LETTER_GAP] > s_tail[t]) {
            s_tail[t] = silence(t, t + MORSE_LETTER_GAP) + s_b[t + MORSE_LETTER_GAP];
            s_gap[t] = MORSE_LETTER_GAP;
        }
        if (t + MORSE_WORD_GAP <= n &&
            silence(t, t + MORSE_WORD_GAP) + s_b[t + MORSE_WORD_GAP] - P_WORD > s_tail[t]) {
            s_tail[t] = silence(t, t + MORSE_WORD_GAP) + s_b[t + MORSE_WORD_GAP] - P_WORD;
            s_gap[t] = MORSE_WORD_GAP;
        }
        if (t == n || s_sum[t + 1] - s_sum[t] < -1.9f * LLR_OFF) {
            continue;                       /* every letter starts with a beep */
        }
        for (int i = 0; i < s_shapes; i++) {
            if (t + s_shape[i].len <= n) {
                float v = letter_score(i, t) + s_tail[t + s_shape[i].len];
                if (v > s_b[t]) {
                    s_b[t] = v;
                    s_pick[t] = (uint8_t)i;
                }
            }
        }
    }
    int first = -1;
    float best = NONE;
    for (int t = 0; t < n; t++) {
        if (silence(0, t) + s_b[t] > best) {
            best = silence(0, t) + s_b[t];
            first = t;
        }
    }
    out->letters = out->unsure = 0;
    out->text[0] = '\0';
    out->evidence = best - silence(0, n);
    if (first < 0 || best <= NONE / 2) {
        return NONE;
    }

    /* s_from[t]: best score of [0, t) if a letter starts at t; s_to[t]: if one ended at t */
    for (int t = 0; t <= n; t++) {
        s_from[t] = silence(0, t);
        s_to[t] = NONE;
    }
    for (int t = 0; t <= n; t++) {
        if (t >= MORSE_LETTER_GAP) {
            s_from[t] = fmaxf(s_from[t], s_to[t - MORSE_LETTER_GAP] + silence(t - MORSE_LETTER_GAP, t));
        }
        if (t >= MORSE_WORD_GAP) {
            s_from[t] = fmaxf(s_from[t], s_to[t - MORSE_WORD_GAP] + silence(t - MORSE_WORD_GAP, t) - P_WORD);
        }
        if (t == n || s_b[t] <= NONE / 2) {
            continue;
        }
        for (int i = 0; i < s_shapes; i++) {
            int e = t + s_shape[i].len;
            if (e <= n) {
                s_to[e] = fmaxf(s_to[e], s_from[t] + letter_score(i, t));
            }
        }
    }

    size_t w = 0;
    for (int t = first; w + 1 < sizeof(out->text);) {
        const shape_t *s = &s_shape[s_pick[t]];
        int e = t + s->len;
        /* The best complete reading that has something else in this place */
        float alt = NONE;
        for (int a = t - MORSE_CHAR_UNITS > 0 ? t - MORSE_CHAR_UNITS : 0; a < e; a++) {
            if (s_b[a] <= NONE / 2) {
                continue;
            }
            for (int i = 0; i < s_shapes; i++) {
                int ae = a + s_shape[i].len;
                if (ae > t && ae <= n && !(a == t && i == s_pick[t])) {
                    alt = fmaxf(alt, s_from[a] + letter_score(i, a) + s_tail[ae]);
                }
            }
        }
        for (int a = e; a <= n && a < e + MORSE_CHAR_UNITS; a++) {      /* the text starts later */
            alt = fmaxf(alt, silence(0, a) + s_b[a]);
        }
        for (int a = t; a > 0 && a > t - MORSE_CHAR_UNITS; a--) {       /* or ends before, or has a gap here */
            alt = fmaxf(alt, s_to[a] + silence(a, n));
            if (a + MORSE_WORD_GAP <= n && a + MORSE_WORD_GAP >= e) {
                alt = fmaxf(alt, s_to[a] + silence(a, a + MORSE_WORD_GAP) + s_b[a + MORSE_WORD_GAP] - P_WORD);
            }
        }
        bool sure = best - alt >= unsure;
        out->text[w++] = sure ? MORSE_TABLE[s_pick[t]].ch : '?';
        out->letters++;
        out->unsure += !sure;
        if (!s_gap[e]) {
            break;
        }
        if (s_gap[e] == MORSE_WORD_GAP && w + 2 < sizeof(out->text)) {
            out->text[w++] = ' ';
        }
        t = e + s_gap[e];
    }
    out->text[w] = '\0';
    return best;
}

/* Where do the two copies start? Looks for a pattern that comes twice with MORSE_COPY_GAP of
 * silence in between and nothing else around it. s_sum must hold the sums of s_x. */
static bool find_copies(int n, int *start, int *period)
{
    int lo = 0;
    while (lo < n && s_x[lo] < LLR_ON / 3) {
        lo++;
    }
    lo = lo > 8 ? lo - 8 : 0;
    float best = NONE;
    for (int p = 5 + MORSE_COPY_GAP; p < n; p++) {
        int len = p - MORSE_COPY_GAP;
        for (int a = lo; a < lo + 40 && a + p + len <= n; a++) {
            if (s_x[a] + s_x[a + p] <= 0 || s_x[a + len - 1] + s_x[a + p + len - 1] <= 0) {
                continue;           /* a message starts and ends with a beep */
            }
            float r = -(s_sum[n] - (s_sum[a + len] - s_sum[a]) - (s_sum[a + p + len] - s_sum[a + p]));
            for (int j = 0; j < len; j++) {
                r += fabsf(s_x[a + j] + s_x[a + p + j]);
            }
            if (r > best) {
                best = r;
                *start = a;
                *period = p;
            }
        }
    }
    if (best <= NONE / 2) {
        return false;
    }
    float same = 0, all = 0;
    for (int j = 0; j < *period - MORSE_COPY_GAP; j++) {
        float v = s_x[*start + j] * s_x[*start + *period + j];
        same += v;
        all += fabsf(v);
    }
    return all > 0 && same > 0.4f * all;
}

static void sum_up(const float *x, const float *x2, int n)
{
    s_sum[0] = 0;
    for (int i = 0; i < n; i++) {
        s_sum[i + 1] = s_sum[i] + clampf(x[i] + (x2 ? x2[i] : 0), -2 * LLR_OFF, 1.5f * LLR_ON);
    }
}

/* The level that is reached for LOUD_BINS in total */
static float loudness(const int16_t *ring, size_t ring_len, uint32_t start, size_t nbins)
{
    static uint16_t hist[160];                  /* -159..0 dBm */
    memset(hist, 0, sizeof(hist));
    for (size_t i = 0; i < nbins; i++) {
        hist[(int)clampf(-ring[(start + (uint32_t)i) % ring_len] / 100.0f, 0, 159)]++;
    }
    int sum = 0;
    for (int l = 0; l < 160; l++) {
        sum += hist[l];
        if (sum >= LOUD_BINS) {
            return -l - 0.5f;
        }
    }
    return -160;
}

bool morse_decode(const int16_t *ring, size_t ring_len, uint32_t start, size_t nbins,
                  float noise, float sigma, bool live, morse_result_t *out)
{
    if (!s_shapes) {
        shapes_init();
    }
    memset(out, 0, sizeof(*out));
    int n = (int)(nbins / UB) - 1;
    if (n > N) {
        n = N;
    }
    if (n < 5) {
        return false;
    }
    const float real_noise = noise;
    noise = fmaxf(noise, loudness(ring, ring_len, start, nbins) - LOUD_DB) * 100;
#define BIN(i) (ring[(start + (uint32_t)(i)) % ring_len])
#define VAL(i) clampf(BIN(i) - noise, -100 * CLIP_DB, 100 * CLIP_DB)

    /* The sender switches on a fixed grid: find its phase. On the right one the units are
     * either all beep or all noise, so they differ the most from each other. */
    int phase = 0;
    float top = -1;
    for (int p = 0; p < UB; p++) {
        float m = 0, v = 0;
        for (int k = 0; k < n; k++) {
            float u = 0;
            for (int i = 0; i < UB; i++) {
                u += VAL(p + k * UB + i);
            }
            u /= 100 * UB;
            m += u;
            v += u * u;
        }
        v -= m * m / n;
        if (v > top) {
            top = v;
            phase = p;
        }
    }
    float hi = -CLIP_DB;
    for (int k = 0; k < n; k++) {
        s_u[k] = 0;
        for (int i = 0; i < UB; i++) {
            s_u[k] += VAL(phase + k * UB + i);
        }
        s_u[k] /= 100 * UB;
        hi = fmaxf(hi, s_u[k]);
    }

    /* Level of "on" and "off", then the evidence of every unit */
    float on = hi, off = 0, var = 0;
    for (int it = 0; it < 12; it++) {
        float so = 0, sf = 0, mid = (on + off) / 2;
        int no = 0, nf = 0;
        var = 0;
        for (int k = 0; k < n; k++) {
            if (s_u[k] > mid) {
                so += s_u[k];
                no++;
                var += (s_u[k] - on) * (s_u[k] - on);
            } else {
                sf += s_u[k];
                nf++;
                var += (s_u[k] - off) * (s_u[k] - off);
            }
        }
        on = no ? so / no : on;
        off = nf ? sf / nf : off;
    }
    var /= n;
    float d = on - off;
    if (d < 1.0f) {
        return false;
    }
    var = fmaxf(var, sigma * sigma);
    var = fmaxf(var, 0.25f);
    float level = 0;
    int nlevel = 0;
    for (int k = 0; k < n; k++) {
        s_x[k] = clampf((s_u[k] - (on + off) / 2) * d / var, -LLR_OFF, LLR_ON);
        if (s_u[k] > (on + off) / 2) {
            for (int i = 0; i < UB; i++) {
                level += BIN(phase + k * UB + i) / (100.0f * UB);
            }
            nlevel++;
        }
    }
    out->level = nlevel ? level / nlevel : 0;
    out->snr = out->level - (noise > real_noise * 100 ? real_noise : real_noise + off);

    int a = 0, p = 0;
    sum_up(s_x, NULL, n);
    if (!live && find_copies(n, &a, &p)) {
        a = a > 4 ? a - 4 : 0;
        int len = p < n - a - p ? p : n - a - p;    /* first copy, with some silence around it */
        out->copies = 2;
        /* What each copy says on its own (-1: no '?' marks), then both together */
        static morse_result_t one, two;
        sum_up(&s_x[a], NULL, len);
        best_text(len, -1, &one);
        sum_up(&s_x[a + p], NULL, len);
        best_text(len, -1, &two);
        out->match = strcmp(one.text, two.text) == 0;
        sum_up(&s_x[a], &s_x[a + p], len);
        best_text(len, UNSURE, out);
        out->match = out->match && strcmp(one.text, out->text) == 0;
    } else {
        out->copies = 1;
        best_text(n, UNSURE, out);
    }
    if (out->letters == 0) {
        return false;
    }
    /* Chance patterns in noise and interference bursts: rare letters, little evidence */
    float need = out->copies == 2 ? 50.0f : 80.0f;
    return out->evidence >= (live ? 20.0f : need) && out->unsure * 2 <= out->letters &&
           (out->letters >= 2 || live);
}
