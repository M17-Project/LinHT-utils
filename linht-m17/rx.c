/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-m17: the M17 receiver.
 *
 * 125 kS/s I/Q -> channel filter and /10 -> DC block -> FM discriminator
 * (a symbol of +3 is 2.4 kHz, 3.0 here) -> one polyphase resampler to
 * 48 kHz, 10 samples per symbol, whose filter is the RRC matched filter.
 *
 * Symbol sync as in OpenRTX's M17 demodulator: a syncword is searched by
 * correlation at every sample, the peak gives the sampling point, and the
 * fit of the syncword gives gain and offset (deviation and frequency
 * error do not matter). The first frame is decoded before the lock is
 * taken (LSF CRC, or the Viterbi error of a stream or packet frame), the
 * search goes on until then: noise has false syncwords. Then
 * every 1920 samples the syncword is checked at -1, 0 and +1 sample from
 * where it is expected, which follows the symbol clock. A new lock is lost
 * at the first missed syncword, a confirmed one (two in a row) at the
 * fifth missed in a row, and at an EOT.
 */
#include "rx.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define SPS 10
#define MASK (RX_RING - 1)
#define SW_SPAN ((SYM_PER_SWD - 1) * SPS) /* first to last syncword symbol */
#define FRAME (SYM_PER_FRA * SPS)
#define PAYLOAD (SYM_PER_PLD * SPS)
#define ACQ_R 0.92f /* correlation to take a syncword when unlocked */
#define PEAK 6       /* samples to look for the best one after that */

enum { S_HUNT, S_PEAK, S_LOCK };
enum { T_LSF, T_STR, T_PKT, T_EOT, T_N };

static const char *const tname[T_N] = { "LSF", "stream", "packet", "EOT" };
static float pat[T_N][SYM_PER_SWD];

int verbose;

void say(const char *tag, const char *fmt, ...)
{
    struct timespec ts;
    struct tm t;
    char msg[1024];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &t);
    fprintf(stderr, "%02d:%02d:%02d.%03ld [%s] %s\n", t.tm_hour, t.tm_min, t.tm_sec,
            ts.tv_nsec / 1000000L, tag, msg);
}

int m17_rx_init(struct m17_rx *rx, const struct m17_rx_cb *cb, void *user)
{
    /* channel filter at 125 kHz: 6 kHz, as the flowgraph's */
    float lp[133];
    /* RRC at 12.5 kHz * 96 = 1.2 MHz, 250 samples per symbol, 8 symbols */
    static float rrc[96 * 21];

    memset(rx, 0, sizeof(*rx));
    rx->cb = *cb;
    rx->user = user;
    rx->vt = 30.0f;
    for (int i = 0; i < SYM_PER_SWD; i++) {
        pat[T_LSF][i] = lsf_sync_symbols[i];
        pat[T_STR][i] = str_sync_symbols[i];
        pat[T_PKT][i] = pkt_sync_symbols[i];
        pat[T_EOT][i] = eot_symbols[i];
    }
    dsp_lowpass(lp, 133, 6000.0f / RX_RATE, 1.0f);
    dsp_rrc(rrc, 2001, 250, 0.5f, 96);
    if (dsp_cdec_init(&rx->dec, 10, lp, 133) || dsp_rs_init(&rx->rs, 96, 25, rrc, 2001))
        return -1;
    return 0;
}

void m17_rx_free(struct m17_rx *rx)
{
    dsp_cdec_free(&rx->dec);
    dsp_rs_free(&rx->rs);
}

/* ---- frames -------------------------------------------------------------- */

static void lsf_str(char *out, size_t size, const lsf_t *l)
{
    char src[10] = "", dst[10] = "";
    uint16_t type = (uint16_t)(l->type[0] << 8 | l->type[1]);

    decode_callsign_bytes(dst, l->dst);
    decode_callsign_bytes(src, l->src);
    snprintf(out, size, "%s -> %s, TYPE %04X (%s, CAN %d)", src, dst, type,
             (type & 1) ? ((type >> 3) & 3 ? "encrypted stream" : "stream") : "packet",
             (type >> 7) & 15);
}

