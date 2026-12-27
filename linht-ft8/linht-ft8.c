/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-ft8: receives FT8, FT4 and WSPR on the LinHT (the 70 cm channels,
 * for example 432.174 and 432.300 MHz), receive only: the transmitter stays
 * off. The
 * SX1255 at 125 kS/s tuned USB_LO_HZ below the dial frequency, the CAL
 * corrections, the receive AGC, a USB demodulator (usb.h) to 12.5 kS/s
 * audio, the slots from the system clock (keep it right: GNSS or network
 * time, Setup), kgoba's ft8_lib (ftx_rx.h) and WSJT-X's wsprd
 * (wspr_rx.h). linht-menu starts it.
 *
 *   linht-ft8 [-f dial_hz] [-m ft8|ft4|wspr] [-x ppm] [-l lna] [-p pga] [-a att0:att1] [-G]
 *
 * Lines on stdin:
 *   freq HZ           dial frequency (USB, as in WSJT-X)
 *   mode ft8|ft4|wspr
 *   quit              also the end of the input
 * Lines on stdout:
 *   RX HZ MODE
 *   DEC MODE HHMMSS SNR DT FREQ TEXT
 *                     a decoded message: slot start (UTC), dB (rough), s,
 *                     audio Hz, the message
 *   LEV DB            channel level, 10 a second (the S-meter)
 *   STAT level DB decodes N         once a second
 *   ERR ...
 */
#include <alsa/asoundlib.h>
#include <complex.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <liblinht-ctrl.h>
#include <sx1255.h>

#include "../linht-cal/caltab.h"
#include "../rxagc/rx_agc.h"
#include "../rxagc/rx_meter.h"
#include "ftx_rx.h"
#include "usb.h"
#include "wspr_rx.h"

#define SPI_DEV "/dev/spidev0.0"
#define GPIO_CHIP "/dev/gpiochip0"
#define SX_RST_PIN 22
#define RF_CAPTURE "hw:SX1255"
#define F_MIN 356000000u
#define F_MAX 511999969u /* the top of the SX1255 frequency register */
#define REANCHOR_S 0.05 /* the sample count drifted this far from the clock: anew */

static struct {
    uint32_t dial;
    ftx_protocol_t proto; /* FT8 or FT4, when not wspr */
    bool wspr;
    float ppm, atten0, atten1;
    int lna, pga;
    bool noagc;
} cfg = { .dial = 432174000u, .proto = FTX_PROTOCOL_FT8, .lna = 48, .pga = 24 };

static struct cal_tables ctab;
static struct rx_agc agc;
static volatile sig_atomic_t quit_sig;
static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned decodes;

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

static const char *mode_name(void)
{
    return cfg.wspr ? "WSPR" : cfg.proto == FTX_PROTOCOL_FT4 ? "FT4" : "FT8";
}

static uint32_t lo_hz(void)
{
    return (uint32_t)(cfg.dial - USB_LO_HZ); /* the radio below the dial */
}

static void tx_off(void)
{
    linht_ctrl_pa_enable_set(false);
    sx1255_enable_tx_pa(false);
    sx1255_enable_tx(false);
    linht_ctrl_tx_rx_switch_set(false);
    linht_ctrl_red_led_set(false);
}

static void tune(uint32_t dial)
{
    cfg.dial = dial;
    sx1255_set_rx_freq((uint32_t)llround(lo_hz() * (1.0 + cfg.ppm * 1e-6)));
    say("RX %u %s", dial, mode_name());
}

/* ---- the decoder thread: one snapshot at a time ---- */

static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    struct ftx_snap snap;  /* FT8, FT4 */
    struct wspr_snap ws;   /* or WSPR */
    bool is_wspr;
    char name[8];
    unsigned dial;
    bool full, stop;
} dq = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER };

