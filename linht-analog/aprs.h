/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * APRS on the FM discriminator of linht-analog: AFSK 1200 bit/s (Bell 202,
 * mark 1200 Hz, space 2200 Hz), NRZI, HDLC with its FCS, AX.25 UI frames
 * and their APRS information. Header only, no hardware: the discriminator
 * samples (any rate, about 25 kS/s here) in, packets out.
 *
 * - Mark and space each by a quadrature correlator over one bit, each
 *   normalised by its own envelope: transmitters often send one tone up to
 *   6 dB louder than the other (pre-emphasis, "twist").
 * - The bit clock: a digital PLL that sets back at each change of the
 *   tones (as Dire Wolf does), the bits sampled when it wraps.
 * - The packet as TNC2 text (SRC>DST,PATH*:info), and from the information
 *   field: positions (uncompressed, compressed, Mic-E, objects), status,
 *   messages. The formats are those of the APRS Protocol Reference 1.0.1.
 */
#ifndef APRS_H
#define APRS_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APRS_BAUD 1200
#define APRS_MAX_FRAME 330 /* AX.25: 2 + 8 addresses, 256 bytes of information, FCS */
#define APRS_WIN_MAX 64     /* samples of one bit at most (53 kS/s) */

struct aprs_pkt {
    char tnc2[400];       /* SRC>DST,PATH*:info */
    char src[10];
    bool pos;             /* a position (or an object's) */
    double lat, lon;      /* degrees, north and east positive */
    char sym_table, sym_code;
    char object[10];      /* an object's name, else "" */
    bool msg;             /* a message */
    char msg_to[10], msg_id[6];
    char text[260];       /* the comment, status or message text */
};

typedef void (*aprs_cb)(void *user, const struct aprs_pkt *p);

struct aprs {
    aprs_cb cb;
    void *user;
    /* correlators: the products of the last bit's samples */
    int win, pos;
    float mi[APRS_WIN_MAX], mq[APRS_WIN_MAX], si[APRS_WIN_MAX], sq[APRS_WIN_MAX];
    float smi, smq, ssi, ssq;
    float om_c, om_s, os_c, os_s; /* the two tones as rotating phasors */
    float rm_c, rm_s, rs_c, rs_s; /* their steps per sample */
    unsigned renorm;
    float env_m, env_s; /* envelopes of the two tones */
    /* bit clock */
    int32_t pll;
    uint32_t step;
    int last_d, last_bit;
    /* HDLC */
    uint8_t frame[APRS_MAX_FRAME];
    int nbits, ones;
    bool in_frame;
    unsigned frames, bad_fcs;
};

static inline void aprs_init(struct aprs *a, double fs, aprs_cb cb, void *user)
{
    memset(a, 0, sizeof(*a));
    a->cb = cb;
    a->user = user;
    a->win = (int)lround(fs / APRS_BAUD);
    if (a->win > APRS_WIN_MAX)
        a->win = APRS_WIN_MAX;
    a->rm_c = (float)cos(2 * M_PI * 1200 / fs);
    a->rm_s = (float)sin(2 * M_PI * 1200 / fs);
    a->rs_c = (float)cos(2 * M_PI * 2200 / fs);
    a->rs_s = (float)sin(2 * M_PI * 2200 / fs);
    a->om_c = a->os_c = 1;
    a->step = (uint32_t)lround(4294967296.0 * APRS_BAUD / fs);
    a->env_m = a->env_s = 1e-6f;
}

/* ---- CRC of HDLC (X.25): init 0xFFFF, reflected 0x1021, inverted ---- */
static inline uint16_t aprs_fcs(const uint8_t *d, int n)
{
    uint16_t c = 0xFFFF;
    for (int i = 0; i < n; i++) {
        c ^= d[i];
        for (int b = 0; b < 8; b++)
            c = (c & 1) ? (uint16_t)((c >> 1) ^ 0x8408) : (uint16_t)(c >> 1);
    }
    return (uint16_t)~c;
}

/* ---- the information field ---- */

