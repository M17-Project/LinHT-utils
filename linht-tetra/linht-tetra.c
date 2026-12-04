/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-tetra: TETRA receiver and transmitter of the LinHT, TMO and DMO,
 * without GNU Radio. libtetra decodes and builds the bursts, OpenACELP is
 * the speech codec, the SX1255 runs at 125 kS/s over ALSA. zmq_proxy must
 * not run, it holds the same sound card.
 *
 * Commands on stdin, one per line:
 *   ptt 1 | ptt 0     transmit, receive
 *   freq HZ           receive and transmit frequency
 *   mode tmo | dmo
 *   sds SSI TEXT      send a text message (SDS) to SSI, an ISSI or a group
 *   quit              also the end of the input
 * Lines on stdout: RX, TX, SYNC, CELL, CALL, CHANNEL, TALK, TEXT, STAT, ERR.
 *
 * The transmitter is switched off when the program ends, on SIGTERM, after
 * TX_MAX_S and when one of its threads hangs.
 */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <complex.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <liblinht-ctrl.h>
#include <openacelp.h>
#include <sx1255.h>
#include <tetra/tetra.h>

#include "dem.h"
#include "mod.h"
#include "slots.h"

#define SPI_DEV "/dev/spidev0.0"
#define GPIO_CHIP "/dev/gpiochip0"
#define SX_RST_PIN 22
#define RF_CAPTURE "hw:SX1255"
#define RF_PLAYBACK "hw:SX1255,1"
#define AUDIO_DEV "plughw:AUDIO"
#define TX_MAX_S 180
#define F_MIN 356000000u    /* receive: the PLL of the SX1255 locks down to 356 MHz */
#define F_MIN_TX 420000000u /* transmit: 420 to 450 MHz only */
#define F_MAX_TX 450000000u
#define F_MAX 510000000u

static struct {
    struct slots_cfg s;
    float mix, amplitude, atten0, atten1, ppm;
    int lna, pga;
    const char *cal;
    bool tone;
} cfg = {
    /* MNI 260-1717 (Poland, no convention there yet), group 1000, ISSI =
     * the DMR ID. Options -c, -u and -g change them. */
    .s = { false, 260, 1717, 1, 2605336, 1000, 433475000 },
    .mix = -19.5f, .amplitude = 0.8f, .lna = 20, .pga = 24,
    .cal = "/var/lib/linht/factory/tx_cal.yaml",
};

static volatile sig_atomic_t quit_sig;
static atomic_bool rx_run, tx_run, tx_stop, tx_on;
static atomic_long beat_main, beat_tx, tx_since;
static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;
static char sds_text[SDS_MAX + 1]; /* the message being sent */

static long now_s(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    va_list ap;

    pthread_mutex_lock(&out_lock);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
    pthread_mutex_unlock(&out_lock);
}

/* ---- RF --------------------------------------------------------------- */

/* also the TX stage: while it runs, the receiver is 4 dB less sensitive */
static void rf_off(void)
{
    linht_ctrl_pa_enable_set(false); /* board PA first */
    sx1255_enable_tx_pa(false);
    sx1255_enable_tx(false);
    linht_ctrl_tx_rx_switch_set(false);
    linht_ctrl_red_led_set(false);
    atomic_store(&tx_on, false);
}

static void sx_setup(void);

static int rf_on(void)
{
    sx1255_enable_rx(false);
    /* Without the reset, all but the first transmission are noise. Leaving
     * the TX stage on instead costs 4 dB of receiver sensitivity. */
    sx_setup();
    sx1255_enable_tx(true);
    if (sx1255_wait_pll_lock(true, false, 200000) != 0) {
        sx1255_enable_tx(false);
        return -1;
    }
    atomic_store(&tx_since, now_s());
    atomic_store(&tx_on, true);
    sx1255_enable_tx_pa(true);
    linht_ctrl_tx_rx_switch_set(true);
    linht_ctrl_pa_enable_set(true); /* board PA last */
    linht_ctrl_red_led_set(true);
    return 0;
}

static void rf_tune(uint32_t f)
{
    uint32_t hz = (uint32_t)llround(f * (1.0 + cfg.ppm * 1e-6));

    sx1255_set_rx_freq(hz);
    sx1255_set_tx_freq(hz);
}