static void *decoder(void *arg)
{
    static struct ftx_msg m[64];

    (void)arg;
    pthread_mutex_lock(&dq.lock);
    while (!dq.stop) {
        if (!dq.full) {
            pthread_cond_wait(&dq.cond, &dq.lock);
            continue;
        }
        struct ftx_snap s = dq.snap;
        struct wspr_snap w = dq.ws;
        bool is_wspr = dq.is_wspr;
        unsigned dial = dq.dial;
        char name[8];
        snprintf(name, sizeof(name), "%s", dq.name);
        dq.full = false;
        pthread_mutex_unlock(&dq.lock);
        int n = is_wspr ? wspr_decode_snap(&w, dial, m, 64) : ftx_decode(&s, m, 64);
        time_t ts = (time_t)(is_wspr ? w.slot : s.slot);
        struct tm tm;
        gmtime_r(&ts, &tm);
        for (int i = 0; i < n; i++)
            say("DEC %s %02d%02d%02d %+.0f %+.1f %.0f %s", name, tm.tm_hour, tm.tm_min, tm.tm_sec,
                (double)m[i].snr, (double)m[i].dt, (double)m[i].freq, m[i].text);
        if (is_wspr)
            wspr_snap_free(&w);
        else
            ftx_snap_free(&s);
        pthread_mutex_lock(&dq.lock);
        decodes += (unsigned)n;
    }
    pthread_mutex_unlock(&dq.lock);
    return NULL;
}

/* one of the two is given, the other NULL */
static void decode_later(struct ftx_snap *s, struct wspr_snap *w)
{
    pthread_mutex_lock(&dq.lock);
    if (dq.full) { /* the last one still waits: the newer replaces it */
        if (dq.is_wspr)
            wspr_snap_free(&dq.ws);
        else
            ftx_snap_free(&dq.snap);
    }
    dq.is_wspr = w != NULL;
    if (w)
        dq.ws = *w;
    else
        dq.snap = *s;
    snprintf(dq.name, sizeof(dq.name), "%s", mode_name());
    dq.dial = cfg.dial;
    dq.full = true;
    pthread_cond_signal(&dq.cond);
    pthread_mutex_unlock(&dq.lock);
}

/* ---- radio ---- */