/* "DDMM.mmN" (8) and "DDDMM.mmE" (9), spaces of ambiguity as 0 */
static inline bool aprs_ll(const char *s, int deg_digits, char pos_c, char neg_c, double *v)
{
    char b[12];
    int n = deg_digits + 5;
    memcpy(b, s, (size_t)n);
    b[n] = '\0';
    for (int i = 0; i < n; i++)
        if (b[i] == ' ')
            b[i] = '0';
    if (b[deg_digits + 2] != '.')
        return false;
    for (int i = 0; i < n; i++)
        if (i != deg_digits + 2 && (b[i] < '0' || b[i] > '9'))
            return false;
    char hemi = s[n];
    if (hemi != pos_c && hemi != neg_c)
        return false;
    double d = 0;
    for (int i = 0; i < deg_digits; i++)
        d = d * 10 + (b[i] - '0');
    double m = atof(b + deg_digits);
    *v = (d + m / 60) * (hemi == neg_c ? -1 : 1);
    return true;
}

/* a position at s (uncompressed or compressed): characters used, 0 none */
static inline int aprs_position(const char *s, int len, struct aprs_pkt *p)
{
    if (len >= 19 && s[4] == '.' && aprs_ll(s, 2, 'N', 'S', &p->lat) && aprs_ll(s + 9, 3, 'E', 'W', &p->lon)) {
        p->sym_table = s[8];
        p->sym_code = s[18];
        p->pos = p->lat >= -90 && p->lat <= 90 && p->lon >= -180 && p->lon <= 180;
        return p->pos ? 19 : 0;
    }
    /* compressed: table, 4 + 4 base-91 characters, code, cs, T */
    if (len >= 13 && (s[0] == '/' || s[0] == '\\' || (s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'j'))) {
        long y = 0, x = 0;
        for (int i = 1; i <= 8; i++)
            if (s[i] < 33 || s[i] > 124)
                return 0;
        for (int i = 1; i <= 4; i++)
            y = y * 91 + (s[i] - 33);
        for (int i = 5; i <= 8; i++)
            x = x * 91 + (s[i] - 33);
        p->lat = 90 - y / 380926.0;
        p->lon = -180 + x / 190463.0;
        p->sym_table = s[0];
        p->sym_code = s[9];
        p->pos = p->lat >= -90 && p->lat <= 90 && p->lon >= -180 && p->lon <= 180;
        return p->pos ? 13 : 0;
    }
    return 0;
}

static inline void aprs_text(struct aprs_pkt *p, const char *s, int n)
{
    if (n < 0)
        n = 0;
    if (n > (int)sizeof(p->text) - 1)
        n = (int)sizeof(p->text) - 1;
    memcpy(p->text, s, (size_t)n);
    p->text[n] = '\0';
    while (n > 0 && (p->text[n - 1] == ' ' || p->text[n - 1] == '\r' || p->text[n - 1] == '\n'))
        p->text[--n] = '\0';
}

/* Mic-E: latitude and message bits in the destination, the rest in info */
static inline void aprs_mic_e(const char *dst, const char *s, int len, struct aprs_pkt *p)
{
    char d[7];
    double lat;
    int deg, lon_d, lon_m, lon_h;

    if (len < 9 || strlen(dst) < 6)
        return;
    for (int i = 0; i < 6; i++) {
        char c = dst[i];
        if (c >= '0' && c <= '9')
            d[i] = c;
        else if (c >= 'A' && c <= 'J')
            d[i] = (char)('0' + c - 'A');
        else if (c >= 'P' && c <= 'Y')
            d[i] = (char)('0' + c - 'P');
        else if (c == 'K' || c == 'L' || c == 'Z')
            d[i] = '0'; /* a digit left out (ambiguity) */
        else
            return;
    }
    deg = (d[0] - '0') * 10 + (d[1] - '0');
    lat = deg + ((d[2] - '0') * 10 + (d[3] - '0') + ((d[4] - '0') * 10 + (d[5] - '0')) / 100.0) / 60;
    if (!(dst[3] >= 'P' && dst[3] <= 'Z'))
        lat = -lat; /* north: P to Z in the 4th character */
    lon_d = (unsigned char)s[1] - 28;
    if (dst[4] >= 'P' && dst[4] <= 'Z')
        lon_d += 100;
    if (lon_d >= 180 && lon_d <= 189)
        lon_d -= 80;
    else if (lon_d >= 190 && lon_d <= 199)
        lon_d -= 190;
    lon_m = (unsigned char)s[2] - 28;
    if (lon_m >= 60)
        lon_m -= 60;
    lon_h = (unsigned char)s[3] - 28;
    double lon = lon_d + (lon_m + lon_h / 100.0) / 60;
    if (dst[5] >= 'P' && dst[5] <= 'Z')
        lon = -lon; /* west */
    p->lat = lat;
    p->lon = lon;
    p->sym_code = s[7];
    p->sym_table = s[8];
    p->pos = lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180 && lon_m < 60 && lon_h < 100;
    aprs_text(p, s + 9, len - 9);
}

