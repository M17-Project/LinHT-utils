/* SPDX-License-Identifier: GPL-3.0-or-later */
/* racer_snd.c: see racer_snd.h */
#include "racer_snd.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define SR 48000
#define PI2 6.2831853f

struct racer_snd rs;

static uint32_t sd = 99;

static float rnd1(void) /* -1 to 1 */
{
    sd ^= sd << 13;
    sd ^= sd >> 17;
    sd ^= sd << 5;
    return (int32_t)sd / 2147483648.0f;
}

static float square(float *p, float hz, float duty)
{
    *p += hz / SR;
    *p -= floorf(*p);
    return *p < duty ? 1 - duty : -duty; /* no DC */
}

static float note_hz(int n) /* MIDI */
{
    return 440 * powf(2, (n - 69) / 12.0f);
}

/* ---- music: 16 bars of 8 eighths, our own tune ------------------------------- */

#define __ 0
#define HO 1 /* the note goes on */
static const unsigned char lead[16][8] = {
    { 76, HO, 79, HO, 84, HO, 83, 79 }, { 81, HO, 76, HO, 81, HO, 79, 76 }, { 77, HO, 81, HO, 84, HO, 81, 77 }, { 79, HO, 83, HO, 86, HO, 83, __ },
    { 84, 84, __, 79, 76, HO, 79, HO }, { 83, 83, __, 79, 76, HO, 79, HO }, { 81, HO, 84, 81, 77, HO, 79, 81 }, { 83, HO, HO, 79, 74, HO, 79, __ },
    { 81, HO, 81, 84, __, 81, HO, 77 }, { 79, HO, 79, 84, __, 79, HO, 76 }, { 77, HO, 77, 81, __, 77, HO, 74 }, { 76, 79, 84, 88, 84, 79, 76, __ },
    { 81, HO, 81, 84, __, 86, HO, 84 }, { 83, HO, 79, HO, 76, HO, 79, 83 }, { 84, 81, 77, 81, 86, 83, 79, 83 }, { 84, HO, HO, 79, 84, HO, __, __ },
};
static const unsigned char root[16] = { 48, 45, 41, 43, 48, 40, 41, 43, 41, 48, 38, 48, 41, 40, 43, 48 };
static const unsigned char minor_[16] = { 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0 };
/* the hi-hat says 73 in Morse: --... ...-- , a dash is a long one */
static const unsigned char hat[16] = { 2, 2, 1, 1, 1, 0, 0, 0, 1, 1, 1, 2, 2, 0, 0, 0 };

static float music(int kind)
{
    static int was, at;
    static float pos, pl, pb, pa, el, eb, eh, hl, kick, kp;
    static int ln, bn, an;
    const float bpm = kind == 3 ? 178 : kind == 2 ? 152 : 132;
    const float eighth = SR * 30.0f / bpm;

    if (kind != was) {
        if (!was || !kind || kind == 1 || was == 1)
            at = 0, pos = 0;
        was = kind;
        el = eb = 0;
    }
    if (!kind)
        return 0;
    if (pos <= 0) {
        const int bar = at / 8 % 16, i = at % 8, n = lead[bar][i];
        if (n > HO)
            ln = n, el = 1;
        else if (!n)
            el = 0;
        bn = root[bar] + (i == 3 || i == 7 ? 12 : i == 5 ? 7 : 0);
        eb = i == 1 || i == 4 ? eb : 1;
        an = root[bar] + 24 + (i % 3 == 0 ? 0 : i % 3 == 1 ? (minor_[bar] ? 3 : 4) : 7);
        eh = hat[at % 16] ? 1 : 0;
        hl = hat[at % 16] == 2 ? 0.9994f : 0.997f;
        if (i == 0 || i == 4)
            kick = 1, kp = 0;
        at++;
        pos += eighth;
    }
    pos--;
    el *= 0.99996f;
    eb *= 0.99988f;
    eh *= hl;
    kick *= 0.9992f;
    kp += (50 + 110 * kick) / SR;
    float s = square(&pl, note_hz(ln), 0.25f) * el * 0.30f;
    s += (fabsf(pb - 0.5f) * 4 - 1) * eb * 0.30f;
    pb += note_hz(bn) / SR;
    pb -= floorf(pb);
    s += square(&pa, note_hz(an), 0.5f) * 0.07f;
    s += rnd1() * eh * 0.06f + sinf(PI2 * kp) * kick * 0.35f;
    return s * 0.42f;
}

