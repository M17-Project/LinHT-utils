/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-rade: RADE V2 (FreeDV's radio autoencoder), receive and transmit.
 * Run by linht-menu like linht-analog: it owns the SX1255 and hw:SX1255,
 * commands come on stdin, events go to stdout.
 *
 * Receive: 125 kHz to 8 kHz, the search for a signal and its frequency error
 * (rxafc.h), modem and speech synthesis of librade, the speaker at 48 kHz.
 *
 * Transmit: microphone at 48 kHz, 80 Hz high pass, to 16 kHz, noise reduction (nr.h, if
 * it is on), level control (vagc.h), speech features and modem of librade (blocks of 40 ms, I/Q at 8 kHz), to
 * 125 kHz, the drift correction, then the DPD, IQ and LO correction as for
 * SSB, at the power levels of SSB.
 *
 * The frequency is the dial of an SSB radio in USB, as for every FreeDV
 * station: the signal is 1.1 to 1.9 kHz above it.
 *
 * The drift: while it transmits the crystal of the LinHT warms up and its
 * frequency moves. A RADE receiver follows only about 5 Hz of it, so the
 * drift is measured against the processor's crystal and taken out, see
 * drift.h.
 *
 * The SX1255 is tuned to the middle of the signal, not to the dial: what is
 * left of its LO (35 to 45 dB below the signal, it changes with the
 * temperature) and the mirror image are inside the signal then, and not a
 * carrier next to it.
 *
 * The callsign is not sent: the library has a channel for it (1 bit in each
 * block), but the format that FreeDV puts into it is not published. Say it.
 */
#include <alsa/asoundlib.h>
#include <complex.h>
#include <errno.h>
#include <getopt.h>
#include <liblinht-ctrl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sx1255.h>
#include <time.h>
#include <unistd.h>

#include <rade/rade_api.h>
#include <rade/rade_speech.h>

#include "../linht-cal/caltab.h"
#include "../linht-m17/dsp.h"
#include "../linht-m17/vagc.h"
#include "../linht-tetra/mod.h"
#include "../nr/nr.h"
#include "../rxagc/rx_agc.h"
#include "../rxagc/rx_meter.h"
#include "drift.h"
#include "rxafc.h"

#define SPI_DEV "/dev/spidev0.0"
#define GPIO_CHIP "/dev/gpiochip0"
#define SX_RST_PIN 22
#define RF_CAPTURE "hw:SX1255"
#define RF_PLAYBACK "hw:SX1255,1"
#define TX_CAL "/var/lib/linht/factory/tx_cal.yaml"
#define F_MIN 356000000u    /* receive, as linht-analog */
#define F_MAX 511999969u
#define F_MIN_TX 420000000u
#define F_MAX_TX 450000000u
#define TX_MAX_S 180

#define MIC_RATE 48000
#define RATE 125000
#define BLOCK_MAX 12      /* frames of 10 ms that a modem block can have */
#define MODEM_MAX 2000    /* samples of one, the end of an over included */
#define LEAD 8750         /* silence before the first block, 70 ms */
#define TAIL 7500         /* and after the last, 60 ms: the PA goes off when ALSA
                           * has less than half of it left, but the samples reach
                           * the antenna later than it says. With 20 ms the PA cut
                           * the end of the over at full level, -17 dBc next to the
                           * band in that 10 ms (2.5 W PEP, B210, 2026-12-22) */
#define CENTRE 1500       /* Hz, the middle of the signal, see above */
#define AMP_NOCAL 0.33f   /* without tx_cal.yaml: backed off, no DPD */

static struct {
    uint32_t freq;
    float watt, mic_db;
    int nr; /* noise reduction, NR_TX */
    bool retune; /* the receiver sets a new frequency */
} set = { .freq = 433500000, .watt = 0.1f, .mic_db = 12 };
static pthread_mutex_t setl = PTHREAD_MUTEX_INITIALIZER;

static float ppm, mix0 = -13.5f;
static int dac, lna = 48, pga = 24;
static double att0, att1;
static bool noagc;
static struct rx_agc agc;
static float complex dc0;
static const char *audio = "plughw:AUDIO", *cal_file = TX_CAL;
static bool no_drift;
static struct cal_tables ctab;
static struct drift drift; /* the TX thread while it runs, else the main one */
static volatile sig_atomic_t quit;
static atomic_bool tx_run, tx_stop, tx_on, rx_run;
static atomic_long beat_main, beat_tx, tx_since;

static double mono(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

static long now_s(void)
{
    return (long)mono();
}

static void ev(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ev(const char *fmt, ...)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    va_list ap;

    pthread_mutex_lock(&lock);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
    pthread_mutex_unlock(&lock);
}

static int32_t full(float v)
{
    double x = (double)v * 2147483648.0;

    return x >= 2147483647.0 ? INT32_MAX : x <= -2147483648.0 ? INT32_MIN : (int32_t)x;
}

/* ---- speech to I/Q at 125 kHz ---------------------------------------------- */

/* a band-pass at the modem's 8 kHz, centred on its band (1.1 to 1.9 kHz above
 * the dial): the modem's OFDM symbols meet without a soft transition, and each
 * change splattered up to -22 dBc into the next 1.2 kHz for a few ms, every 20
 * ms or a multiple of it (B210, 10 ms windows, 2026-12-22). With it: -68 dBc,
 * the decoded speech as close to the original as without. 257 taps, a Kaiser
 * window (beta 8), -6 dB at +-480 Hz, 16 ms of delay */
#define BPF_N 257
#define BPF_HZ 1500.0
#define BPF_HALF 480.0

static double bessel_i0(double x)
{
    double s = 1, t = 1;

    for (int k = 1; k < 30; k++) {
        t *= (x / (2 * k)) * (x / (2 * k));
        s += t;
    }
    return s;
}

struct bpf {
    float complex h[BPF_N], x[BPF_N];
    int i;
};

static void bpf_init(struct bpf *b)
{
    const double fs = 8000, fc = BPF_HALF / fs, beta = 8;
    double sum = 0, w[BPF_N];

    memset(b, 0, sizeof(*b));
    for (int n = 0; n < BPF_N; n++) {
        const double m = n - (BPF_N - 1) / 2.0, r = 2 * m / (BPF_N - 1);
        const double sinc = m == 0 ? 2 * fc : sin(2 * M_PI * fc * m) / (M_PI * m);
        w[n] = sinc * bessel_i0(beta * sqrt(1 - r * r)) / bessel_i0(beta);
        sum += w[n];
    }
    for (int n = 0; n < BPF_N; n++) {
        const double m = n - (BPF_N - 1) / 2.0;
        b->h[n] = (float)(w[n] / sum) * cexpf(I * (float)(2 * M_PI * BPF_HZ / fs * m));
    }
}

static float complex bpf_run(struct bpf *b, float complex x)
{
    float complex y = 0;

    b->x[b->i] = x;
    for (int n = 0, k = b->i; n < BPF_N; n++) {
        y += b->h[n] * b->x[k];
        k = k ? k - 1 : BPF_N - 1;
    }
    b->i = (b->i + 1) % BPF_N;
    return y;
}

struct enc {
    struct rade *r;
    rade_speech_enc *sp;
    int frames;                /* of 10 ms in a block */
    struct dsp_rs down, ui, uq;
    struct vagc agc;
    struct nr *nr;
    bool nr_on;
    float gain;
    float hp[5], z[2];         /* the high pass */
    int16_t s[160 * BLOCK_MAX];
    int n;                     /* samples in s */
    struct txcor cor;
    struct bpf bpf;
    float mix;
    double ph;                 /* of the drift correction, turns */
};

/* the modem and the filters: takes a while, so it is done before PTT */
static bool enc_open(struct enc *e)
{
    static float down[96], up[125 * 24];

    memset(e, 0, sizeof(*e));
    e->r = rade_open("", RADE_MODE_V2 | RADE_VERBOSE_0);
    e->sp = rade_speech_enc_open();
    if (!e->r || !e->sp)
        return false;
    e->frames = rade_n_features_in_out(e->r) / RADE_SPEECH_NB_FEATURES;
    if (e->frames > BLOCK_MAX || rade_n_tx_out(e->r) > MODEM_MAX || rade_n_tx_eoo_out(e->r) > MODEM_MAX)
        return false;
    dsp_lowpass(down, 96, 7200.0f / MIC_RATE, 1);
    dsp_lowpass(up, 125 * 24, 3900.0f / (8000.0f * 125), 125);
    dsp_rs_init(&e->down, 1, 3, down, 96);
    dsp_rs_init(&e->ui, 125, 8, up, 125 * 24);
    dsp_rs_init(&e->uq, 125, 8, up, 125 * 24);
    vagc_init(&e->agc);
    bpf_init(&e->bpf);
    e->nr = nr_open(16000);
    /* 80 Hz, Butterworth */
    const double w = 2 * M_PI * 80 / MIC_RATE, c = cos(w), al = sin(w) / M_SQRT2, a0 = 1 + al;
    e->hp[0] = (float)((1 + c) / 2 / a0);
    e->hp[1] = -2 * e->hp[0];
    e->hp[2] = e->hp[0];
    e->hp[3] = (float)(-2 * c / a0);
    e->hp[4] = (float)((1 - al) / a0);
    return true;
}

/* for this transmission */
static void enc_set(struct enc *e, float watt, float mic_db)
{
    struct tx_cal cal;
    float amp = AMP_NOCAL;

    e->gain = powf(10, mic_db / 20);
    e->mix = mix0;
    cal_txlev_lin(&ctab, watt, &e->mix, &amp);
    const bool have = tx_cal_load(cal_file, e->mix, amp, &cal);
    if (!have)
        ev("ERR no TX calibration: no DPD");
    txcor_init(&e->cor, have ? &cal : NULL, AMP_NOCAL);
    if (!have || !cal.has_dc) /* none, or the default file: DPD only */
        e->cor.dc = dc0;
}

/* the end of an over, and the band-pass's last 16 ms after it: zeros push them out */
static int enc_eoo(struct enc *e, RADE_COMP *m)
{
    int n = rade_tx_eoo(e->r, m);

    for (int i = 0; i < BPF_N / 2 && n < MODEM_MAX; i++)
        m[n++] = (RADE_COMP){ 0, 0 };
    return n;
}

static void enc_close(struct enc *e)
{
    if (e->r)
        rade_close(e->r);
    if (e->sp)
        rade_speech_enc_close(e->sp);
    nr_close(e->nr);
    if (e->down.h) {
        dsp_rs_free(&e->down);
        dsp_rs_free(&e->ui);
        dsp_rs_free(&e->uq);
    }
    memset(e, 0, sizeof(*e));
}

/* the modem's samples to the DAC, hz lower, returns how many (125 / 8 of n) */
static int enc_up(struct enc *e, const RADE_COMP *m, int n, double hz, int32_t *iq)
{
    int k = 0;

    for (int i = 0; i < n; i++) {
        float a[17], b[17];
        const float complex v = bpf_run(&e->bpf, m[i].real + I * m[i].imag);
        int c = dsp_rs_push(&e->ui, crealf(v), a);
        dsp_rs_push(&e->uq, cimagf(v), b);
        for (int j = 0; j < c; j++, k++) {
            float complex x = 0.95f * (a[j] + I * b[j]);
            const float p = cabsf(x);
            if (p > 1) /* its peaks are at about 1.02 */
                x /= p;
            x *= cexpf(-I * (float)(2 * M_PI * e->ph));
            e->ph += hz / RATE;
            e->ph -= floor(e->ph);
            x = txcor_apply(&e->cor, x);
            iq[2 * k] = full(crealf(x));
            iq[2 * k + 1] = full(cimagf(x));
        }
    }
    return k;
}

/* one sample of the microphone, true: s has a block */
static bool enc_mic(struct enc *e, float v)
{
    float y, o[2];

    v *= e->gain;
    y = e->hp[0] * v + e->z[0];
    e->z[0] = e->hp[1] * v - e->hp[3] * y + e->z[1];
    e->z[1] = e->hp[2] * v - e->hp[4] * y;
    if (!dsp_rs_push(&e->down, y, o))
        return false;
    y = o[0] * 32767;
    e->s[e->n++] = (int16_t)(y > 32767 ? 32767 : y < -32767 ? -32767 : y);
    if (e->n % 320 == 0) { /* 20 ms */
        if (e->nr && e->nr_on)
            nr_run16(e->nr, e->s + e->n - 320, 320);
        vagc_run(&e->agc, e->s + e->n - 320, 320);
    }
    if (e->n < 160 * e->frames)
        return false;
    e->n = 0;
    return true;
}

static int enc_block(struct enc *e, RADE_COMP *out)
{
    float f[BLOCK_MAX * RADE_SPEECH_NB_FEATURES];

    for (int i = 0; i < e->frames; i++)
        rade_speech_enc_frame(e->sp, e->s + 160 * i, f + RADE_SPEECH_NB_FEATURES * i);
    return rade_tx(e->r, out, f);
}

/* ---- I/Q at 125 kHz to speech ------------------------------------------------ */

#define PCM_RATE 48000
#define PCM_MAX (PCM_RATE * 3 / 2) /* what waits for the speaker */
struct dec {
    struct rade *r;
    rade_speech_dec *sp;
    struct dsp_rs di, dq, up;
    struct afc afc;
    struct rx_meter meter;
    float complex x[AFC_SYM];
    int xn;
    long n;                       /* samples at 8 kHz, for the meter's mixer */
    float complex z[2 * AFC_OUT]; /* for the modem */
    int zn;
    bool sync;
    int wait;                     /* samples since the lock without a sync */
    float snr, hz;
    int16_t pcm[PCM_MAX];
    int pn;
    bool lev;                     /* meter.db is new */
};

static void dec_reset(struct dec *d)
{
    afc_reset(&d->afc);
    d->zn = d->wait = 0;
}

static bool dec_open(struct dec *d)
{
    static float in[125 * 24], up[96];

    memset(d, 0, sizeof(*d));
    d->r = rade_open("", RADE_MODE_V2 | RADE_VERBOSE_0);
    d->sp = rade_speech_dec_open();
    if (!d->r || !d->sp || rade_n_features_in_out(d->r) > BLOCK_MAX * RADE_SPEECH_NB_FEATURES)
        return false;
    dsp_lowpass(in, 125 * 24, 3600.0f / (8 * RATE), 8);
    dsp_lowpass(up, 96, 7400.0f / PCM_RATE, 3);
    dsp_rs_init(&d->di, 8, 125, in, 125 * 24);
    dsp_rs_init(&d->dq, 8, 125, in, 125 * 24);
    dsp_rs_init(&d->up, 3, 1, up, 96);
    afc_init(&d->afc);
    rx_meter_init(&d->meter, AFC_FS, 2000);
    return true;
}

static void dec_close(struct dec *d)
{
    if (d->r)
        rade_close(d->r);
    if (d->sp)
        rade_speech_dec_close(d->sp);
    if (d->up.h) {
        dsp_rs_free(&d->di);
        dsp_rs_free(&d->dq);
        dsp_rs_free(&d->up);
    }
    d->r = NULL;
    d->sp = NULL;
}

/* what is in z through the modem, speech to pcm */
static void dec_modem(struct dec *d)
{
    float f[BLOCK_MAX * RADE_SPEECH_NB_FEATURES], s[RADE_SPEECH_FRAME_SAMPLES], o[4];
    int used = 0;

    for (;;) {
        const int n = rade_nin(d->r);
        int end = 0;

        if (d->zn - used < n)
            break;
        const int m = rade_rx(d->r, f, &end, NULL, (RADE_COMP *)(d->z + used));
        used += n;
        const bool sync = rade_sync(d->r) != 0;
        if (sync && !d->sync) {
            rade_speech_dec_reset(d->sp);
            ev("SQ open");
        } else if (!sync && d->sync) {
            ev("SQ closed");
        }
        d->sync = sync;
        if (sync) {
            d->wait = 0;
            d->snr = rade_snrdB_3k_est(d->r);
            d->hz = (float)d->afc.f;
        }
        if (end) { /* the end of the over: the next one can be another station */
            dec_reset(d);
            return;
        }
        if (!sync && (d->wait += n) > 2 * AFC_FS) { /* not what it looked like */
            dec_reset(d);
            return;
        }
        /* the modem goes on for 1.5 s after a signal without an end: silence */
        const bool quiet = d->afc.bad > 12;
        for (int i = 0; m > 0 && i < m / RADE_SPEECH_NB_FEATURES; i++) {
            rade_speech_dec_frame(d->sp, f + i * RADE_SPEECH_NB_FEATURES, s);
            for (int k = 0; k < RADE_SPEECH_FRAME_SAMPLES; k++) {
                const int c = dsp_rs_push(&d->up, quiet ? 0 : s[k], o);
                for (int j = 0; j < c && d->pn < PCM_MAX; j++) {
                    const float v = o[j] * 32767;
                    d->pcm[d->pn++] = (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
                }
            }
        }
    }
    memmove(d->z, d->z + used, (size_t)(d->zn - used) * sizeof(d->z[0]));
    d->zn -= used;
}

static void dec_push(struct dec *d, float complex v)
{
    float a[2], b[2];
    const int c = dsp_rs_push(&d->di, crealf(v), a);

    dsp_rs_push(&d->dq, cimagf(v), b);
    for (int i = 0; i < c; i++) {
        const float complex x = a[i] + I * b[i];

        /* the middle of the signal to 0: 1500 Hz at 8 kHz, 16 steps are 3 turns */
        if (rx_meter_push(&d->meter, x * cexpf(-I * (float)(2 * M_PI * (3 * (d->n++ % 16)) / 16))))
            d->lev = true;
        d->x[d->xn++] = x;
        if (d->xn < AFC_SYM)
            continue;
        d->xn = 0;
        d->zn += afc_push(&d->afc, d->x, d->z + d->zn);
        dec_modem(d);
        if (!d->afc.lock && d->zn) /* lost: nothing more comes for the rest */
            d->zn = 0;
    }
}

/* ---- microphone -------------------------------------------------------------- */

#define MIC_N (MIC_RATE / 2)
static struct {
    pthread_mutex_t lock;
    float s[MIC_N];
    int head, n;
} mic = { .lock = PTHREAD_MUTEX_INITIALIZER };
static atomic_bool mic_run;

static void mic_put(const int16_t *b, int n)
{
    pthread_mutex_lock(&mic.lock);
    for (int i = 0; i < n; i++) {
        if (mic.n == MIC_N) {
            mic.head = (mic.head + 1) % MIC_N;
            mic.n--;
        }
        mic.s[(mic.head + mic.n++) % MIC_N] = b[i] / 32768.0f;
    }
    pthread_mutex_unlock(&mic.lock);
}

/* a test: a WAV (48 kHz, 16 bit, mono) as the microphone, then silence */
static void mic_wav(void)
{
    FILE *f = fopen(audio, "rb");
    const double t0 = mono();
    int16_t b[480];

    if (!f || fseek(f, 44, SEEK_SET) != 0)
        ev("ERR no WAV");
    for (long i = 0; atomic_load(&mic_run); i++) {
        const size_t n = f ? fread(b, 2, 480, f) : 0;

        memset(b + n, 0, (480 - n) * 2);
        mic_put(b, 480);
        const double d = t0 + (double)(i + 1) * 0.01 - mono();
        if (d > 0)
            usleep((useconds_t)(d * 1e6));
    }
    if (f)
        fclose(f);
}

static void *mic_thread(void *arg)
{
    snd_pcm_t *p;
    int16_t b[480];

    (void)arg;
    if (strlen(audio) > 4 && !strcmp(audio + strlen(audio) - 4, ".wav")) {
        mic_wav();
        return NULL;
    }
    if (snd_pcm_open(&p, audio, SND_PCM_STREAM_CAPTURE, 0) < 0) {
        ev("ERR no microphone");
        return NULL;
    }
    if (snd_pcm_set_params(p, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1, MIC_RATE, 1, 80000) < 0)
        ev("ERR microphone");
    while (atomic_load(&mic_run)) {
        snd_pcm_sframes_t r = snd_pcm_readi(p, b, 480);

        if (r < 0) {
            if (snd_pcm_recover(p, (int)r, 1) < 0)
                break;
            continue;
        }
        mic_put(b, (int)r);
    }
    snd_pcm_drop(p);
    snd_pcm_close(p);
    return NULL;
}

/* ---- the transmitter ----------------------------------------------------------- */

static uint32_t corrected(uint32_t f)
{
    return (uint32_t)llround(f * (1.0 + ppm * 1e-6));
}

static void rf_off(void)
{
    linht_ctrl_pa_enable_set(false); /* board PA first */
    sx1255_enable_tx_pa(false);
    sx1255_enable_tx(false);
    linht_ctrl_tx_rx_switch_set(false);
    linht_ctrl_red_led_set(false);
    atomic_store(&tx_on, false);
}

/* the SX1255 transmits, its output stage and the board PA are still off */
static int rf_start(uint32_t f, float mix)
{
    sx1255_enable_rx(false);
    sx1255_reset(); /* without it all but the first transmission are noise */
    sx1255_set_rate(SX1255_RATE_125K);
    sx1255_set_tx_freq(corrected(f + CENTRE));
    sx1255_set_dac_gain((int8_t)dac);
    sx1255_set_mixer_gain(mix);
    sx1255_set_tx_pll_bw(75);
    sx1255_enable_tx(true);
    if (sx1255_wait_pll_lock(true, false, 200000) != 0) {
        sx1255_enable_tx(false);
        return -1;
    }
    return 0;
}

static void rf_on(void)
{
    atomic_store(&tx_since, now_s());
    atomic_store(&tx_on, true);
    sx1255_enable_tx_pa(true);
    linht_ctrl_tx_rx_switch_set(true);
    linht_ctrl_pa_enable_set(true); /* board PA last */
    linht_ctrl_red_led_set(true);
}

static snd_pcm_t *rf_pcm(bool rx)
{
    snd_pcm_t *p;
    snd_pcm_hw_params_t *hw;
    snd_pcm_sw_params_t *sw;
    snd_pcm_uframes_t period = 1024, buffer = 16384;
    unsigned rate = 96000; /* nominal, the SX1255 is the clock master */

    if (snd_pcm_open(&p, rx ? RF_CAPTURE : RF_PLAYBACK, rx ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK, 0) < 0)
        return NULL;
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_sw_params_alloca(&sw);
    snd_pcm_hw_params_any(p, hw);
    if (snd_pcm_hw_params_set_access(p, hw, SND_PCM_ACCESS_RW_INTERLEAVED) < 0 ||
        snd_pcm_hw_params_set_format(p, hw, SND_PCM_FORMAT_S32_LE) < 0 ||
        snd_pcm_hw_params_set_channels(p, hw, 2) < 0 ||
        snd_pcm_hw_params_set_rate_near(p, hw, &rate, NULL) < 0 ||
        snd_pcm_hw_params_set_period_size_near(p, hw, &period, NULL) < 0 ||
        snd_pcm_hw_params_set_buffer_size_near(p, hw, &buffer) < 0 ||
        snd_pcm_hw_params(p, hw) < 0) {
        snd_pcm_close(p);
        return NULL;
    }
    snd_pcm_sw_params_current(p, sw);
    /* LEAD is written first, so it starts at once */
    snd_pcm_sw_params_set_start_threshold(p, sw, rx ? 1 : LEAD / 2);
    snd_pcm_sw_params(p, sw);
    snd_pcm_prepare(p);
    return p;
}

static bool play(snd_pcm_t *p, const int32_t *iq, int n, unsigned *under)
{
    for (int done = 0; done < n;) {
        snd_pcm_sframes_t w = snd_pcm_writei(p, &iq[2 * done], (snd_pcm_uframes_t)(n - done));
        if (w < 0) {
            (*under)++;
            if (snd_pcm_recover(p, (int)w, 1) < 0)
                return false;
            continue;
        }
        done += (int)w;
    }
    return true;
}

/* ---- the receiver --------------------------------------------------------------- */

static void rf_receive(uint32_t f)
{
    sx1255_reset();
    sx1255_set_rate(SX1255_RATE_125K);
    sx1255_set_rx_freq(corrected(f));
    sx1255_set_lna_gain((uint8_t)lna);
    sx1255_set_pga_gain((uint8_t)pga);
    sx1255_enable_rx(true);
    rx_agc_reapply(&agc);
}

static snd_pcm_t *speaker(void)
{
    snd_pcm_t *p;
    snd_pcm_sw_params_t *sw;
    static const int16_t z[PCM_RATE / 25];

    if (snd_pcm_open(&p, audio, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) < 0) {
        ev("ERR no speaker");
        return NULL;
    }
    if (snd_pcm_set_params(p, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1, PCM_RATE, 1, 120000) < 0) {
        ev("ERR speaker");
        snd_pcm_close(p);
        return NULL;
    }
    /* from the first write on, behind 40 ms of silence */
    snd_pcm_sw_params_alloca(&sw);
    if (snd_pcm_sw_params_current(p, sw) == 0 && snd_pcm_sw_params_set_start_threshold(p, sw, 1) == 0)
        snd_pcm_sw_params(p, sw);
    snd_pcm_writei(p, z, PCM_RATE / 25);
    return p;
}

static struct dec rxd;
static bool rxd_ok;

static void *receive(void *arg)
{
    static int32_t raw[2 * 1024];
    snd_pcm_t *p = rf_pcm(true), *spk = NULL;
    float complex dc = 0;
    long last = 0, quiet = 0;
    uint32_t f;

    (void)arg;
    if (!p)
        ev("ERR receiver");
    pthread_mutex_lock(&setl);
    f = set.freq;
    set.retune = false;
    pthread_mutex_unlock(&setl);
    if (p)
        snd_pcm_start(p);
    while (p && atomic_load(&rx_run)) {
        const int w = snd_pcm_wait(p, 200);
        snd_pcm_sframes_t n;
        bool retune;

        pthread_mutex_lock(&setl);
        retune = set.retune;
        set.retune = false;
        f = set.freq;
        pthread_mutex_unlock(&setl);
        if (retune) { /* this thread alone touches the chip while it receives */
            sx1255_set_rx_freq(corrected(f));
            dec_reset(&rxd);
            ev("RX rade %u", f);
        }
        if (w == 0)
            continue;
        n = w < 0 ? w : snd_pcm_readi(p, raw, 1024);
        if (n < 0) {
            if (snd_pcm_recover(p, (int)n, 1) < 0)
                break;
            snd_pcm_start(p);
            continue;
        }
        rx_level_feed("linht-rade", raw, (unsigned)n);
        rx_agc_poll(&agc);
        const float complex cdc = cal_tab_at(&ctab.rxdc, f), ciq = cal_rx_iq(&ctab, f, rx_agc_pga(&agc, pga));
        for (snd_pcm_sframes_t i = 0; i < n; i++) {
            const float complex z = cal_iq(raw[2 * i] / 2147483648.0f + I * (raw[2 * i + 1] / 2147483648.0f) - cdc, ciq);

            dc += 2e-4f * (z - dc);
            dec_push(&rxd, z - dc);
            if (rxd.lev)
                ev("LEV %.1f", rxd.meter.db + rx_agc_reduction(&agc));
            rxd.lev = false;
        }
        /* the speaker takes what it has room for, the rest waits */
        if (rxd.pn && !spk)
            spk = speaker();
        if (!spk) {
            rxd.pn = 0;
        } else if (rxd.pn) {
            snd_pcm_sframes_t o = snd_pcm_writei(spk, rxd.pcm, (snd_pcm_uframes_t)rxd.pn);
            if (o == -EPIPE || o == -ESTRPIPE) {
                static const int16_t z[PCM_RATE / 20];
                snd_pcm_recover(spk, (int)o, 1);
                snd_pcm_writei(spk, z, PCM_RATE / 20);
                o = snd_pcm_writei(spk, rxd.pcm, (snd_pcm_uframes_t)rxd.pn);
            }
            if (o > 0) {
                memmove(rxd.pcm, rxd.pcm + o, (size_t)(rxd.pn - o) * 2);
                rxd.pn -= (int)o;
            }
            quiet = 0;
        } else if (!rxd.sync && ++quiet > 125) { /* 1 s */
            snd_pcm_close(spk);
            spk = NULL;
        }
        if (now_s() != last) {
            last = now_s();
            if (rxd.sync)
                ev("STAT rx snr %ld offset %ld", lroundf(rxd.snr), lroundf(rxd.hz)); // no "-0"
            else
                ev("STAT idle");
        }
    }
    if (rxd.sync)
        ev("SQ closed");
    if (spk)
        snd_pcm_close(spk);
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    return NULL;
}

static pthread_t rx_t;
static bool rx_active;

static void rx_begin(void)
{
    pthread_mutex_lock(&setl);
    const uint32_t f = set.freq;
    pthread_mutex_unlock(&setl);
    dec_close(&rxd);
    rxd_ok = dec_open(&rxd);
    if (!rxd_ok) {
        ev("ERR RADE receiver");
        return;
    }
    rf_receive(f);
    atomic_store(&rx_run, true);
    rx_active = pthread_create(&rx_t, NULL, receive, NULL) == 0;
    ev("RX rade %u", f);
}

static void rx_end(void)
{
    atomic_store(&rx_run, false);
    if (rx_active)
        pthread_join(rx_t, NULL);
    rx_active = false;
}

/* ---- the transmission ------------------------------------------------------------ */

static struct enc e; /* open while no transmission runs, then of its thread */
static bool e_ok;

static void *transmit(void *arg)
{
    static RADE_COMP m[MODEM_MAX];
    static int32_t iq[2 * (MODEM_MAX * 125 / 8 + 16)];
    static int32_t quiet[2 * LEAD]; /* silence with the LO correction in it */
    unsigned under = 0;
    uint32_t f;
    float watt, db;
    int nr;
    pthread_t mt;
    snd_pcm_t *p = NULL;
    long last = 0;
    double next = 0;
    bool ok, have_mic;

    (void)arg;
    atomic_store(&beat_tx, now_s());
    pthread_mutex_lock(&setl);
    f = set.freq;
    watt = set.watt;
    db = set.mic_db;
    nr = set.nr;
    pthread_mutex_unlock(&setl);
    mic.n = mic.head = 0;
    atomic_store(&mic_run, true);
    have_mic = pthread_create(&mt, NULL, mic_thread, NULL) == 0;
    ok = have_mic && e_ok;
    if (ok) {
        enc_set(&e, watt, db);
        e.nr_on = nr & NR_TX;
        e.cor.iq = cal_tx_iq(&ctab, f, e.mix);
        e.cor.dc = cal_tx_dc(&ctab, e.mix, e.cor.dc);
        const float complex z = txcor_apply(&e.cor, 0);
        for (int i = 0; i < LEAD; i++) {
            quiet[2 * i] = full(crealf(z));
            quiet[2 * i + 1] = full(cimagf(z));
        }
        p = rf_pcm(false);
        ok = p && rf_start(f, e.mix) == 0 && play(p, quiet, LEAD, &under);
    }
    if (ok) {
        /* without samples there is no LO correction and the carrier is
         * nearly as strong as the signal: the PA only when they run */
        usleep(8000);
        rf_on();
        drift_on(&drift, mono(), watt);
        ev("TX on %u", f);
    } else {
        ev("ERR transmitter");
    }
    while (ok && !atomic_load(&tx_stop) && !quit) {
        float a[480];
        int got;
        const double t = mono();

        atomic_store(&beat_tx, now_s());
        if (t >= next) {
            drift_poll(&drift, t);
            next = t + 0.05;
        }
        if (now_s() != last) {
            last = now_s();
            ev("STAT tx %ld s drift %.1f", last - atomic_load(&tx_since), drift_hz(&drift, mono(), f));
        }
        pthread_mutex_lock(&mic.lock);
        while (mic.n > 5 * MIC_RATE / 100 * 3) { /* the clocks drift: keep the delay short */
            mic.head = (mic.head + 1) % MIC_N;
            mic.n--;
        }
        got = mic.n < 480 ? mic.n : 480;
        for (int i = 0; i < got; i++)
            a[i] = mic.s[(mic.head + i) % MIC_N];
        mic.head = (mic.head + got) % MIC_N;
        mic.n -= got;
        pthread_mutex_unlock(&mic.lock);
        if (!got) {
            /* never an empty buffer: silence into a gap of the microphone */
            snd_pcm_sframes_t left = 0;
            if (snd_pcm_state(p) == SND_PCM_STATE_RUNNING && snd_pcm_delay(p, &left) == 0 && left < 1500) {
                under++;
                ok = play(p, quiet, TAIL, &under);
            }
            usleep(3000);
            continue;
        }
        for (int i = 0; i < got && ok; i++)
            if (enc_mic(&e, a[i])) {
                /* what is written now is heard behind the buffer */
                snd_pcm_sframes_t wait = 0;
                if (snd_pcm_delay(p, &wait) != 0 || wait < 0)
                    wait = 0;
                const double hz = CENTRE + (no_drift ? 0 : drift_hz(&drift, mono() + (double)wait / RATE, f));
                ok = play(p, iq, enc_up(&e, m, enc_block(&e, m), hz, iq), &under);
            }
    }
    if (ok && !quit) { /* the end of the over, then 20 ms of nothing */
        const double hz = CENTRE + (no_drift ? 0 : drift_hz(&drift, mono() + 0.1, f));
        int n = enc_up(&e, m, enc_eoo(&e, m), hz, iq);
        if (play(p, iq, n, &under))
            play(p, quiet, TAIL, &under);
        for (int i = 0; i < 200 && !quit; i++) {
            snd_pcm_sframes_t left;
            atomic_store(&beat_tx, now_s());
            if (snd_pcm_state(p) != SND_PCM_STATE_RUNNING || snd_pcm_delay(p, &left) < 0 || left < TAIL / 2)
                break; /* the PA off before the samples end */
            usleep(3000);
        }
    }
    rf_off();
    drift_off(&drift, mono());
    atomic_store(&mic_run, false);
    if (have_mic)
        pthread_join(mt, NULL);
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    ev("TX off, underruns %u%s", under, ok ? "" : " FAILED");
    enc_close(&e);
    e_ok = enc_open(&e); /* a new one for the next */
    atomic_store(&tx_run, false);
    return NULL;
}

static void *watchdog(void *arg)
{
    (void)arg;
    for (;;) {
        usleep(500000);
        long t = now_s();
        if (t - atomic_load(&beat_main) > 8 ||
            (atomic_load(&tx_on) && (t - atomic_load(&beat_tx) > 5 ||
                                      t - atomic_load(&tx_since) > TX_MAX_S + 10))) {
            linht_ctrl_pa_enable_set(false);
            linht_ctrl_tx_rx_switch_set(false);
            linht_ctrl_red_led_set(false);
            fprintf(stderr, "linht-rade: watchdog\n");
            _exit(3);
        }
    }
    return NULL;
}

/* ---- control -------------------------------------------------------------------- */

static pthread_t tx_t;
static bool tx_active;

static bool command(const char *l)
{
    unsigned v;
    float x;

    if (sscanf(l, "ptt %u", &v) == 1) {
        if (v && !tx_active) {
            if (set.freq < F_MIN_TX || set.freq > F_MAX_TX) {
                ev("ERR TX only 420-450 MHz");
                return true;
            }
            rx_end();
            atomic_store(&tx_stop, false);
            atomic_store(&tx_run, true);
            tx_active = pthread_create(&tx_t, NULL, transmit, NULL) == 0;
            if (!tx_active)
                rx_begin();
        } else if (!v) {
            atomic_store(&tx_stop, true);
        }
        return true;
    }
    if (!strncmp(l, "quit", 4))
        return false;
    pthread_mutex_lock(&setl); /* from the next transmission on */
    if (sscanf(l, "freq %u", &v) == 1) {
        if (v >= F_MIN && v <= F_MAX) {
            set.freq = v;
            set.retune = true;
        } else {
            ev("ERR frequency");
        }
    }
    else if (sscanf(l, "power %f", &x) == 1)
        set.watt = x;
    else if (sscanf(l, "mic %f", &x) == 1 && x >= 0 && x <= 30)
        set.mic_db = x;
    else if (sscanf(l, "nr %u", &v) == 1)
        set.nr = (int)v;
    else
        ev("ERR %s", l);
    pthread_mutex_unlock(&setl);
    return true;
}

static int radio(void)
{
    char buf[512];
    size_t len = 0;
    bool go = true;
    pthread_t wt;

    if (sx1255_init(SPI_DEV, GPIO_CHIP, SX_RST_PIN) != 0) {
        ev("ERR SX1255");
        return 1;
    }
    rf_off();
    if (linht_ctrl_atten_init() == 0) {
        linht_ctrl_atten_set(1, att0);
        linht_ctrl_atten_set(2, att1);
    }
    rx_agc_init(&agc, !noagc, lna, pga, att0, att1);
    e_ok = enc_open(&e);
    if (!e_ok)
        ev("ERR RADE");
    atomic_store(&beat_main, now_s());
    if (pthread_create(&wt, NULL, watchdog, NULL) != 0)
        return 1;
    rx_begin();
    while (go && !quit) {
        struct pollfd pf = { .fd = STDIN_FILENO, .events = POLLIN };

        atomic_store(&beat_main, now_s());
        if (poll(&pf, 1, 50) > 0) {
            ssize_t n = read(STDIN_FILENO, buf + len, sizeof(buf) - 1 - len);
            char *nl;

            if (n == 0 || (n < 0 && errno != EINTR))
                break; /* whoever controls us is gone */
            if (n > 0)
                len += (size_t)n;
            buf[len] = 0;
            while (go && (nl = strchr(buf, '\n'))) {
                *nl = 0;
                go = command(buf);
                len -= (size_t)(nl + 1 - buf);
                memmove(buf, nl + 1, len + 1);
            }
            if (len == sizeof(buf) - 1)
                len = 0;
        }
        if (tx_active && atomic_load(&tx_on) && now_s() - atomic_load(&tx_since) >= TX_MAX_S &&
            !atomic_load(&tx_stop)) {
            ev("ERR TX limit %d s", TX_MAX_S);
            atomic_store(&tx_stop, true);
        }
        if (tx_active && !atomic_load(&tx_run)) {
            pthread_join(tx_t, NULL);
            tx_active = false;
            if (!quit)
                rx_begin();
        }
    }
    rx_end();
    if (tx_active) {
        atomic_store(&tx_stop, true);
        pthread_join(tx_t, NULL);
    }
    rf_off();
    sx1255_enable_rx(false);
    enc_close(&e);
    dec_close(&rxd);
    sx1255_cleanup();
    linht_ctrl_atten_cleanup();
    return 0;
}

/* a WAV file (16 bit, mono, 48 kHz) in place of the microphone, the signal as
 * float I/Q at 125 kHz before the corrections of the transmitter: a test */
static int to_file(const char *wav, const char *out)
{
    static RADE_COMP m[MODEM_MAX];
    static int32_t iq[2 * (MODEM_MAX * 125 / 8 + 16)];
    FILE *f = fopen(wav, "rb"), *o = fopen(out, "wb");
    int16_t s;
    int n;

    if (!f || !o || !enc_open(&e) || fseek(f, 44, SEEK_SET) != 0)
        return 1;
    enc_set(&e, set.watt, set.mic_db);
    e.nr_on = set.nr & NR_TX;
    txcor_init(&e.cor, NULL, 1);
    while (fread(&s, 2, 1, f) == 1)
        if (enc_mic(&e, s / 32768.0f)) {
            n = enc_up(&e, m, enc_block(&e, m), 0, iq);
            fwrite(iq, 8, (size_t)n, o);
        }
    n = enc_up(&e, m, enc_eoo(&e, m), 0, iq);
    fwrite(iq, 8, (size_t)n, o);
    enc_close(&e);
    fclose(f);
    return fclose(o) != 0;
}

/* I/Q (int32, 125 kHz) in place of the radio, the speech as a WAV at 48 kHz: a test */
static int from_file(const char *in, const char *out)
{
    FILE *f = fopen(in, "rb"), *o = fopen(out, "wb");
    static int32_t raw[2 * 1024];
    uint32_t h[11] = { 0x46464952, 0, 0x45564157, 0x20746d66, 16, 0x00010001, PCM_RATE, 2 * PCM_RATE, 0x00100002, 0x61746164, 0 };
    size_t n;
    double t = 0, worst = 0, cpu;
    uint32_t bytes = 0;
    struct timespec a, b;

    if (!f || !o || !dec_open(&rxd))
        return 1;
    fwrite(h, 4, 11, o);
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &a);
    cpu = (double)a.tv_sec + a.tv_nsec * 1e-9;
    while ((n = fread(raw, 8, 1024, f)) > 0) {
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &a);
        for (size_t i = 0; i < n; i++) {
            const bool was = rxd.sync;
            dec_push(&rxd, raw[2 * i] / 2147483648.0f + I * (raw[2 * i + 1] / 2147483648.0f));
            if (was != rxd.sync)
                ev("%.2f s: sync %d, %.1f Hz, SNR %.0f dB", t + (double)i / RATE, rxd.sync, rxd.hz, rxd.snr);
        }
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &b);
        worst = fmax(worst, (double)(b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) * 1e-9);
        t += (double)n / RATE;
        fwrite(rxd.pcm, 2, (size_t)rxd.pn, o);
        bytes += 2 * (uint32_t)rxd.pn;
        rxd.pn = 0;
    }
    cpu = (double)b.tv_sec + b.tv_nsec * 1e-9 - cpu;
    ev("%.1f s, %.1f s of speech, %.1f %% of a core, longest 8 ms block %.1f ms", t, bytes / (2.0 * PCM_RATE), 100 * cpu / (t + 1e-9), worst * 1e3);
    h[1] = 36 + bytes;
    h[10] = bytes;
    rewind(o);
    fwrite(h, 4, 11, o);
    dec_close(&rxd);
    fclose(f);
    return fclose(o) != 0;
}