static bool lsf_crc_ok(const lsf_t *l)
{
    return LSF_CRC(l) == (uint16_t)(l->crc[0] << 8 | l->crc[1]);
}

/* encrypted: the key, if one fits the TYPE (kind and length) */
static void crypt_start(struct m17_rx *rx, const lsf_t *l)
{
    unsigned et = (l->type[1] >> 3) & 3, st = (l->type[1] >> 5) & 3;
    struct m17_key k;

    m17_crypt_clear(&rx->cry);
    rx->crypt = 0;
    if (et == 0)
        return;
    rx->crypt = -1;
    if ((et == 1 || et == 2) && rx->cb.key && rx->cb.key(rx->user, &k) &&
        k.aes == (et == 2) && mk_subtype(&k) == (int)st && m17_crypt_key(&rx->cry, &k)) {
        m17_crypt_start(&rx->cry, l->meta); /* AES: the nonce */
        rx->crypt = 1;
    }
    memset(&k, 0, sizeof(k));
    say("M17_DEC", "%s stream: %s", et == 2 ? "AES" : et == 1 ? "scrambled" : "encrypted",
        rx->crypt > 0 ? "decrypted with the key of the channel" : "no fitting key, muted");
}

static void call_start(struct m17_rx *rx, const lsf_t *l, const char *how, bool late)
{
    char s[128];

    lsf_str(s, sizeof(s), l);
    say("M17_DEC", "%s: %s", how, s);
    rx->lsf = *l;
    rx->call = true;
    rx->frames = 0;
    rx->max_e = 0;
    /* signed: the hash from FN 0, a late entry missed the start */
    rx->sig_on = (l->type[0] & (M17_TYPE_SIGNED >> 8)) != 0;
    rx->sig_bad = late;
    rx->sig_next = 0;
    rx->sig_have = 0;
    if (rx->sig_on)
        m17sig_init(&rx->sig);
    crypt_start(rx, l);
    rx->cb.fields(rx->user, l, NULL);
    if (rx->cb.call)
        rx->cb.call(rx->user, l, 0);
    if (rx->cb.meta)
        rx->cb.meta(rx->user, l);
}

/* the end of a signed call: what there is to verify */
static void sig_end(struct m17_rx *rx)
{
    struct m17_rx_sig r;

    if (!rx->sig_on)
        return;
    rx->sig_on = false;
    memset(&r, 0, sizeof(r));
    r.have_auth = rx->sig_have & 1;
    if (r.have_auth)
        memcpy(r.auth, rx->sig_auth, sizeof(r.auth));
    if ((rx->sig_have & 0x1F) != 0x1F)
        r.status = RXSIG_MISSING;
    else if (rx->sig_bad)
        r.status = RXSIG_UNVERIFIED;
    else {
        r.status = RXSIG_READY;
        m17sig_final(&rx->sig, r.hash);
        memcpy(r.sig, rx->sig_buf, sizeof(r.sig));
    }
    say("M17_DEC", "signature: %s", r.status == RXSIG_READY ? "received" :
        r.status == RXSIG_MISSING ? "missing" : "not verifiable (frames lost or with errors)");
    if (rx->cb.sig)
        rx->cb.sig(rx->user, &r);
}

static void call_end(struct m17_rx *rx)
{
    if (!rx->call)
        return;
    sig_end(rx);
    rx->call = false;
    say("M17_DEC", "RX end: %d frames, max e=%.1f", rx->frames, rx->max_e);
    if (rx->cb.call)
        rx->cb.call(rx->user, NULL, rx->frames);
}

