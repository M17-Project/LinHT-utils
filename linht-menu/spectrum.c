/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * spectrum.c: see spectrum.h. A Hann window, a radix-2 FFT of 1024 points,
 * the powers summed until spec_take() fetches their mean.
 *
 * The SX1255 decimates with digital filters, the spectrum falls by about
 * 25 dB towards the edges. eq[] is the inverse of that droop, measured
 * on the noise of a LinHT (averaged left and right, smoothed over 5
 * columns, 2026-12-04): a sinc^N does not fit it to better than 3 dB.
 *
 * The receiver's DC (its offset, the LO leakage): a DC blocker, a running
 * mean of about 0.1 s subtracted from every sample. It takes away what is
 * steady, a few Hz around the middle, a signal one bin (122 to 488 Hz) off
 * the middle keeps its level.
 */
#include "spectrum.h"
#include "../rxagc/rx_level.h"

#include <alsa/asoundlib.h>
#include <complex.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

#define DEV "hw:SX1255"
#define N 1024

static snd_pcm_t *pcm;
static pthread_t thr;
static atomic_bool run;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static double acc[N]; /* summed power per bin, DC in the middle */
static unsigned blocks;
static float win[N], wnorm;
static int span; /* index into eq[] */

static const float eq[3][SPEC_W / 2] = { /* dB added, from the middle to the edge */
    {0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.1, 0.2, 0.3, 0.4, 0.4, 0.7, 0.9, 1.0, 1.2, 1.4, 1.5, 1.7, 1.8, 2.0, 2.3, 2.5, 2.7, 3.0, 3.2, 3.3, 3.7, 4.0, 4.3, 4.6, 4.9, 5.2, 5.5, 5.8, 6.1, 6.5, 6.9, 7.2, 7.6, 7.9, 8.2, 8.7, 9.1, 9.5, 10.0, 10.5, 10.8, 11.2, 11.7, 12.1, 12.7, 13.2, 13.6, 14.1, 14.7, 15.1, 15.7, 16.4, 16.9, 17.5, 18.1, 18.6, 19.1, 19.7, 20.3, 20.9, 21.5, 22.0, 22.6, 23.1, 23.5, 23.8, 24.3, 24.5, 24.6}, /* 500k */
    {0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.1, 0.3, 0.3, 0.4, 0.5, 0.5, 0.5, 0.6, 0.5, 0.6, 0.8, 1.1, 1.2, 1.5, 1.6, 1.8, 2.0, 2.2, 2.2, 2.3, 2.5, 2.7, 3.0, 3.4, 3.7, 3.9, 4.0, 4.2, 4.4, 4.7, 5.0, 5.4, 5.7, 6.0, 6.4, 6.6, 6.9, 7.2, 7.6, 7.8, 8.3, 8.7, 9.1, 9.5, 10.0, 10.4, 10.9, 11.3, 11.7, 11.9, 12.4, 12.8, 13.3, 13.9, 14.5, 15.0, 15.4, 15.8, 16.3, 16.8, 17.4, 18.1, 18.7, 19.2, 19.8, 20.3, 20.8, 21.3, 21.8, 22.2, 22.5, 22.9, 23.1, 23.2}, /* 250k */
    {0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.3, 0.3, 0.4, 0.5, 0.7, 0.8, 0.9, 1.0, 1.1, 1.3, 1.4, 1.5, 1.8, 2.0, 1.9, 2.1, 2.3, 2.5, 2.7, 3.1, 3.1, 3.4, 3.6, 3.9, 4.2, 4.7, 5.0, 5.2, 5.4, 5.8, 6.1, 6.4, 6.8, 7.2, 7.5, 7.9, 8.2, 8.6, 9.0, 9.0, 9.4, 9.9, 10.3, 10.7, 11.5, 11.9, 12.4, 12.8, 13.3, 13.8, 14.3, 14.7, 15.3, 15.8, 16.3, 16.5, 17.0, 17.4, 18.0, 18.5, 19.3, 19.8, 20.5, 20.9, 21.3, 21.7, 22.0, 22.2, 22.2}, /* 125k */
};
#define DC_HZ 2.0 /* cut-off of the DC blocker */
static const double rates[3] = { 500000, 250000, 125000 };

static void fft(float complex *x)
{
    for (unsigned i = 1, j = 0; i < N; i++) { /* bit reversal */
        unsigned bit = N >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j |= bit;
        if (i < j) {
            float complex t = x[i];
            x[i] = x[j];
            x[j] = t;
        }
    }
    for (unsigned len = 2; len <= N; len <<= 1) {
        float complex w = cexpf(-2.0f * (float)M_PI * I / (float)len);
        for (unsigned i = 0; i < N; i += len) {
            float complex u = 1;
            for (unsigned k = 0; k < len / 2; k++) {
                float complex a = x[i + k], b = x[i + k + len / 2] * u;
                x[i + k] = a + b;
                x[i + k + len / 2] = a - b;
                u *= w;
            }
        }
    }
}