static inline void aprs_info(const char *dst, const char *s, int len, struct aprs_pkt *p)
{
    int n;

    if (len < 1)
        return;
    switch (s[0]) {
    case '!':
    case '=':
        if ((n = aprs_position(s + 1, len - 1, p)))
            aprs_text(p, s + 1 + n, len - 1 - n);
        break;
    case '/':
    case '@': /* 7 characters of time first */
        if (len > 8 && (n = aprs_position(s + 8, len - 8, p)))
            aprs_text(p, s + 8 + n, len - 8 - n);
        break;
    case '`':
    case '\'':
    case 0x1c:
    case 0x1d:
        aprs_mic_e(dst, s, len, p);
        break;
    case ';': /* object: name (9), live or killed, time (7), position */
        if (len > 18 && (s[10] == '*' || s[10] == '_')) {
            aprs_text(p, s + 1, 9);
            snprintf(p->object, sizeof(p->object), "%.9s", p->text);
            p->text[0] = '\0';
            if ((n = aprs_position(s + 18, len - 18, p)))
                aprs_text(p, s + 18 + n, len - 18 - n);
        }
        break;
    case ':': /* message: addressee (9), ':', text, {number */
        if (len >= 11 && s[10] == ':') {
            char to[10];
            memcpy(to, s + 1, 9);
            to[9] = '\0';
            for (int i = 8; i >= 0 && to[i] == ' '; i--)
                to[i] = '\0';
            snprintf(p->msg_to, sizeof(p->msg_to), "%s", to);
            const char *t = s + 11, *brace = memchr(t, '{', (size_t)(len - 11));
            int tl = brace ? (int)(brace - t) : len - 11;
            if (brace)
                snprintf(p->msg_id, sizeof(p->msg_id), "%.5s", brace + 1);
            aprs_text(p, t, tl);
            p->msg = true;
        }
        break;
    case '>':
        aprs_text(p, s + 1, len - 1);
        break;
    default:
        break;
    }
}

/* ---- AX.25 ---- */

/* one address of 7 bytes: CALL-SSID, its last-address and H bits */
static inline bool aprs_addr(const uint8_t *b, char *out, bool *last, bool *h)
{
    int n = 0;
    for (int i = 0; i < 6; i++) {
        char c = (char)(b[i] >> 1);
        if (b[i] & 1)
            return false;
        if (c != ' ')
            out[n++] = c;
    }
    int ssid = (b[6] >> 1) & 0x0F;
    if (ssid)
        n += sprintf(out + n, "-%d", ssid);
    out[n] = '\0';
    *last = b[6] & 1;
    *h = b[6] & 0x80;
    return n > 0;
}

static inline void aprs_frame(struct aprs *a, const uint8_t *f, int n)
{
    struct aprs_pkt p;
    char dst[10], src[10], digi[8][10]; /* CALL-SSID: 6 + 3 characters */
    bool last = false, h, hd[8];
    int nd = 0, k = 0;

    if (n < 16 + 2 || aprs_fcs(f, n - 2) != (uint16_t)(f[n - 2] | f[n - 1] << 8)) {
        a->bad_fcs += n >= 18;
        return;
    }
    n -= 2;
    if (!aprs_addr(f, dst, &last, &h) || last || !aprs_addr(f + 7, src, &last, &h))
        return;
    k = 14;
    while (!last && nd < 8 && k + 7 <= n) {
        if (!aprs_addr(f + k, digi[nd], &last, &hd[nd]))
            return;
        nd++;
        k += 7;
    }
    if (!last || k + 2 > n || f[k] != 0x03 || f[k + 1] != 0xF0)
        return; /* not a UI frame with no layer 3: not APRS */
    k += 2;
    memset(&p, 0, sizeof(p));
    snprintf(p.src, sizeof(p.src), "%s", src);
    int o = snprintf(p.tnc2, sizeof(p.tnc2), "%s>%s", src, dst);
    int lastrep = -1;
    for (int i = 0; i < nd; i++)
        if (hd[i])
            lastrep = i;
    for (int i = 0; i < nd && o < (int)sizeof(p.tnc2); i++)
        o += snprintf(p.tnc2 + o, sizeof(p.tnc2) - (size_t)o, ",%s%s", digi[i], i == lastrep ? "*" : "");
    if (o < (int)sizeof(p.tnc2))
        o += snprintf(p.tnc2 + o, sizeof(p.tnc2) - (size_t)o, ":");
    for (int i = k; i < n && o < (int)sizeof(p.tnc2) - 1; i++)
        p.tnc2[o++] = (f[i] >= 32 && f[i] < 127) ? (char)f[i] : '.';
    p.tnc2[o] = '\0';
    char info[260];
    int il = n - k > 256 ? 256 : n - k;
    memcpy(info, f + k, (size_t)il);
    info[il] = '\0';
    aprs_info(dst, info, il, &p);
    a->frames++;
    if (a->cb)
        a->cb(a->user, &p);
}