/* a block of a multi-block Text Data META (they take turns) */
static bool text_block(const lsf_t *l)
{
    uint8_t used = l->meta[0] >> 4;

    return !((l->type[1] >> 3) & 3) && !((l->type[1] >> 5) & 3) &&
           (used == 0x3 || used == 0x7 || used == 0xF);
}

static bool same_call(const lsf_t *a, const lsf_t *b)
{
    return !memcmp(a->dst, b->dst, 6) && !memcmp(a->src, b->src, 6) &&
           !memcmp(a->type, b->type, 2);
}

static bool on_lsf(struct m17_rx *rx, const float *sym, bool acq)
{
    lsf_t l;
    uint32_t e = decode_LSF(&l, sym);

    (void)e;
    if (!lsf_crc_ok(&l)) {
        if (!acq)
            say("M17_DEC", "LSF received with CRC error, e=%.1f", (float)e / 0xFFFF);
        return false;
    }
    if (l.type[1] & 1) { /* stream */
        call_end(rx);
        call_start(rx, &l, "RX start", false);
        rx->lich_have = 0;
    } else if ((l.type[1] >> 3) & 3) { /* M17 spec 2.2.0, 3.1.2: discard it */
        say("M17_DEC", "Encrypted packet - dropped");
        rx->pkt_ok = false;
    } else { /* packet: the frames follow */
        rx->pkt_lsf = l;
        rx->pkt_ok = true;
        rx->pkt_len = 0;
    }
    return true;
}

static bool on_str(struct m17_rx *rx, const float *sym, bool acq)
{
    uint8_t data[16], lich[5], lc;
    uint16_t fn;
    float e = (float)decode_str_frame(data, lich, &fn, &lc, sym) / 0xFFFF;
    bool ok = e <= rx->vt; /* else its FN means nothing */

    if (acq && (!ok || lc > 5)) /* lc is 0xFF when the LICH is bad (1.4.4) */
        return false;

    /* the LSF from the LICH: late entry, or a change (META). In a call the
     * parts of one superframe only, for a late entry any six in a row (the
     * CRC tells if a META changed in between) */
    if (lc < 6) {
        if ((rx->call && lc == 0) || (ok && (fn & 0x7FFF) != rx->next_fn))
            rx->lich_have = 0;
        memcpy((uint8_t *)&rx->lich + lc * 5, lich, 5);
        rx->lich_have |= 1 << lc;
        if (rx->lich_have == 0x3F && lsf_crc_ok(&rx->lich) && (rx->lich.type[1] & 1)) {
            if (!rx->call)
                call_start(rx, &rx->lich, "RX start (late entry)", true);
            else if (memcmp(&rx->lich, &rx->lsf, sizeof(lsf_t)) &&
                     !(same_call(&rx->lich, &rx->lsf) && text_block(&rx->lich) &&
                       text_block(&rx->lsf) && rx->lich.meta[0] >> 4 == rx->lsf.meta[0] >> 4)) {
                if (!same_call(&rx->lich, &rx->lsf)) {
                    char s[128];
                    lsf_str(s, sizeof(s), &rx->lich);
                    say("M17_DEC", "LSF changed: %s", s);
                }
                rx->lsf = rx->lich; /* a new META */
                if ((rx->lsf.type[1] >> 3) & 3) /* another nonce or call */
                    crypt_start(rx, &rx->lsf);
                rx->cb.fields(rx->user, &rx->lsf, NULL);
            }
            if (rx->cb.meta)
                rx->cb.meta(rx->user, &rx->lich);
        }
    }
    rx->next_fn = ((ok ? fn : rx->next_fn) + 1) & 0x7FFF;

    if (rx->call) {
        bool good = ok && rx->crypt >= 0; /* encrypted: only with the key */

        uint16_t fm = fn & 0x7FFF;

        rx->frames++;
        if (e > rx->max_e)
            rx->max_e = e;
        say("M17_DEC", "FN %04X  e=%.1f", fn, e);
        if (rx->sig_on && fm >= M17SIG_FN_AUTH) {
            /* the Authentication Frame (hashed) and the 4 signature frames
             * (not hashed), muted: they are no voice */
            if (!ok)
                rx->sig_bad = true;
            if (fm == M17SIG_FN_AUTH) {
                memcpy(rx->sig_auth, data, sizeof(rx->sig_auth));
                m17sig_frame(&rx->sig, fn, data);
                rx->sig_have |= 1;
            } else {
                int i = fn == 0xFFFF ? 3 : fm - M17SIG_FN_SIG;
                if (i >= 0 && i < 3 + (fn == 0xFFFF)) {
                    memcpy(rx->sig_buf + 16 * i, data, 16);
                    rx->sig_have |= (uint8_t)(2 << i);
                }
            }
            good = false;
        } else if (rx->sig_on) {
            /* voice: every frame in order and good, or no verification */
            if (fm != rx->sig_next || !ok)
                rx->sig_bad = true;
            rx->sig_next = (fm + 1) & 0x7FFF;
            m17sig_frame(&rx->sig, fn, data); /* of the payload as sent */
        }
        if (good && rx->crypt > 0)
            m17_crypt_frame(&rx->cry, fn, data);
        rx->cb.voice(rx->user, data, good);
        if (ok && (fn & 0x8000)) /* not on noise, in a fade the call goes on */
            call_end(rx);
    }
    return true;
}