/* ---- the rest ------------------------------------------------------------------- */

/* t seconds since an event, very large before the first one */
static bool news(atomic_int *e, int *seen)
{
    const int n = atomic_load(e);
    const bool y = n != *seen;

    *seen = n;
    return y;
}

void racer_synth(short *out, int n)
{
    static int s1, s2, s3, s4, s5, s6, s7;
    static float t5 = 99, t6 = 99, t7 = 99, py;
    static float t4 = 99, t1 = 99, t2 = 99, t3 = 99, pz;
    static int sc, sf, sb, sp, sg, st, sw, sl;
    static float tc = 99, tf = 99, tb = 99, tp = 99, tg = 99, tt = 99, tw = 99, tl = 99;
    static float v, sk, q, ph, ph2, lp, sn1, sn2, nl, fp, fper, famp, flp, w1, w2, c1, duck = 1, all;

    if (news(&rs.coin, &sc)) tc = 0;
    if (news(&rs.full, &sf)) tf = 0;
    if (news(&rs.bump, &sb)) tb = 0;
    if (news(&rs.beep, &sp)) tp = 0;
    if (news(&rs.go, &sg)) tg = 0;
    if (news(&rs.fart, &st)) tt = 0, fp = 0, fper = 1.0f / 95;
    if (news(&rs.more, &s4)) t4 = 0;
    if (news(&rs.drop, &s5)) t5 = 0;
    if (news(&rs.pad, &s6)) t6 = 0;
    if (news(&rs.jump, &s7)) t7 = 0;
    if (news(&rs.shot, &s1)) t1 = 0;
    if (news(&rs.hit, &s2)) t2 = 0;
    if (news(&rs.click, &s3)) t3 = 0;
    if (news(&rs.win, &sw)) tw = 0;
    if (news(&rs.lose, &sl)) tl = 0;
    static float pk, fd = 1, so, sph;
    const bool sonde = atomic_load(&rs.sonde);
    const bool peck = atomic_load(&rs.pecker), fade = atomic_load(&rs.fade);
    const bool eng = atomic_load(&rs.engine), still = atomic_load(&rs.quiet);
    const float vt = (float)atomic_load(&rs.v), st_ = fminf(1, fmaxf(0, (atomic_load(&rs.slip) - 17) / 18.0f)) * (vt > 70);
    const float qt = atomic_load(&rs.qrm) ? 1 : 0;
    const int mu = atomic_load(&rs.no_music) ? 0 : atomic_load(&rs.music);
    const float dt = 1.0f / SR;

    for (int i = 0; i < n; i++) {
        float s = 0;
        all += ((still ? 0 : 1) - all) * 0.0008f;
        if (!still) {
            s += music(mu) * duck;
            /* a small two-stroke engine: uneven pulses, brighter with speed */
            v += (vt - v) * 0.00009f;
            const float hz = 46 + v * 0.72f + 1.5f * sinf(ph2 * PI2);
            ph2 += 11 * dt;
            ph2 -= floorf(ph2);
            const float o = ph;
            ph += hz * dt;
            ph -= floorf(ph);
            (void)o;
            float e = expf(-5 * ph) - 0.2f + 0.45f * (expf(-9 * fmodf(ph + 0.5f, 1)) - 0.11f) + rnd1() * 0.10f * expf(-6 * ph);
            lp += (e - lp) * (0.10f + v * 0.0011f);
            s += eng ? lp * (0.20f + v * 0.0006f) : 0;
            /* tyres: noise around 1.1 kHz, with a whistle */
            sk += (st_ - sk) * 0.0006f;
            const float f = 2 * sinf(3.1416f * (1050 + 160 * sk) * dt), x = rnd1();
            sn1 += f * sn2;
            sn2 += f * (x - sn1 - 0.16f * sn2);
            s += sn2 * sk * 0.055f;
            /* a cloud: the noise of the band with two carriers against each other */
            q += (qt - q) * 0.0010f;
            if (q > 0.01f) {
                nl += (rnd1() - nl) * 0.30f;
                w1 += (900 + 250 * sinf(w2 * PI2)) * dt;
                w1 -= floorf(w1);
                w2 += 1.7f * dt;
                w2 -= floorf(w2);
                s += q * (nl * 0.20f + sinf(PI2 * w1) * 0.09f);
            }
        }
        fd += ((fade ? 0.12f : 1) - fd) * 0.00006f;
        s *= fd;
        pk = peck ? pk + dt : 0; /* 10 pulses a second, as Duga did it */
        if (peck) {
            const float p = fmodf(pk, 0.1f);
            s += (sinf(PI2 * 420 * p) * 0.55f + rnd1() * 0.35f) * expf(-160 * p);
        }
        so = sonde ? so + dt : 0;
        if (sonde) { /* a chirp a second, up through the receiver's filter */
            const float p = fmodf(so, 1);
            sph += (250 + 3100 * p) * dt;
            sph -= floorf(sph);
            s += sinf(PI2 * sph) * 0.30f * fminf(1, p * 20) * fminf(1, (1 - p) * 8) + rnd1() * 0.03f;
        }
        /* one coin: two notes up, all four: a small run */
        if (tc < 0.35f) {
            c1 += (tc < 0.07f ? 988 : 1319) * dt;
            c1 -= floorf(c1);
            s += (c1 < 0.5f ? 1 : -1) * 0.13f * expf(-9 * fmaxf(0, tc - 0.07f));
        }
        if (tf < 0.45f) {
            static const int up[6] = { 84, 88, 91, 96, 100, 103 };
            static float p;
            s += square(&p, note_hz(up[(int)(tf / 0.075f) % 6]), 0.25f) * 0.20f * (1 - tf / 0.45f);
        }
        if (tb < 0.25f)
            s += (rnd1() * 0.3f + sinf(PI2 * (130 - 200 * tb) * tb)) * 0.45f * expf(-14 * tb);
        if (tp < 0.22f)
            s += sinf(PI2 * 620 * tp) * 0.36f * fminf(1, (0.22f - tp) * 60) * fminf(1, tp * 300);
        if (tg < 0.6f)
            s += sinf(PI2 * 1240 * tg) * 0.36f * fminf(1, (0.6f - tg) * 12) * fminf(1, tg * 300);
        /* the turbo: pulses of a loose valve, each a little different in length
         * and force, deeper and slower to the end */
        if (tt < 1.15f) {
            fp += dt;
            if (fp >= fper) {
                const float k = tt / 1.15f;
                fp = 0;
                fper = 1 / ((128 - 62 * k + 16 * sinf(tt * 21)) * (1 + 0.13f * rnd1()));
                famp = 0.75f + 0.25f * rnd1();
                if (tt > 0.80f && rnd1() > 0.1f) /* it sputters */
                    famp *= 0.25f;
            }
            const float u = fp / fper;
            const float x = (u < 0.42f ? sinf(u / 0.42f * 3.1416f) : -0.30f) * famp + rnd1() * 0.22f * (u < 0.42f) * famp;
            flp += (x - flp) * 0.28f;
            s += flp * 0.85f * fminf(1, tt * 60) * fminf(1, (1.15f - tt) * 7);
            duck = 0.35f;
        } else {
            duck += (1 - duck) * 0.0001f;
        }
        if (tw < 1.5f) {
            static const int f_[8] = { 72, 76, 79, 84, 79, 84, 88, 88 };
            static float p, r;
            const int j = tw < 0.98f ? (int)(tw / 0.14f) : 7;
            s += (square(&p, note_hz(f_[j]), 0.25f) + square(&r, note_hz(f_[j] - 5), 0.5f) * 0.6f) * 0.24f * fminf(1, (1.5f - tw) * 3);
        }
        if (tl < 1.2f) {
            static const int f_[4] = { 67, 64, 60, 55 };
            static float p;
            s += square(&p, note_hz(f_[tl < 0.9f ? (int)(tl / 0.3f) : 3]), 0.25f) * 0.24f * fminf(1, (1.2f - tl) * 4);
        }
        if (t1 < 0.45f) /* the shell leaves: a whistle that falls through the band */
            s += (square(&pz, 2400 * expf(-4.5f * t1) + 180 + 90 * sinf(t1 * 190), 0.5f) * 0.26f + rnd1() * 0.10f) * (1 - t1 / 0.45f);
        if (t2 < 0.7f) /* it hits: splatter */
            s += (rnd1() * (0.5f + 0.5f * sinf(PI2 * 31 * t2)) * 0.55f + sinf(PI2 * (170 - 110 * t2) * t2) * 0.5f) * expf(-5 * t2);
        if (t3 < 0.30f) /* the switch of the flashlight, then the beep of the radio */
            s += t3 < 0.012f ? rnd1() * 0.6f : t3 > 0.05f && t3 < 0.26f ? sinf(PI2 * 1750 * t3) * 0.22f : 0;
        if (t4 < 0.12f) /* a short dull one: the four squares are full */
            s += (sinf(PI2 * 660 * t4) + 0.4f * sinf(PI2 * 1320 * t4)) * 0.22f * expf(-22 * t4);
        if (t5 < 0.40f) /* oil: two drops */
            s += sinf(PI2 * (300 + 900 * fmodf(t5, 0.2f)) * t5) * 0.30f * expf(-14 * fmodf(t5, 0.2f));
        if (t6 < 0.45f) /* a boost: up */
            s += square(&py, 300 + 1500 * t6, 0.35f) * 0.22f * (1 - t6 / 0.45f);
        if (t7 < 0.70f) /* a jump: the wind */
            s += rnd1() * 0.16f * sinf(3.1416f * t7 / 0.70f) + sinf(PI2 * (500 + 500 * sinf(4.4f * t7)) * t7) * 0.10f * (1 - t7 / 0.70f);
        t1 += dt, t2 += dt, t3 += dt, t4 += dt, t5 += dt, t6 += dt, t7 += dt;
        tc += dt, tf += dt, tb += dt, tp += dt, tg += dt, tt += dt, tw += dt, tl += dt;
        s *= 0.95f;
        s = s / (1 + 0.35f * fabsf(s)); /* soft at the top */
        out[i] = (short)(fmaxf(-1, fminf(1, s)) * 30000 * (still ? all : 1));
    }
}