static snd_pcm_t *capture(void)
{
    snd_pcm_t *p;
    snd_pcm_hw_params_t *hw;
    snd_pcm_uframes_t period = 1024, buffer = 16384;
    unsigned rate = 96000; /* the SX1255 is the clock master: nominal here */
    int r = snd_pcm_open(&p, RF_CAPTURE, SND_PCM_STREAM_CAPTURE, 0);

    if (r < 0) {
        say("ERR %s: %s", RF_CAPTURE, snd_strerror(r));
        return NULL;
    }
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(p, hw);
    if ((r = snd_pcm_hw_params_set_access(p, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
        (r = snd_pcm_hw_params_set_format(p, hw, SND_PCM_FORMAT_S32_LE)) < 0 ||
        (r = snd_pcm_hw_params_set_channels(p, hw, 2)) < 0 ||
        (r = snd_pcm_hw_params_set_rate_near(p, hw, &rate, NULL)) < 0 ||
        (r = snd_pcm_hw_params_set_period_size_near(p, hw, &period, NULL)) < 0 ||
        (r = snd_pcm_hw_params_set_buffer_size_near(p, hw, &buffer)) < 0 ||
        (r = snd_pcm_hw_params(p, hw)) < 0) {
        say("ERR %s: %s", RF_CAPTURE, snd_strerror(r));
        snd_pcm_close(p);
        return NULL;
    }
    snd_pcm_prepare(p);
    return p;
}

static double utc_now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static struct wspr_rx wrx; /* 360 kB: not on the stack */

/* wspr, or FT8 / FT4 */
static bool set_mode(struct ftx_rx *rx, bool wspr, ftx_protocol_t p)
{
    ftx_rx_free(rx);
    wspr_rx_free(&wrx);
    cfg.wspr = wspr;
    cfg.proto = p;
    if (!ftx_rx_init(rx, p) || !wspr_rx_init(&wrx)) {
        say("ERR memory");
        return false;
    }
    say("RX %u %s", cfg.dial, mode_name());
    return true;
}

static bool command(char *line, struct ftx_rx *rx)
{
    unsigned v;
    char w[8];

    if (sscanf(line, "freq %u", &v) == 1) {
        if (v < F_MIN + USB_LO_HZ || v > F_MAX)
            say("ERR freq");
        else
            tune(v);
    } else if (sscanf(line, "mode %7s", w) == 1) {
        return set_mode(rx, !strcmp(w, "wspr"), !strcmp(w, "ft4") ? FTX_PROTOCOL_FT4 : FTX_PROTOCOL_FT8);
    } else if (!strncmp(line, "quit", 4)) {
        return false;
    }
    return true;
}

static void on_signal(int s)
{
    (void)s;
    quit_sig = 1;
}

static void usage(const char *p)
{
    fprintf(stderr,
            "usage: %s [-f dial_hz] [-m ft8|ft4|wspr] [-x ppm] [-l lna] [-p pga] [-a att0:att1] [-G]\n"
            "  FT8, FT4 and WSPR, receive only. -f the dial frequency (USB, 432174000), -x correction\n"
            "  (ppm), -l -p -a the most sensitive gains of the AGC, -G no AGC\n",
            p);
    exit(2);
}

int main(int argc, char **argv)
{
    static int32_t raw[2 * 1024];
    static float complex x[1024];
    static float audio[1024 / 10 + 2];
    static float complex iq[1024 / 10 + 2];
    char line[256];
    size_t llen = 0;
    int opt;
    bool go = true;
    float complex dc = 0;
    double pw = 0, anchor = -1; /* anchor: UTC of audio sample 0 */
    long npw = 0, naudio = 0;
    time_t last = time(NULL);
    struct ftx_rx rx;
    pthread_t dt;

    while ((opt = getopt(argc, argv, "f:m:x:l:p:a:Gh")) != -1) {
        switch (opt) {
        case 'f': cfg.dial = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'm':
            cfg.proto = !strcmp(optarg, "ft4") ? FTX_PROTOCOL_FT4 : FTX_PROTOCOL_FT8;
            cfg.wspr = !strcmp(optarg, "wspr");
            break;
        case 'x': cfg.ppm = (float)atof(optarg); break;
        case 'l': cfg.lna = atoi(optarg); break;
        case 'p': cfg.pga = atoi(optarg); break;
        case 'a': sscanf(optarg, "%f:%f", &cfg.atten0, &cfg.atten1); break;
        case 'G': cfg.noagc = true; break;
        default: usage(argv[0]);
        }
    }
    if (cfg.dial < F_MIN + USB_LO_HZ || cfg.dial > F_MAX)
        usage(argv[0]);
    /* wsprd keeps its FFTW wisdom in the current directory
     * (fftw_wisdom.dat): there, not where the menu runs (/) */
    if (chdir("/tmp") != 0)
        say("ERR /tmp");
    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    cal_tables_load(&ctab, NULL);
    if (sx1255_init(SPI_DEV, GPIO_CHIP, SX_RST_PIN) != 0) {
        say("ERR SX1255");
        return 1;
    }
    sx1255_reset();
    sx1255_set_rate(SX1255_RATE_125K);
    sx1255_set_lna_gain((uint8_t)cfg.lna);
    sx1255_set_pga_gain((uint8_t)cfg.pga);
    tx_off();
    if (linht_ctrl_atten_init() == 0) {
        linht_ctrl_atten_set(1, cfg.atten0);
        linht_ctrl_atten_set(2, cfg.atten1);
    }
    rx_agc_init(&agc, !cfg.noagc, cfg.lna, cfg.pga, cfg.atten0, cfg.atten1);
    sx1255_enable_rx(true);
    tune(cfg.dial);

    struct usb_dem usb;
    bool ok = usb_init(&usb) && ftx_rx_init(&rx, cfg.proto) && wspr_rx_init(&wrx) &&
              pthread_create(&dt, NULL, decoder, NULL) == 0;
    snd_pcm_t *p = ok ? capture() : NULL;
    struct rx_meter meter;
    rx_meter_init(&meter, USB_FS_IN, 25000);
    if (!p)
        go = false;
    else
        snd_pcm_start(p);
    while (go && !quit_sig) {
        struct pollfd pf = { .fd = STDIN_FILENO, .events = POLLIN };
        if (poll(&pf, 1, 0) > 0) {
            ssize_t r = read(STDIN_FILENO, line + llen, sizeof(line) - 1 - llen);
            if (r <= 0)
                break;
            llen += (size_t)r;
            line[llen] = '\0';
            char *nl;
            while (go && (nl = strchr(line, '\n'))) {
                *nl = '\0';
                go = command(line, &rx);
                memmove(line, nl + 1, strlen(nl + 1) + 1);
                llen = strlen(line);
            }
            if (llen >= sizeof(line) - 1)
                llen = 0;
        }
        int w = snd_pcm_wait(p, 200);
        if (w == 0)
            continue;
        snd_pcm_sframes_t n = w < 0 ? w : snd_pcm_readi(p, raw, 1024);
        if (n < 0) {
            if (snd_pcm_recover(p, (int)n, 1) < 0)
                break;
            snd_pcm_start(p);
            anchor = -1; /* samples lost: the time anew */
            continue;
        }
        /* UTC of the first sample of this block: now, less what is still
         * in the buffer and this block */
        snd_pcm_sframes_t delay = 0;
        if (snd_pcm_delay(p, &delay) < 0)
            delay = 0;
        double t_block = utc_now() - (double)(delay + n) / USB_FS_IN;
        rx_level_feed("linht-ft8", raw, (unsigned)n);
        rx_agc_poll(&agc);
        const float complex cdc = cal_tab_at(&ctab.rxdc, lo_hz()),
                            ciq = cal_rx_iq(&ctab, lo_hz(), rx_agc_pga(&agc, cfg.pga));
        for (snd_pcm_sframes_t i = 0; i < n; i++) {
            float complex v = (raw[2 * i] + I * (float)raw[2 * i + 1]) / 2147483648.f;
            v = cal_iq(v - cdc, ciq);
            dc += 2e-5f * (v - dc);
            x[i] = v - dc;
            pw += crealf(x[i]) * crealf(x[i]) + cimagf(x[i]) * cimagf(x[i]);
            npw++;
            if (rx_meter_push(&meter, x[i]))
                say("LEV %.1f", (double)(meter.db + rx_agc_reduction(&agc)));
        }
        int m = usb_push(&usb, x, (int)n, audio, cfg.wspr ? iq : NULL);
        /* the audio's time from the sample count, against the clock now and then */
        double t_audio = anchor + (double)naudio / FTX_FS;
        if (anchor < 0 || fabs(t_audio - t_block) > REANCHOR_S) {
            anchor = t_block - (double)naudio / FTX_FS;
            t_audio = t_block;
        }
        struct ftx_snap snap;
        struct wspr_snap ws;
        if (cfg.wspr) {
            if (wspr_rx_push(&wrx, iq, m, t_audio, &ws))
                decode_later(NULL, &ws);
        } else if (ftx_rx_push(&rx, audio, m, t_audio, &snap)) {
            decode_later(&snap, NULL);
        }
        naudio += m;
        if (time(NULL) != last) {
            last = time(NULL);
            say("STAT level %.1f decodes %u", npw ? 10 * log10(pw / npw + 1e-15) : -150.0, decodes);
            pw = 0;
            npw = 0;
        }
    }
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    pthread_mutex_lock(&dq.lock);
    dq.stop = true;
    pthread_cond_signal(&dq.cond);
    pthread_mutex_unlock(&dq.lock);
    if (ok)
        pthread_join(dt, NULL);
    sx1255_enable_rx(false);
    tx_off();
    return 0;
}