static bool on_pkt(struct m17_rx *rx, const float *sym, bool acq)
{
    uint8_t data[25], eof, fn;
    float e = (float)decode_pkt_frame(data, &eof, &fn, sym) / 0xFFFF;

    if (acq && e > rx->vt)
        return false;
    if (!rx->pkt_ok)
        return true; /* no LSF: nothing to put it with */
    if (e > rx->vt) {
        say("M17_DEC", "Packet frame with e=%.1f - packet dropped", e);
        rx->pkt_ok = false;
        return true;
    }
    if (!eof) {
        if (fn != rx->pkt_len / 25 || rx->pkt_len + 25 > 33 * 25) {
            say("M17_DEC", "Packet frame out of sequence - packet dropped");
            rx->pkt_ok = false;
            return true;
        }
        memcpy(&rx->pkt[rx->pkt_len], data, 25);
        rx->pkt_len += 25;
        return true;
    }
    if (fn < 1 || fn > 25 || rx->pkt_len + fn > 33 * 25) {
        say("M17_DEC", "Invalid last packet frame - packet dropped");
        rx->pkt_ok = false;
        return true;
    }
    memcpy(&rx->pkt[rx->pkt_len], data, fn);
    rx->pkt_len += fn;
    rx->pkt_ok = false;
    if (rx->pkt_len >= 4 && rx->pkt[0] == 0x05 && CRC_M17(rx->pkt, (uint16_t)rx->pkt_len) == 0) {
        char src[10] = "", dst[10] = "";

        rx->pkt[rx->pkt_len - 2] = 0; /* the text ends before the CRC */
        decode_callsign_bytes(dst, rx->pkt_lsf.dst);
        decode_callsign_bytes(src, rx->pkt_lsf.src);
        say("M17_DEC", "RX SMS: %s -> %s: %s", src, dst, (char *)&rx->pkt[1]);
        rx->cb.fields(rx->user, &rx->pkt_lsf, (char *)&rx->pkt[1]);
    } else
        say("M17_DEC", "Packet CRC error or unsupported protocol - packet dropped");
    return true;
}

/* the payload after the syncword at rx->sync, true if it is taken */
static bool frame(struct m17_rx *rx, bool acq)
{
    float sym[SYM_PER_PLD];

    for (int k = 0; k < SYM_PER_PLD; k++)
        sym[k] = (rx->x[(rx->sync + SPS * (k + 1)) & MASK] - rx->d) / rx->g;
    switch (rx->ftype) {
    case T_LSF: return on_lsf(rx, sym, acq);
    case T_STR: return on_str(rx, sym, acq);
    case T_PKT: return on_pkt(rx, sym, acq);
    }
    return false;
}