static void sx_setup(void)
{
    sx1255_reset();
    sx1255_set_rate(SX1255_RATE_125K);
    rf_tune(cfg.s.freq);
    sx1255_set_lna_gain((uint8_t)cfg.lna);
    sx1255_set_pga_gain((uint8_t)cfg.pga);
    sx1255_set_dac_gain(0);
    sx1255_set_mixer_gain(cfg.mix);
}

/* A thread hangs or the transmission is too long: off, without its help. */
static void *watchdog(void *arg)
{
    (void)arg;
    for (;;) {
        long t;

        usleep(500000);
        t = now_s();
        if (t - atomic_load(&beat_main) > 8 ||
            (atomic_load(&tx_on) &&
             (t - atomic_load(&beat_tx) > 5 ||
              t - atomic_load(&tx_since) > TX_MAX_S + 10))) {
            linht_ctrl_pa_enable_set(false);
            linht_ctrl_tx_rx_switch_set(false);
            linht_ctrl_red_led_set(false);
            fprintf(stderr, "linht-tetra: watchdog\n");
            _exit(3); /* linht-tx-off does the SX1255 */
        }
    }
    return NULL;
}

/* ---- sound cards ------------------------------------------------------ */

static snd_pcm_t *pcm_open(const char *dev, snd_pcm_stream_t dir,
                           snd_pcm_format_t fmt, unsigned ch, unsigned rate,
                           snd_pcm_uframes_t period, snd_pcm_uframes_t buffer,
                           snd_pcm_uframes_t start)
{
    snd_pcm_t *p;
    snd_pcm_hw_params_t *hw;
    snd_pcm_sw_params_t *sw;
    int r = snd_pcm_open(&p, dev, dir, 0);

    if (r < 0) {
        say("ERR %s: %s", dev, snd_strerror(r));
        return NULL;
    }
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_sw_params_alloca(&sw);
    snd_pcm_hw_params_any(p, hw);
    if ((r = snd_pcm_hw_params_set_access(p, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
        (r = snd_pcm_hw_params_set_format(p, hw, fmt)) < 0 ||
        (r = snd_pcm_hw_params_set_channels(p, hw, ch)) < 0 ||
        /* the SX1255 is the clock master, there the rate is nominal */
        (r = snd_pcm_hw_params_set_rate_near(p, hw, &rate, NULL)) < 0 ||
        (r = snd_pcm_hw_params_set_period_size_near(p, hw, &period, NULL)) < 0 ||
        (r = snd_pcm_hw_params_set_buffer_size_near(p, hw, &buffer)) < 0 ||
        (r = snd_pcm_hw_params(p, hw)) < 0) {
        say("ERR %s: %s", dev, snd_strerror(r));
        snd_pcm_close(p);
        return NULL;
    }
    snd_pcm_sw_params_current(p, sw);
    snd_pcm_sw_params_set_start_threshold(p, sw, start);
    snd_pcm_sw_params_set_avail_min(p, sw, period);
    snd_pcm_sw_params(p, sw);
    snd_pcm_prepare(p);
    return p;
}

/* ---- speaker ---------------------------------------------------------- */

#define SPK_FRAMES 64
static struct {
    int16_t pcm[SPK_FRAMES][OA_FRAME_SAMPLES];
    unsigned head, n;
    pthread_mutex_t lock;
} spk = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void spk_push(const int16_t *pcm)
{
    pthread_mutex_lock(&spk.lock);
    if (spk.n < SPK_FRAMES)
        memcpy(spk.pcm[(spk.head + spk.n++) % SPK_FRAMES], pcm,
               sizeof(spk.pcm[0]));
    pthread_mutex_unlock(&spk.lock);
}

static bool spk_pop(int16_t *pcm)
{
    bool ok;

    pthread_mutex_lock(&spk.lock);
    ok = spk.n > 0;
    if (ok) {
        memcpy(pcm, spk.pcm[spk.head], sizeof(spk.pcm[0]));
        spk.head = (spk.head + 1) % SPK_FRAMES;
        spk.n--;
    }
    pthread_mutex_unlock(&spk.lock);
    return ok;
}

/* plays what comes, with a buffer for the gap of frame 18 (113 ms) */
static void *speaker(void *arg)
{
    snd_pcm_t *p = NULL;
    int16_t pcm[OA_FRAME_SAMPLES];
    int idle = 0;

    (void)arg;
    for (;;) {
        unsigned n;

        pthread_mutex_lock(&spk.lock);
        n = spk.n;
        pthread_mutex_unlock(&spk.lock);
        if (!p && (n < 6 || atomic_load(&tx_run))) {
            usleep(10000);
            continue;
        }
        if (!p) {
            p = pcm_open(AUDIO_DEV, SND_PCM_STREAM_PLAYBACK,
                         SND_PCM_FORMAT_S16_LE, 1, 8000, 240, 1920, 480);
            idle = 0;
            if (!p) {
                sleep(1);
                continue;
            }
        }
        if (spk_pop(pcm)) {
            idle = 0;
        } else {
            memset(pcm, 0, sizeof(pcm));
            idle++;
        }
        if (idle > 33 || atomic_load(&tx_run)) {
            snd_pcm_drop(p);
            snd_pcm_close(p);
            p = NULL;
            continue;
        }
        snd_pcm_sframes_t w = snd_pcm_writei(p, pcm, OA_FRAME_SAMPLES);
        if (w < 0 && snd_pcm_recover(p, (int)w, 1) < 0) {
            snd_pcm_close(p);
            p = NULL;
        }
    }
    return NULL;
}

/* ---- receiver --------------------------------------------------------- */

static struct tetra_tmo_rx tmo;
static struct tetra_dmo_rx dmo;
static struct tetra_speech_ws speech_ws;
static oa_dec_t voice;
static unsigned rx_frames, rx_bad;
static uint32_t talker;

static const char *const call_name[] = {
    "setup", "connect", "granted", "ceased", "late entry", "info", "release",
    "alert", "proceeding", "wait", "interrupt", "continue", "restore", "demand",
};
static const char *const chan_name[] = { "free", "occupied", "reserved",
                                         "sds" };

static void on_event(void *user, const struct tetra_event *e)
{
    (void)user;
    switch (e->type) {
    case TETRA_EV_SYNC:
        say("SYNC %d", e->u.sync.locked);
        break;
    case TETRA_EV_CELL:
        say("CELL %u-%u cc %u", e->u.cell->mcc, e->u.cell->mnc,
            e->u.cell->colour_code);
        break;
    case TETRA_EV_CHANNEL:
        say("CHANNEL %s %u", chan_name[e->u.channel.state & 3],
            e->u.channel.master_ssi);
        break;
    case TETRA_EV_CALL: {
        const struct tetra_call *k = &e->u.call;

        say("CALL %s %u > %u%s",
            (unsigned)k->what < sizeof(call_name) / sizeof(call_name[0])
                ? call_name[k->what] : "?",
            k->src_ssi, k->dst_ssi, k->encrypted ? " encrypted" : "");
        break;
    }
    case TETRA_EV_SDS: {
        struct tetra_sds_text t;
        char txt[512];

        if (tetra_sds_parse_text(&e->u.sds, &t) == 0 &&
            tetra_sds_text_utf8(&t, txt, sizeof(txt)) >= 0)
            say("TEXT %u > %u %s", e->u.sds.src_ssi, e->u.sds.dst_ssi, txt);
        break;
    }
    case TETRA_EV_TRAFFIC: {
        struct tetra_speech sp;
        int16_t pcm[OA_FRAME_SAMPLES];

        tetra_speech_decode(&speech_ws, &e->u.traffic, &sp);
        if (e->u.traffic.talker_ssi != talker) {
            talker = e->u.traffic.talker_ssi;
            say("TALK %u", talker);
        }
        for (int f = 0; f < 2; f++) {
            rx_frames++;
            rx_bad += sp.bfi[f] != 0;
            oa_dec_frame(&voice, sp.bits[f], sp.bfi[f], pcm);
            spk_push(pcm);
        }
        break;
    }
    default:
        break;
    }
}

static void on_soft(void *user, const int8_t *s, unsigned n)
{
    (void)user;
    if (cfg.s.dmo)
        tetra_dmo_push_soft(&dmo, s, n);
    else
        tetra_tmo_push_soft(&tmo, s, n);
}

static void *rx_thread(void *arg)
{
    static int32_t raw[2 * 1024];
    static float complex x[1024];
    struct tetra_rx_config rc;
    float complex dc = 0;
    long last = now_s();
    unsigned long over = 0;
    unsigned unlocked = 0;
    struct dem *d = dem_new(MOD_RATE, on_soft, NULL);
    snd_pcm_t *p = pcm_open(RF_CAPTURE, SND_PCM_STREAM_CAPTURE,
                            SND_PCM_FORMAT_S32_LE, 2, 96000, 1024, 16384, 1);

    (void)arg;
    memset(&rc, 0, sizeof(rc));
    rc.cb = on_event;
    rc.promiscuous = true;
    tetra_tmo_init(&tmo, &rc);
    tetra_dmo_init(&dmo, &rc);
    oa_dec_init(&voice, &oa_tables_tetra);
    rx_frames = rx_bad = 0;
    talker = 0;
    if (p)
        snd_pcm_start(p);
    while (p && d && atomic_load(&rx_run)) {
        double pw = 0;
        snd_pcm_sframes_t n;
        int w = snd_pcm_wait(p, 200);

        if (w == 0)
            continue;
        n = w < 0 ? w : snd_pcm_readi(p, raw, 1024);
        if (n < 0) {
            over++;
            if (snd_pcm_recover(p, (int)n, 1) < 0)
                break;
            snd_pcm_start(p);
            continue;
        }
        for (snd_pcm_sframes_t i = 0; i < n; i++) {
            float complex v = (raw[2 * i] + I * (float)raw[2 * i + 1]) / 2147483648.f;

            dc += 2e-5f * (v - dc); /* the DC offset of the SX1255 */
            x[i] = v - dc;
            pw += crealf(x[i]) * crealf(x[i]) + cimagf(x[i]) * cimagf(x[i]);
        }
        dem_push(d, x, (unsigned)n);
        /* a continuous signal gives no power jump to start from */
        if (!cfg.s.dmo && !tetra_tmo_locked(&tmo) && ++unlocked >= 40) {
            unlocked = 0;
            dem_reacquire(d);
        }
        if (now_s() != last) {
            last = now_s();
            say("STAT level %.1f offset %.0f frames %u bad %u overruns %lu",
                n ? 10 * log10(pw / n + 1e-15) : -150.0, dem_offset_hz(d),
                rx_frames, rx_bad, over);
        }
    }
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    dem_free(d);
    return NULL;
}

/* ---- microphone ------------------------------------------------------- */

#define MIC_FRAMES 32
static struct {
    uint8_t bits[MIC_FRAMES][SPEECH_BITS];
    unsigned head, n, empty, dropped, used;
    pthread_mutex_t lock;
} mic = { .lock = PTHREAD_MUTEX_INITIALIZER };
static uint8_t silence[SPEECH_BITS];

static void *mic_thread(void *arg)
{
    static oa_enc_t enc;
    int16_t pcm[OA_FRAME_SAMPLES];
    uint8_t bits[SPEECH_BITS];
    unsigned long t = 0;
    snd_pcm_t *p;

    (void)arg;
    oa_enc_init(&enc, &oa_tables_tetra);
    p = pcm_open(AUDIO_DEV, SND_PCM_STREAM_CAPTURE, SND_PCM_FORMAT_S16_LE, 1,
                 8000, 240, 1920, 1);
    if (p)
        snd_pcm_start(p);
    while (p && atomic_load(&tx_run)) {
        snd_pcm_sframes_t got = 0;
        int w = snd_pcm_wait(p, 200);

        if (w == 0)
            continue;
        if (w < 0) {
            if (snd_pcm_recover(p, w, 1) < 0)
                break;
            snd_pcm_start(p);
            continue;
        }
        while (got < OA_FRAME_SAMPLES && atomic_load(&tx_run)) {
            snd_pcm_sframes_t r = snd_pcm_readi(p, pcm + got, OA_FRAME_SAMPLES - got);

            if (r < 0) {
                if (snd_pcm_recover(p, (int)r, 1) < 0)
                    goto out;
                snd_pcm_start(p);
                continue;
            }
            got += r;
        }
        if (cfg.tone) /* 1 kHz, for tests */
            for (int i = 0; i < OA_FRAME_SAMPLES; i++, t++)
                pcm[i] = (int16_t)(8000 * sin(2 * M_PI * 1000 * t / 8000.0));
        oa_enc_frame(&enc, pcm, bits);
        pthread_mutex_lock(&mic.lock);
        if (mic.n >= 10) { /* the sound cards drift: keep the delay small */
            mic.head = (mic.head + 1) % MIC_FRAMES;
            mic.n--;
            mic.dropped++;
        }
        memcpy(mic.bits[(mic.head + mic.n++) % MIC_FRAMES], bits, SPEECH_BITS);
        pthread_mutex_unlock(&mic.lock);
    }
out:
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    return NULL;
}

static void next_speech(void *user, uint8_t bits[SPEECH_BITS])
{
    (void)user;
    pthread_mutex_lock(&mic.lock);
    if (mic.n) {
        memcpy(bits, mic.bits[mic.head], SPEECH_BITS);
        mic.head = (mic.head + 1) % MIC_FRAMES;
        mic.n--;
        mic.used++;
    } else {
        memcpy(bits, silence, SPEECH_BITS);
        mic.empty++;
    }
    pthread_mutex_unlock(&mic.lock);
}

/* ---- transmitter ------------------------------------------------------ */

static bool tx_write(snd_pcm_t *p, const float complex *x, unsigned n,
                     unsigned *under)
{
    static int32_t raw[2 * MOD_MAX];
    unsigned done = 0;

    for (unsigned i = 0; i < n; i++) {
        float re = fminf(0.99f, fmaxf(-0.99f, crealf(x[i])));
        float im = fminf(0.99f, fmaxf(-0.99f, cimagf(x[i])));

        raw[2 * i] = (int32_t)(re * 2147483647.f);
        raw[2 * i + 1] = (int32_t)(im * 2147483647.f);
    }
    while (done < n) {
        snd_pcm_sframes_t w;
        int r = snd_pcm_state(p) == SND_PCM_STATE_RUNNING ? snd_pcm_wait(p, 500) : 1;

        if (r == 0)
            return false; /* the card does not move */
        w = r < 0 ? r : snd_pcm_writei(p, raw + 2 * done, n - done);
        if (w < 0) {
            if (w == -EPIPE)
                (*under)++;
            if (snd_pcm_recover(p, (int)w, 1) < 0)
                return false;
            continue;
        }
        done += (unsigned)w;
    }
    return true;
}

static void *tx_thread(void *arg)
{
    static struct mod m;
    static float complex x[MOD_MAX];
    struct slots s;
    struct tx_cal cal;
    uint8_t bits[SLOT_BITS];
    pthread_t mt;
    unsigned under = 0, slots = 0, n;
    long last = 0;
    bool have_cal, active, ok = true, have_mic;
    snd_pcm_t *p;

    (void)arg;
    atomic_store(&beat_tx, now_s());
    have_cal = tx_cal_load(cfg.cal, cfg.mix, cfg.amplitude, &cal);
    if (!have_cal)
        say("ERR no TX calibration for mixer %.1f amplitude %.1f", cfg.mix,
            cfg.amplitude);
    mod_init(&m, have_cal ? &cal : NULL, have_cal ? cfg.amplitude : 0.5f);
    memset(silence, 0, sizeof(silence));
    {
        static oa_enc_t e;
        int16_t zero[OA_FRAME_SAMPLES] = { 0 };

        oa_enc_init(&e, &oa_tables_tetra);
        for (int i = 0; i < 4; i++)
            oa_enc_frame(&e, zero, silence);
    }
    pthread_mutex_lock(&mic.lock);
    mic.head = mic.n = mic.empty = mic.dropped = mic.used = 0;
    pthread_mutex_unlock(&mic.lock);
    slots_init(&s, &cfg.s, next_speech, NULL);

    p = pcm_open(RF_PLAYBACK, SND_PCM_STREAM_PLAYBACK, SND_PCM_FORMAT_S32_LE, 2,
                 96000, 1024, 8192, 4096);
    /* a text message has no speech */
    have_mic = !cfg.s.sds && pthread_create(&mt, NULL, mic_thread, NULL) == 0;
    if (!p || rf_on() != 0) {
        say("ERR transmitter");
        ok = false;
    }
    if (ok)
        say("TX on");
    /* the first speech arrives while two silent slots are sent */
    for (int i = 0; ok && i < 2; i++) {
        n = mod_slot(&m, NULL, false, cfg.s.dmo, x);
        ok = tx_write(p, x, n, &under);
    }
    while (ok) {
        atomic_store(&beat_tx, now_s());
        if (now_s() != last) {
            last = now_s();
            say("STAT tx %ld s", last - atomic_load(&tx_since));
        }
        if (atomic_load(&tx_stop) || quit_sig)
            slots_stop(&s);
        if (quit_sig || !slots_next(&s, bits, &active))
            break;
        n = mod_slot(&m, bits, active, cfg.s.dmo, x);
        ok = tx_write(p, x, n, &under);
        slots++;
    }
    /* what is still in the buffer (up to 8192 samples, 66 ms) */
    for (int i = 0; ok && !quit_sig && i < 2; i++) {
        n = mod_slot(&m, NULL, false, cfg.s.dmo, x);
        ok = tx_write(p, x, n, &under);
    }
    for (int i = 0; ok && !quit_sig && i < 40; i++) {
        snd_pcm_sframes_t left;

        if (snd_pcm_state(p) != SND_PCM_STATE_RUNNING ||
            snd_pcm_delay(p, &left) < 0 || left < 600)
            break;
        usleep(3000);
    }
    rf_off();
    atomic_store(&tx_run, false);
    if (have_mic)
        pthread_join(mt, NULL);
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    if (cfg.s.sds)
        say("SENT %u %s", cfg.s.sds_dst, ok ? "ok" : "FAILED");
    say("TX off, slots %u speech %u empty %u dropped %u underruns %u%s", slots,
        mic.used, mic.empty, mic.dropped, under, ok ? "" : " FAILED");
    cfg.s.sds = NULL;
    return NULL;
}

/* ---- control ---------------------------------------------------------- */

static pthread_t rx_t, tx_t;
static bool rx_active, tx_active;

static void rx_start(void)
{
    sx1255_enable_rx(true);
    atomic_store(&rx_run, true);
    rx_active = pthread_create(&rx_t, NULL, rx_thread, NULL) == 0;
    say("RX %s %u", cfg.s.dmo ? "dmo" : "tmo", cfg.s.freq);
}

static void rx_stop(void)
{
    atomic_store(&rx_run, false);
    if (rx_active)
        pthread_join(rx_t, NULL);
    rx_active = false;
}

static void on_signal(int s)
{
    quit_sig = s;
}

static bool command(char *line)
{
    unsigned v;
    char w[8];

    if (sscanf(line, "ptt %u", &v) == 1) {
        if (v && !tx_active && (cfg.s.freq < F_MIN_TX || cfg.s.freq > F_MAX_TX)) {
            say("ERR TX only %u-%u MHz", F_MIN_TX / 1000000, F_MAX_TX / 1000000);
        } else if (v && !tx_active) {
            rx_stop();
            atomic_store(&tx_stop, false);
            atomic_store(&tx_run, true);
            tx_active = pthread_create(&tx_t, NULL, tx_thread, NULL) == 0;
            if (!tx_active) {
                atomic_store(&tx_run, false);
                rx_start();
            }
        } else if (!v) {
            atomic_store(&tx_stop, true);
        }
    } else if (!strncmp(line, "sds ", 4)) {
        char *end;
        unsigned long dst = strtoul(line + 4, &end, 10);

        if (tx_active || end == line + 4 || *end != ' ' || !end[1] ||
            dst == 0 || dst > 0xffffff) {
            say("ERR sds");
        } else if (cfg.s.freq < F_MIN_TX || cfg.s.freq > F_MAX_TX) {
            say("ERR TX only %u-%u MHz", F_MIN_TX / 1000000, F_MAX_TX / 1000000);
        } else {
            snprintf(sds_text, sizeof(sds_text), "%s", end + 1);
            cfg.s.sds = sds_text;
            cfg.s.sds_dst = (uint32_t)dst;
            rx_stop();
            atomic_store(&tx_stop, false);
            atomic_store(&tx_run, true);
            tx_active = pthread_create(&tx_t, NULL, tx_thread, NULL) == 0;
            if (!tx_active) {
                atomic_store(&tx_run, false);
                cfg.s.sds = NULL;
                rx_start();
            }
        }
    } else if (sscanf(line, "freq %u", &v) == 1) {
        if (v < F_MIN || v > F_MAX || tx_active) {
            say("ERR freq");
        } else {
            rx_stop();
            cfg.s.freq = v;
            rf_tune(v);
            rx_start();
        }
    } else if (sscanf(line, "mode %7s", w) == 1 && !tx_active) {
        rx_stop();
        cfg.s.dmo = !strcmp(w, "dmo");
        rx_start();
    } else if (!strncmp(line, "quit", 4)) {
        return false;
    }
    return true;
}

static void usage(const char *p)
{
    fprintf(stderr,
            "usage: %s [-m tmo|dmo] [-f hz] [-c mcc:mnc:cc] [-u ssi] [-g gssi]\n"
            "          [-M mixer_db] [-A amplitude] [-C tx_cal.yaml]\n"
            "          [-l lna] [-p pga] [-a att0:att1] [-x ppm] [-T]\n"
            "  -T  1 kHz tone instead of the microphone\n",
            p);
    exit(2);
}

int main(int argc, char **argv)
{
    char buf[256];
    size_t len = 0;
    int opt, ret = 0;
    bool go = true;
    pthread_t wt, st;

    while ((opt = getopt(argc, argv, "m:f:c:u:g:M:A:C:l:p:a:x:T")) != -1) {
        unsigned a, b, c;

        switch (opt) {
        case 'm': cfg.s.dmo = !strcmp(optarg, "dmo"); break;
        case 'f': cfg.s.freq = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'c':
            if (sscanf(optarg, "%u:%u:%u", &a, &b, &c) != 3 || a > 1023 ||
                b > 16383 || c > 63)
                usage(argv[0]);
            cfg.s.mcc = (uint16_t)a;
            cfg.s.mnc = (uint16_t)b;
            cfg.s.cc = (uint8_t)c;
            break;
        case 'u': cfg.s.src = (uint32_t)strtoul(optarg, NULL, 10) & 0xffffff; break;
        case 'g': cfg.s.dst = (uint32_t)strtoul(optarg, NULL, 10) & 0xffffff; break;
        case 'M': cfg.mix = (float)atof(optarg); break;
        case 'A': cfg.amplitude = (float)atof(optarg); break;
        case 'C': cfg.cal = optarg; break;
        case 'l': cfg.lna = atoi(optarg); break;
        case 'p': cfg.pga = atoi(optarg); break;
        case 'a': sscanf(optarg, "%f:%f", &cfg.atten0, &cfg.atten1); break;
        case 'x': cfg.ppm = (float)atof(optarg); break;
        case 'T': cfg.tone = true; break;
        default: usage(argv[0]);
        }
    }
    if (cfg.s.freq < F_MIN || cfg.s.freq > F_MAX)
        usage(argv[0]);

    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (sx1255_init(SPI_DEV, GPIO_CHIP, SX_RST_PIN) != 0) {
        say("ERR SX1255");
        return 1;
    }
    sx_setup();
    rf_off();
    if (linht_ctrl_atten_init() == 0) {
        linht_ctrl_atten_set(1, cfg.atten0);
        linht_ctrl_atten_set(2, cfg.atten1);
    }
    atomic_store(&beat_main, now_s());
    if (pthread_create(&wt, NULL, watchdog, NULL) != 0 ||
        pthread_create(&st, NULL, speaker, NULL) != 0) {
        say("ERR threads");
        rf_off();
        return 1;
    }
    rx_start();

    while (go && !quit_sig) {
        struct pollfd pf = { .fd = STDIN_FILENO, .events = POLLIN };

        atomic_store(&beat_main, now_s());
        if (poll(&pf, 1, 100) > 0) {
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
        if (tx_active && atomic_load(&tx_on) &&
            now_s() - atomic_load(&tx_since) >= TX_MAX_S &&
            !atomic_load(&tx_stop)) {
            say("ERR TX limit %d s", TX_MAX_S);
            atomic_store(&tx_stop, true);
        }
        if (tx_active && !atomic_load(&tx_run)) {
            pthread_join(tx_t, NULL);
            tx_active = false;
            if (!quit_sig)
                rx_start();
        }
    }

    rx_stop();
    if (tx_active) {
        atomic_store(&tx_stop, true);
        if (!quit_sig)
            quit_sig = SIGTERM; /* do not wait for the end of a DMO call */
        pthread_join(tx_t, NULL);
    }
    rf_off();
    sx1255_enable_rx(false);
    sx1255_cleanup();
    linht_ctrl_atten_cleanup();
    return ret;
}