/* one bit after NRZI */
static inline void aprs_bit(struct aprs *a, int bit)
{
    if (bit) {
        a->ones++;
        if (a->ones > 6) { /* abort or noise */
            a->in_frame = false;
            a->nbits = 0;
        }
    } else {
        if (a->ones == 6) { /* a flag: the end of a frame, the start of the next */
            if (a->in_frame && a->nbits >= 18 * 8 && a->nbits % 8 == 7)
                aprs_frame(a, a->frame, a->nbits / 8);
            a->in_frame = true;
            a->nbits = 0;
            a->ones = 0;
            return;
        }
        if (a->ones == 5) { /* a stuffed zero */
            a->ones = 0;
            return;
        }
        a->ones = 0;
    }
    if (!a->in_frame)
        return;
    if (a->nbits >= APRS_MAX_FRAME * 8) {
        a->in_frame = false;
        return;
    }
    if (bit)
        a->frame[a->nbits / 8] |= (uint8_t)(1 << (a->nbits % 8));
    else
        a->frame[a->nbits / 8] &= (uint8_t) ~(1 << (a->nbits % 8));
    a->nbits++;
}

/* one discriminator sample */
static inline void aprs_push(struct aprs *a, float x)
{
    float cm = a->om_c, sm = a->om_s, cs = a->os_c, ss = a->os_s;

    /* the next phasors, no sin or cos per sample */
    a->om_c = cm * a->rm_c - sm * a->rm_s;
    a->om_s = sm * a->rm_c + cm * a->rm_s;
    a->os_c = cs * a->rs_c - ss * a->rs_s;
    a->os_s = ss * a->rs_c + cs * a->rs_s;
    if (++a->renorm == 1024) { /* back to length 1 against rounding */
        float gm = 1.5f - 0.5f * (a->om_c * a->om_c + a->om_s * a->om_s);
        float gs = 1.5f - 0.5f * (a->os_c * a->os_c + a->os_s * a->os_s);
        a->om_c *= gm;
        a->om_s *= gm;
        a->os_c *= gs;
        a->os_s *= gs;
        a->renorm = 0;
    }
    /* sliding sums over the last bit */
    a->smi += x * cm - a->mi[a->pos];
    a->smq += x * sm - a->mq[a->pos];
    a->ssi += x * cs - a->si[a->pos];
    a->ssq += x * ss - a->sq[a->pos];
    a->mi[a->pos] = x * cm;
    a->mq[a->pos] = x * sm;
    a->si[a->pos] = x * cs;
    a->sq[a->pos] = x * ss;
    if (++a->pos == a->win)
        a->pos = 0;
    float m = sqrtf(a->smi * a->smi + a->smq * a->smq), s = sqrtf(a->ssi * a->ssi + a->ssq * a->ssq);
    /* each tone against its own envelope: fast up, slow down */
    a->env_m += (m > a->env_m ? 0.05f : 0.0005f) * (m - a->env_m);
    a->env_s += (s > a->env_s ? 0.05f : 0.0005f) * (s - a->env_s);
    float dm = m / (a->env_m + 1e-9f) - s / (a->env_s + 1e-9f);
    int d = dm > 0;
    /* bit clock: sample when the PLL wraps, set back at each change */
    int32_t before = a->pll;
    a->pll = (int32_t)((uint32_t)a->pll + a->step);
    if (before > 0 && a->pll < 0) {
        aprs_bit(a, d == a->last_bit); /* NRZI: no change is a 1 */
        a->last_bit = d;
    }
    if (d != a->last_d)
        a->pll = (int32_t)(a->pll * 0.75); /* towards the middle of the bit */
    a->last_d = d;
}

#endif