/* ---- symbol sync --------------------------------------------------------- */

/* fit of the syncword ending at sample p to pattern t: x = g * pat + d */
static float fit(const struct m17_rx *rx, long p, int t, float *g, float *d)
{
    float s[SYM_PER_SWD], ms = 0, mp = 0, sxy = 0, sxx = 0, syy = 0;

    for (int k = 0; k < SYM_PER_SWD; k++) {
        s[k] = rx->x[(p - SW_SPAN + SPS * k) & MASK];
        ms += s[k];
        mp += pat[t][k];
    }
    ms /= SYM_PER_SWD;
    mp /= SYM_PER_SWD;
    for (int k = 0; k < SYM_PER_SWD; k++) {
        float a = s[k] - ms, b = pat[t][k] - mp;
        sxy += a * b;
        sxx += b * b;
        syy += a * a;
    }
    *g = sxy / sxx;
    *d = ms - *g * mp;
    return syy > 0 ? sxy / sqrtf(sxx * syy) : 0;
}

/* symbols of the syncword at p that differ from pattern t */
static int mismatch(const struct m17_rx *rx, long p, int t)
{
    int bad = 0;

    for (int k = 0; k < SYM_PER_SWD; k++) {
        float v = (rx->x[(p - SW_SPAN + SPS * k) & MASK] - rx->d) / rx->g;
        float q = v > 2 ? 3 : v > 0 ? 1 : v > -2 ? -1 : -3;
        bad += q != pat[t][k];
    }
    return bad;
}

static bool gain_ok(float g)
{
    return g > 0.3f && g < 3.0f; /* a symbol of 3 between 0.9 and 9 */
}

void m17_rx_reset(struct m17_rx *rx)
{
    call_end(rx);
    rx->pkt_ok = false;
    rx->state = S_HUNT;
    rx->qn = 0;
}

#define MISS_R 0.8f /* a missed syncword still sets the kind of frame from here */

static void lock_check(struct m17_rx *rx)
{
    long expect = rx->sync + FRAME;
    float best = -2, g, d;
    int bt = -1, bo = 0;

    for (int o = -1; o <= 1; o++)
        for (int t = 0; t < T_N; t++) {
            float r = fit(rx, expect + o, t, &g, &d);
            if (r > best) {
                best = r;
                bt = t;
                bo = o;
            }
        }
    if (bt >= 0 && mismatch(rx, expect + bo, bt) <= 1) {
        if (bt == T_EOT) {
            if (verbose)
                say("M17_DEC", "EOT");
            m17_rx_reset(rx);
            return;
        }
        rx->missed = rx->missed > 0 ? 5 : 1;
        fit(rx, expect + bo, bt, &g, &d);
        if (gain_ok(g)) {
            rx->g = 0.8f * rx->g + 0.2f * g;
            rx->d = 0.8f * rx->d + 0.2f * d;
        }
        rx->sync = expect + bo;
        rx->ftype = bt;
    } else {
        if (--rx->missed <= 0) {
            if (verbose)
                say("M17_DEC", "lock lost");
            m17_rx_reset(rx);
            return;
        }
        /* keep the timing and the kind of frame, unless one fits clearly:
         * right after an LSF the stream syncword (its negative) is often
         * a symbol or two off, and an LSF kept here lost FN 0 */
        if (bt >= 0 && bt != T_EOT && best >= MISS_R) {
            rx->sync = expect + bo;
            rx->ftype = bt;
        } else {
            rx->sync = expect;
        }
    }
    rx->payload_at = rx->sync + PAYLOAD;
    rx->check_at = rx->sync + FRAME + 1;
    rx->decoded = false;
}