static float complex cal_dc, cal_iq; /* spec_cal */

void spec_cal(float complex dc, float complex iq)
{
    cal_dc = dc;
    cal_iq = iq;
}

static void *reader(void *arg)
{
    static int32_t raw[2 * N];
    static float complex x[N];
    double p[N];
    /* the DC estimate goes on from block to block, its first value from the
     * first block so that it does not start far off */
    const double a = 2 * M_PI * DC_HZ / rates[span];
    double complex dc = 0;
    bool first = true;

    (void)arg;
    while (atomic_load(&run)) {
        snd_pcm_sframes_t got = 0;

        while (got < N && atomic_load(&run)) {
            /* at most 100 ms without a look at run: spec_stop waits for it */
            int w = snd_pcm_wait(pcm, 100);
            if (w == 0)
                continue;
            snd_pcm_sframes_t r = w < 0 ? w : snd_pcm_readi(pcm, raw + 2 * got, N - got);
            if (r < 0) {
                if (snd_pcm_recover(pcm, (int)r, 1) < 0)
                    return NULL;
                snd_pcm_start(pcm);
                continue;
            }
            got += r;
        }
        if (got < N)
            break;
        rx_level_feed("spectrum", raw, N); /* for the AGC */
        if (first) {
            for (unsigned i = 0; i < N; i++)
                dc += (raw[2 * i] + I * (double)raw[2 * i + 1]) / 2147483648.0;
            dc /= N;
            first = false;
        }
        const float complex cdc = cal_dc, ciq = cal_iq;
        for (unsigned i = 0; i < N; i++) {
            double complex v = (raw[2 * i] + I * (double)raw[2 * i + 1]) / 2147483648.0;
            v -= cdc; /* Setup > Calibration: the DC, then the IQ correction */
            v -= ciq * conj(v);
            dc += a * (v - dc);
            x[i] = (float complex)(v - dc) * win[i];
        }
        fft(x);
        for (unsigned i = 0; i < N; i++) /* negative frequencies first */
            p[(i + N / 2) % N] = crealf(x[i] * conjf(x[i])) / wnorm;
        pthread_mutex_lock(&lock);
        for (unsigned i = 0; i < N; i++)
            acc[i] += p[i];
        blocks++;
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}

int spec_start(int span_idx)
{
    snd_pcm_hw_params_t *hw;
    unsigned rate = 96000; /* nominal: the SX1255 is the clock master */
    double sum = 0;

    if (pcm)
        return 0;
    span = span_idx < 0 || span_idx > 2 ? 0 : span_idx;
    for (unsigned i = 0; i < N; i++) {
        win[i] = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * i / N);
        sum += win[i];
    }
    wnorm = (float)(sum * sum); /* a full scale tone gives 0 dB */
    if (snd_pcm_open(&pcm, DEV, SND_PCM_STREAM_CAPTURE, 0) < 0) {
        pcm = NULL;
        return -1;
    }
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(pcm, hw);
    if (snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED) < 0 ||
        snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S32_LE) < 0 ||
        snd_pcm_hw_params_set_channels(pcm, hw, 2) < 0 ||
        snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, NULL) < 0 ||
        snd_pcm_hw_params(pcm, hw) < 0 || snd_pcm_prepare(pcm) < 0 ||
        snd_pcm_start(pcm) < 0) {
        snd_pcm_close(pcm);
        pcm = NULL;
        return -1;
    }
    pthread_mutex_lock(&lock);
    memset(acc, 0, sizeof(acc));
    blocks = 0;
    pthread_mutex_unlock(&lock);
    atomic_store(&run, true);
    if (pthread_create(&thr, NULL, reader, NULL) != 0) {
        atomic_store(&run, false);
        snd_pcm_close(pcm);
        pcm = NULL;
        return -1;
    }
    return 0;
}

void spec_stop(void)
{
    if (!pcm)
        return;
    atomic_store(&run, false);
    pthread_join(thr, NULL); /* within 100 ms, see reader() */
    snd_pcm_drop(pcm);
    snd_pcm_close(pcm);
    pcm = NULL;
}

bool spec_take(float db[SPEC_W])
{
    double p[N];
    unsigned n;

    pthread_mutex_lock(&lock);
    n = blocks;
    memcpy(p, acc, sizeof(p));
    memset(acc, 0, sizeof(acc));
    blocks = 0;
    pthread_mutex_unlock(&lock);
    if (!n)
        return false;
    for (unsigned c = 0; c < SPEC_W; c++) {
        unsigned a = c * N / SPEC_W, b = (c + 1) * N / SPEC_W;
        double m = 0;
        for (unsigned i = a; i < b; i++)
            if (p[i] > m)
                m = p[i];
        unsigned e = c >= SPEC_W / 2 ? c - SPEC_W / 2 : SPEC_W / 2 - 1 - c;
        db[c] = (float)(10 * log10(m / n + 1e-20)) + eq[span][e];
    }
    return true;
}
