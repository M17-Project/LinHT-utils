/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-siggen: the RF signal generator of the LinHT (EXTRA in linht-menu).
 * A carrier, a carrier with a tone in FM, or a sweep around the frequency,
 * at the calibrated power levels, 420 to 450 MHz. It owns the SX1255 and
 * hw:SX1255, commands come on stdin, events go to stdout.
 *
 * The output is off at the start. Once it is on it stays on: there is no time
 * limit, as the radio modes have it. It goes off with "out 0", when stdin is
 * closed (the menu is gone), at the end, above HOT degrees, and when a thread
 * hangs.
 *
 * The signals are made at 125 kS/s, all with a constant envelope, so they
 * have the power levels of FM (caltab.h). The sweep is a saw tooth, upwards.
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

#include "../linht-cal/caltab.h"

#define SPI_DEV "/dev/spidev0.0"
#define GPIO_CHIP "/dev/gpiochip0"
#define SX_RST_PIN 22
#define RF_PLAYBACK "hw:SX1255,1"
#define CPU_TEMP "/sys/class/thermal/thermal_zone0/temp"
#define HOT 85 /* degrees C of the CPU, the PA has no sensor of its own */
#define F_MIN 420000000u
#define F_MAX 450000000u
#define RATE 125000
#define CHUNK 2500 /* 20 ms */

enum { K_CW, K_FM, K_SWEEP };
static const char *const kind_name[] = { "cw", "fm", "sweep" };

static struct {
    int kind;
    uint32_t freq;
    float tone, dev;   /* FM, Hz */
    float span, time;  /* sweep, Hz and s */
    float watt;        /* a level of rf: tx_levels, 0: mix as given */
    float mix, scale;  /* the mixer gain and the amplitude of the level */
    int gen;           /* +1 when the frequency or the level changes */
} set = { .freq = 433500000, .tone = 1000, .dev = 2500, .span = 25000, .time = 1, .watt = 0.1f,
         .mix = -13.5f, .scale = 1 };
static pthread_mutex_t setl = PTHREAD_MUTEX_INITIALIZER;

static float ppm;
static int dac;
static float complex dc0; /* without a table */
static struct cal_tables ctab;
static volatile sig_atomic_t quit;
static atomic_bool tx_run, tx_stop, tx_on;
static atomic_long beat_main, beat_tx;