static void sample(struct m17_rx *rx, float v)
{
    long i = rx->n++;
    float g, d, r;

    rx->x[i & MASK] = v;
    if (i < SW_SPAN + 2)
        return;

    switch (rx->state) {
    case S_HUNT:
        for (int t = T_LSF; t <= T_PKT; t++) {
            r = fit(rx, i, t, &g, &d);
            if (r >= ACQ_R && gain_ok(g)) {
                rx->state = S_PEAK;
                rx->cand = i;
                rx->ctype = t;
                rx->cand_r = r;
                rx->peak_end = i + PEAK;
                break;
            }
        }
        break;
    case S_PEAK:
        r = fit(rx, i, rx->ctype, &g, &d);
        if (r > rx->cand_r && gain_ok(g)) {
            rx->cand_r = r;
            rx->cand = i;
        }
        if (i >= rx->peak_end) {
            if (rx->qn < RX_CAND) {
                struct m17_rx_cand *c = &rx->q[rx->qn++];
                c->at = rx->cand;
                c->type = rx->ctype;
                c->r = fit(rx, rx->cand, rx->ctype, &c->g, &c->d);
            }
            rx->state = S_HUNT;
        }
        break;
    case S_LOCK:
        if (!rx->decoded && i >= rx->payload_at) {
            rx->decoded = true;
            frame(rx, false);
        }
        if (i >= rx->check_at)
            lock_check(rx);
        return;
    }

    /* unlocked: the payload of the oldest syncword is there, lock on it? */
    if (rx->qn && i >= rx->q[0].at + PAYLOAD) {
        struct m17_rx_cand c = rx->q[0];

        rx->qn--;
        memmove(&rx->q[0], &rx->q[1], (size_t)rx->qn * sizeof(rx->q[0]));
        rx->sync = c.at;
        rx->ftype = c.type;
        rx->g = c.g;
        rx->d = c.d;
        if (frame(rx, true)) {
            if (verbose)
                say("M17_DEC", "lock: %s syncword, r=%.3f, symbol 3 = %.2f, offset %.2f",
                    tname[rx->ftype], c.r, 3 * rx->g, rx->d);
            rx->state = S_LOCK;
            rx->qn = 0;
            rx->missed = rx->ftype == T_LSF ? 5 : 1;
            rx->decoded = true;
            rx->check_at = rx->sync + FRAME + 1;
        }
    }
}

void m17_rx_iq(struct m17_rx *rx, const int32_t *iq, unsigned frames)
{
    const float k = 1.0f / 2147483648.0f;
    const float disc = 12500.0f / (2 * (float)M_PI * 800.0f);

    for (unsigned j = 0; j < frames; j++) {
        float complex x = iq[2 * j] * k + iq[2 * j + 1] * k * I, y;
        /* the SX1255's DC offset and IQ imbalance (Setup > Calibration) */
        x -= rx->cal_dc;
        x -= rx->cal_iq * conjf(x);
        float out[8];
        int n;

        if (!dsp_cdec_push(&rx->dec, x, &y))
            continue;
        /* DC block (1 - z^-1) / (1 - 0.99997 z^-1), about 2.7 s: what CAL
         * leaves of the DC (drift, gain steps). The flowgraph's 0.999 (80 ms)
         * learned the carrier of a preamble within a few Hz of the channel and
         * cost the LSF and the first frames (on the air: 8 to 12 Hz off, 160 ms
         * preamble, as jancona/m17 #63 found for its SX1255 hotspots) */
        rx->dc_y = y - rx->dc_x + 0.99997f * rx->dc_y;
        rx->dc_x = y;
        y = rx->dc_y;
        float f = cargf(y * conjf(rx->prev)) * disc;
        rx->prev = y;
        n = dsp_rs_push(&rx->rs, f, out);
        for (int m = 0; m < n; m++)
            sample(rx, out[m]);
    }
}