static void on_signal(int s)
{
    (void)s;
    quit = 1;
}

static void usage(const char *p)
{
    fprintf(stderr,
            "usage: %s [-f HZ] [-P W] [-g MIC_DB] [-n NR] [-x PPM] [-d DAC] [-M MIX] [-o DC] [-a AUDIO]\n"
            "          [-l LNA] [-p PGA] [-A A0:A1] [-G] [-C TX_CAL] [-D] [-T WAV:OUT] [-R IQ:WAV]\n"
            "  RADE V2, receive 356 to 512 MHz, transmit 420 to 450 MHz\n"
            "  -f  the dial in USB, Hz, the signal is 1.1 to 1.9 kHz above\n"
            "  -P  power level (rf: tx_levels_lin), -g microphone gain, dB (12)\n"
            "  -n  2: noise reduction for the microphone\n"
            "  -x  frequency correction, ppm; -d DAC gain; -M -o without calibration\n"
            "  -l -p -A  receive gains and attenuators, dB, -G no receive AGC\n"
            "  -a  microphone and speaker (plughw:AUDIO), or a WAV file as the microphone\n"
            "  -D  no correction of the drift\n"
            "  -T  a WAV (48 kHz, mono, 16 bit) into I/Q (int32, 125 kHz), no radio\n"
            "  -R  such I/Q into speech (WAV), no radio\n"
            "stdin: ptt 1|0, freq HZ, power W, mic DB, nr N, quit\n"
            "stdout: RX rade HZ, SQ open|closed, LEV dBFS, STAT rx snr DB offset HZ, STAT idle, TX on HZ, STAT tx N s drift HZ, TX off, ERR ...\n", p);
}

