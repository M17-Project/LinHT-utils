/* SPDX-License-Identifier: GPL-3.0-or-later */
/* tonegen.c: see tonegen.h */
#include "tonegen.h"

#include <alsa/asoundlib.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>

#define SR 48000
#define N 480 /* 10 ms */
#define SWEEP_S 5.0
#define SWEEP_FROM 100.0
#define LEVEL 0.5 /* of full scale, about as loud as the radio modes */

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static enum tone_wave wave;
static double hz = 1000;
static double ph, at, amp; /* turns, 0..1 of the sweep, the level now */
static snd_pcm_t *pcm;
static pthread_t thr;
static atomic_bool run;

void tonegen_set(enum tone_wave w, int f)
{
    pthread_mutex_lock(&lock);
    if (w != wave)
        at = 0;
    wave = w;
    hz = f;
    pthread_mutex_unlock(&lock);
}

/* A square wave with steps at whole samples has tones that do not belong to
 * it: the steps are rounded over two samples (PolyBLEP) */
static double blep(double p, double d)
{
    if (p < d) {
        p /= d;
        return p + p - p * p - 1;
    }
    if (p > 1 - d) {
        p = (p - 1) / d;
        return p * p + p + p + 1;
    }
    return 0;
}

void tonegen_make(short *out, int n)
{
    pthread_mutex_lock(&lock);
    for (int i = 0; i < n; i++) {
        double f = hz, v;

        if (wave == TW_SWEEP) {
            f = SWEEP_FROM * pow(hz / SWEEP_FROM, at);
            at += 1 / (SWEEP_S * SR);
            if (at >= 1)
                at = 0;
        }
        const double d = f / SR;
        if (wave == TW_SQUARE)
            /* 0.5: about as loud as the sine */
            v = 0.5 * ((ph < 0.5 ? 1 : -1) + blep(ph, d) - blep(ph + 0.5 - floor(ph + 0.5), d));
        else
            v = sin(2 * M_PI * ph);
        ph += d;
        ph -= floor(ph);
        amp += (LEVEL - amp) * 0.002; /* 10 ms, no click */
        out[i] = (short)lrint(v * amp * 32000);
    }
    pthread_mutex_unlock(&lock);
}

static void *play(void *arg)
{
    short mono[N], b[2 * N];

    (void)arg;
    while (atomic_load(&run)) {
        tonegen_make(mono, N);
        for (int i = 0; i < N; i++)
            b[2 * i] = b[2 * i + 1] = mono[i];
        snd_pcm_sframes_t w = snd_pcm_writei(pcm, b, N);
        if (w < 0 && snd_pcm_recover(pcm, (int)w, 1) < 0)
            break;
    }
    atomic_store(&run, false);
    return NULL;
}

bool tonegen_on(void)
{
    return atomic_load(&run);
}

bool tonegen_start(void)
{
    static const char *const names[] = { "plug:dmix_48000", "plughw:AUDIO", "default" };

    tonegen_stop();
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]) && !pcm; i++) {
        if (snd_pcm_open(&pcm, names[i], SND_PCM_STREAM_PLAYBACK, 0) < 0) {
            pcm = NULL;
        } else if (snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, SR,
                                      1, 60000) < 0) {
            snd_pcm_close(pcm);
            pcm = NULL;
        }
    }
    if (!pcm)
        return false;
    amp = ph = at = 0;
    atomic_store(&run, true);
    if (pthread_create(&thr, NULL, play, NULL) != 0) {
        atomic_store(&run, false);
        snd_pcm_close(pcm);
        pcm = NULL;
    }
    return pcm != NULL;
}

void tonegen_stop(void)
{
    if (!pcm)
        return;
    atomic_store(&run, false);
    pthread_join(thr, NULL);
    snd_pcm_drop(pcm);
    snd_pcm_close(pcm);
    pcm = NULL;
}