/* ---- the player --------------------------------------------------------------------- */

#ifndef RACER_TEST
#include <alsa/asoundlib.h>
#include <pthread.h>

static pthread_t thr;
static bool on;
static atomic_bool run;

static void *play(void *arg)
{
    static const char *const names[] = { "plug:dmix_48000", "plughw:AUDIO", "default" };
    snd_pcm_t *p = NULL;
    short m[480], b[2 * 480];

    (void)arg;
    while (atomic_load(&run) && !p) {
        for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]) && !p; i++) {
            if (snd_pcm_open(&p, names[i], SND_PCM_STREAM_PLAYBACK, 0) < 0) {
                p = NULL;
            } else if (snd_pcm_set_params(p, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, SR, 1, 50000) < 0) {
                snd_pcm_close(p);
                p = NULL;
            }
        }
        if (!p)
            usleep(200000);
    }
    while (p && atomic_load(&run)) {
        racer_synth(m, 480);
        for (int i = 0; i < 480; i++)
            b[2 * i] = b[2 * i + 1] = m[i];
        snd_pcm_sframes_t w = snd_pcm_writei(p, b, 480);
        if (w < 0 && snd_pcm_recover(p, (int)w, 1) < 0)
            break;
    }
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    return NULL;
}

void racer_snd_start(void)
{
    if (on)
        return;
    atomic_store(&run, true);
    on = pthread_create(&thr, NULL, play, NULL) == 0;
}

void racer_snd_stop(void)
{
    if (!on)
        return;
    atomic_store(&run, false);
    pthread_join(thr, NULL);
    on = false;
}
#else
void racer_snd_start(void)
{
}
void racer_snd_stop(void)
{
}
#endif