int main(int argc, char **argv)
{
    int c, r;
    char *test = NULL, *iq = NULL;

    while ((c = getopt(argc, argv, "f:P:g:n:x:d:M:o:a:l:p:A:GC:DT:R:h")) != -1) {
        switch (c) {
        case 'f': set.freq = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'P': set.watt = (float)atof(optarg); break;
        case 'g': set.mic_db = (float)atof(optarg); break;
        case 'n': set.nr = atoi(optarg); break;
        case 'x': ppm = (float)atof(optarg); break;
        case 'd': dac = atoi(optarg); break;
        case 'M': mix0 = (float)atof(optarg); break;
        case 'o': {
            float re = 0, im = 0;
            if (sscanf(optarg, "%f%fj", &re, &im) >= 1)
                dc0 = re + im * I;
            break;
        }
        case 'a': audio = optarg; break;
        case 'C': cal_file = optarg; break;
        case 'D': no_drift = true; break;
        case 'T': test = optarg; break;
        case 'R': iq = optarg; break;
        case 'l': lna = atoi(optarg); break;
        case 'p': pga = atoi(optarg); break;
        case 'A': sscanf(optarg, "%lf:%lf", &att0, &att1); break;
        case 'G': noagc = true; break;
        default: usage(argv[0]); return c == 'h' ? 0 : 1;
        }
    }
    if (set.freq < F_MIN || set.freq > F_MAX) {
        usage(argv[0]);
        return 1;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);
    cal_tables_load(&ctab, NULL);
    drift_init(&drift);
    rade_initialize();
    if (test || iq) {
        char *from = test ? test : iq, *o = strchr(from, ':');
        if (!o) {
            usage(argv[0]);
            return 1;
        }
        *o = 0;
        r = test ? to_file(test, o + 1) : from_file(iq, o + 1);
    } else {
        r = radio();
    }
    rade_finalize();
    return r;
}