static long now_s(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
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

/* ---- the signal ---------------------------------------------------------- */

struct osc {
    double ph, tone_ph, at; /* turns, turns, 0..1 of the sweep */
};

static void make(struct osc *o, int32_t *iq, int n)
{
    pthread_mutex_lock(&setl);
    const int kind = set.kind;
    const double tone = set.tone / RATE, dev = set.dev / RATE;
    const double span = set.span / RATE, step = 1 / (set.time * RATE);
    const float amp = 0.5f * set.scale;
    const float complex dc = cal_tx_dc(&ctab, set.mix, dc0);
    const float complex iqc = cal_tx_iq(&ctab, set.freq, set.mix);
    pthread_mutex_unlock(&setl);

    for (int i = 0; i < n; i++) {
        double hz = 0; /* in turns per sample */

        if (kind == K_FM) {
            hz = dev * sin(2 * M_PI * o->tone_ph);
            o->tone_ph += tone;
            o->tone_ph -= floor(o->tone_ph);
        } else if (kind == K_SWEEP) {
            hz = span * (o->at - 0.5);
            o->at += step;
            if (o->at >= 1)
                o->at -= 1;
        }
        o->ph += hz;
        o->ph -= floor(o->ph);
        float complex c = amp * cexpf(I * (float)(2 * M_PI * o->ph));
        c = cal_iq(c, iqc) + dc;
        iq[2 * i] = full(crealf(c));
        iq[2 * i + 1] = full(cimagf(c));
    }
}

/* ---- the transmitter ------------------------------------------------------ */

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

static int rf_on(uint32_t f, float mix)
{
    sx1255_enable_rx(false);
    sx1255_reset(); /* without it all but the first transmission are noise */
    sx1255_set_rate(SX1255_RATE_125K);
    sx1255_set_tx_freq(corrected(f));
    sx1255_set_dac_gain((int8_t)dac);
    sx1255_set_mixer_gain(mix);
    sx1255_set_tx_pll_bw(75);
    sx1255_enable_tx(true);
    if (sx1255_wait_pll_lock(true, false, 200000) != 0) {
        sx1255_enable_tx(false);
        return -1;
    }
    atomic_store(&tx_on, true);
    sx1255_enable_tx_pa(true);
    linht_ctrl_tx_rx_switch_set(true);
    linht_ctrl_pa_enable_set(true); /* board PA last */
    linht_ctrl_red_led_set(true);
    return 0;
}

/* another frequency or level while it is on: the PA is off until the PLL has
 * locked again, nothing goes out in between */
static int rf_change(uint32_t f, float mix)
{
    linht_ctrl_pa_enable_set(false);
    sx1255_set_mixer_gain(mix);
    sx1255_set_tx_freq(corrected(f));
    if (sx1255_wait_pll_lock(true, false, 200000) != 0)
        return -1;
    linht_ctrl_pa_enable_set(true);
    return 0;
}

static snd_pcm_t *rf_pcm(void)
{
    snd_pcm_t *p;
    snd_pcm_hw_params_t *hw;
    snd_pcm_sw_params_t *sw;
    snd_pcm_uframes_t period = 1024, buffer = 8192;
    unsigned rate = 96000; /* nominal, the SX1255 is the clock master */

    if (snd_pcm_open(&p, RF_PLAYBACK, SND_PCM_STREAM_PLAYBACK, 0) < 0)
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
    snd_pcm_sw_params_set_start_threshold(p, sw, 4096);
    snd_pcm_sw_params(p, sw);
    snd_pcm_prepare(p);
    return p;
}

static void *transmit(void *arg)
{
    static int32_t iq[2 * CHUNK];
    struct osc o = { 0 };
    snd_pcm_t *p;
    unsigned under = 0;
    uint32_t f;
    float mix;
    int gen;
    bool ok;

    (void)arg;
    atomic_store(&beat_tx, now_s());
    pthread_mutex_lock(&setl);
    f = set.freq;
    mix = set.mix;
    gen = set.gen;
    pthread_mutex_unlock(&setl);
    p = rf_pcm();
    ok = p && rf_on(f, mix) == 0;
    ev(ok ? "TX on %u" : "ERR transmitter %u", f);
    while (ok && !atomic_load(&tx_stop) && !quit) {
        bool change;

        atomic_store(&beat_tx, now_s());
        pthread_mutex_lock(&setl);
        change = gen != set.gen;
        f = set.freq;
        mix = set.mix;
        gen = set.gen;
        pthread_mutex_unlock(&setl);
        if (change) {
            if (rf_change(f, mix) != 0) {
                ev("ERR no lock at %u", f);
                break;
            }
            ev("TX on %u", f);
        }
        make(&o, iq, CHUNK);
        for (int done = 0; done < CHUNK && ok;) {
            snd_pcm_sframes_t w = snd_pcm_writei(p, &iq[2 * done], (snd_pcm_uframes_t)(CHUNK - done));
            if (w < 0) {
                under++;
                ok = snd_pcm_recover(p, (int)w, 1) >= 0;
                continue;
            }
            done += (int)w;
        }
    }
    rf_off();
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    ev("TX off, underruns %u", under);
    atomic_store(&tx_run, false);
    return NULL;
}

static void *watchdog(void *arg)
{
    (void)arg;
    for (;;) {
        usleep(500000);
        long t = now_s();
        if (t - atomic_load(&beat_main) > 8 || (atomic_load(&tx_on) && t - atomic_load(&beat_tx) > 5)) {
            linht_ctrl_pa_enable_set(false);
            linht_ctrl_tx_rx_switch_set(false);
            linht_ctrl_red_led_set(false);
            fprintf(stderr, "linht-siggen: watchdog\n");
            _exit(3);
        }
    }
    return NULL;
}

/* ---- control ---------------------------------------------------------------- */

static pthread_t tx_t;
static bool tx_active;

static double cpu_temp(void)
{
    FILE *f = fopen(CPU_TEMP, "r");
    double v = 0;

    if (f) {
        if (fscanf(f, "%lf", &v) != 1)
            v = 0;
        fclose(f);
    }
    return v / 1000;
}

static bool command(const char *l)
{
    unsigned v;
    float x;
    char s[16];
    bool ok = false;

    pthread_mutex_lock(&setl);
    if (sscanf(l, "out %u", &v) == 1) {
        ok = true;
        if (v && !tx_active && cpu_temp() < HOT) {
            atomic_store(&tx_stop, false);
            atomic_store(&tx_run, true);
            tx_active = pthread_create(&tx_t, NULL, transmit, NULL) == 0;
            ok = tx_active;
        } else if (!v) {
            atomic_store(&tx_stop, true);
        }
    } else if (sscanf(l, "kind %15s", s) == 1) {
        for (int i = 0; i < 3; i++)
            if (!strcmp(s, kind_name[i])) {
                set.kind = i;
                ok = true;
            }
    } else if (sscanf(l, "freq %u", &v) == 1) {
        if ((ok = v >= F_MIN && v <= F_MAX) && v != set.freq) {
            set.freq = v;
            set.gen++;
        }
    } else if (sscanf(l, "tone %f", &x) == 1) {
        if ((ok = x >= 20 && x <= 10000))
            set.tone = x;
    } else if (sscanf(l, "dev %f", &x) == 1) {
        if ((ok = x >= 0 && x <= 25000))
            set.dev = x;
    } else if (sscanf(l, "span %f", &x) == 1) {
        if ((ok = x >= 100 && x <= 100000))
            set.span = x;
    } else if (sscanf(l, "time %f", &x) == 1) {
        if ((ok = x >= 0.01f && x <= 100))
            set.time = x;
    } else if (sscanf(l, "power %f", &x) == 1) {
        float m, sc;
        /* the nearest level of the table */
        if ((ok = x > 0.05f && x < 5.5f && cal_txlev(&ctab, x, &m, &sc)) && x != set.watt) {
            set.watt = x;
            set.mix = m;
            set.scale = sc;
            set.gen++;
        }
    } else if (!strncmp(l, "quit", 4)) {
        pthread_mutex_unlock(&setl);
        return false;
    }
    if (ok)
        ev("SET kind %s freq %u power %g tone %g dev %g span %g time %g", kind_name[set.kind], set.freq,
           (double)set.watt, (double)set.tone, (double)set.dev, (double)set.span, (double)set.time);
    else
        ev("ERR %s", l);
    pthread_mutex_unlock(&setl);
    return true;
}

static int run(void)
{
    char buf[512];
    size_t len = 0;
    bool go = true;
    pthread_t wt;
    long last = 0;

    if (sx1255_init(SPI_DEV, GPIO_CHIP, SX_RST_PIN) != 0) {
        ev("ERR SX1255");
        return 1;
    }
    rf_off();
    atomic_store(&beat_main, now_s());
    if (pthread_create(&wt, NULL, watchdog, NULL) != 0)
        return 1;
    ev("READY");
    while (go && !quit) {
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
        if (now_s() != last) {
            last = now_s();
            ev("STAT %s", atomic_load(&tx_on) ? "on" : "off");
            if (atomic_load(&tx_on) && cpu_temp() >= HOT) {
                ev("ERR too hot");
                atomic_store(&tx_stop, true);
            }
        }
        if (tx_active && !atomic_load(&tx_run)) {
            pthread_join(tx_t, NULL);
            tx_active = false;
        }
    }
    if (tx_active) {
        atomic_store(&tx_stop, true);
        pthread_join(tx_t, NULL);
    }
    rf_off();
    sx1255_cleanup();
    return 0;
}

/* the signal into a file, int32 I/Q at 125 kS/s, without the radio */
static int to_file(const char *path, int seconds)
{
    static int32_t iq[2 * CHUNK];
    struct osc o = { 0 };
    FILE *f = fopen(path, "wb");

    if (!f)
        return 1;
    for (int i = 0; i < seconds * RATE / CHUNK; i++) {
        make(&o, iq, CHUNK);
        fwrite(iq, 8, CHUNK, f);
    }
    return fclose(f) != 0;
}

static void on_signal(int s)
{
    (void)s;
    quit = 1;
}

static void usage(const char *p)
{
    fprintf(stderr,
            "usage: %s [-x PPM] [-d DAC] [-M MIX] [-o DC] [-c COMMAND]... [-T FILE]\n"
            "  -x  frequency correction, ppm; -d DAC gain; -M mixer gain and -o DC\n"
            "      correction (0.04+0.03j) without the tables of settings.yaml\n"
            "  -c  a command as on stdin, before the start\n"
            "  -T  4 s of the signal to FILE (int32 I/Q, 125 kS/s), no radio\n"
            "stdin: out 1|0, kind cw|fm|sweep, freq HZ (420 to 450 MHz), power W (0.1 to 5),\n"
            "       tone HZ, dev HZ (fm), span HZ, time S (sweep), quit\n"
            "stdout: READY, SET ..., STAT on|off, TX on HZ, TX off, ERR ...\n"
            "The output has no time limit.\n", p);
}

int main(int argc, char **argv)
{
    const char *file = NULL, *cmd[16];
    int c, nc = 0;

    while ((c = getopt(argc, argv, "x:d:M:o:c:T:h")) != -1) {
        switch (c) {
        case 'x': ppm = (float)atof(optarg); break;
        case 'd': dac = atoi(optarg); break;
        case 'M': set.mix = (float)atof(optarg); break;
        case 'o': {
            float re = 0, im = 0;
            if (sscanf(optarg, "%f%fj", &re, &im) >= 1)
                dc0 = re + im * I;
            break;
        }
        case 'c':
            if (nc < 16)
                cmd[nc++] = optarg;
            break;
        case 'T': file = optarg; break;
        default: usage(argv[0]); return c == 'h' ? 0 : 1;
        }
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);
    cal_tables_load(&ctab, NULL); /* none: no correction */
    float m, sc;
    if (cal_txlev(&ctab, set.watt, &m, &sc)) {
        set.mix = m;
        set.scale = sc;
    }
    for (int i = 0; i < nc; i++)
        if (strncmp(cmd[i], "out", 3)) /* never on by itself */
            command(cmd[i]);
    return file ? to_file(file, 4) : run();
}
