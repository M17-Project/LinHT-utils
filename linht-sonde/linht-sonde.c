/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-sonde: receives Vaisala RS41 radiosondes (weather balloons, 400 to
 * 406 MHz) on the LinHT. Receive only: the transmitter stays off. The
 * SX1255 at 125 kS/s decimated to 25 kS/s, the CAL corrections of
 * settings.yaml, the receive AGC, then rs41_dem.h. linht-menu starts it.
 *
 *   linht-sonde [-f hz] [-x ppm] [-l lna] [-p pga] [-a att0:att1] [-G]
 *
 * Lines on stdin:
 *   freq HZ           receive frequency
 *   quit              also the end of the input
 * Lines on stdout:
 *   RX HZ
 *   SONDE SERIAL FRAME LAT LON ALT VN VE VU SATS BATT OFFSET FIXED
 *                     a frame: degrees, m, m/s (north, east, up), V, Hz
 *                     against the tuned frequency, bytes Reed-Solomon
 *                     corrected. Without a GPS fix LAT LON ALT VN VE VU
 *                     are "-".
 *   ENC SERIAL        the sonde sends encrypted data (RS41-SGM)
 *   LEV DB            channel level, 10 a second (the S-meter)
 *   STAT level DB frames N bad N   once a second
 *   ERR ...
 */
#include <alsa/asoundlib.h>
#include <complex.h>
#include <math.h>
#include <poll.h>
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
#include "rs41_dem.h"

#define SPI_DEV "/dev/spidev0.0"
#define GPIO_CHIP "/dev/gpiochip0"
#define SX_RST_PIN 22
#define RF_CAPTURE "hw:SX1255"
#define FS 125000.0
#define DEC 5 /* to 25 kS/s before anything else: the channel is +-9 kHz */
#define FS_D (FS / DEC)
#define F_MIN 356000000u /* the PLL of the SX1255 locks down to 356 MHz */
#define F_MAX 511999969u /* the top of the SX1255 frequency register */

static struct {
    uint32_t freq;
    float ppm, atten0, atten1;
    int lna, pga;
    bool noagc;
} cfg = { .freq = 403000000u, .lna = 48, .pga = 24 };

/* the decimation filter: low pass at 9 kHz, down at 16.6 kHz (where 25 kS/s
 * folds the edge of a sonde 6 kHz off), windowed sinc, run for every DEC-th
 * input sample only; the history kept twice so that it is one piece */
#define NTAP 59
static float taps[NTAP];
static float complex hist[2 * NTAP];
static int hpos, dpos;

static void dec_init(void)
{
    double sum = 0, fc = 9000.0 / FS;

    for (int i = 0; i < NTAP; i++) {
        double t = i - (NTAP - 1) / 2.0;
        double v = t == 0 ? 2 * fc : sin(2 * M_PI * fc * t) / (M_PI * t);
        v *= 0.54 - 0.46 * cos(2 * M_PI * i / (NTAP - 1));
        taps[i] = (float)v;
        sum += v;
    }
    for (int i = 0; i < NTAP; i++)
        taps[i] /= (float)sum;
}

/* one input sample, true when *y is a new output sample */
static bool dec_push(float complex x, float complex *y)
{
    hist[hpos] = hist[hpos + NTAP] = x;
    if (++hpos == NTAP)
        hpos = 0;
    if (++dpos < DEC)
        return false;
    dpos = 0;
    float complex a = 0;
    const float complex *h = hist + hpos;
    for (int t = 0; t < NTAP; t++)
        a += taps[t] * h[t]; /* symmetric taps: the order does not matter */
    *y = a;
    return true;
}

static struct cal_tables ctab;
static struct rx_agc agc;
static volatile sig_atomic_t quit_sig;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

static uint32_t rf_hz(uint32_t f)
{
    return (uint32_t)llround(f * (1.0 + cfg.ppm * 1e-6));
}

/* receive only: the transmit path of the board and the chip stays off */
static void tx_off(void)
{
    linht_ctrl_pa_enable_set(false);
    sx1255_enable_tx_pa(false);
    sx1255_enable_tx(false);
    linht_ctrl_tx_rx_switch_set(false);
    linht_ctrl_red_led_set(false);
}

static void tune(uint32_t f)
{
    cfg.freq = f;
    sx1255_set_rx_freq(rf_hz(f));
    say("RX %u", f);
}

static void on_frame(void *user, const uint8_t *frame, int len, const struct rs41_info *in, float off)
{
    char s[9] = "-";

    (void)user;
    (void)frame;
    (void)len;
    if (in->status)
        snprintf(s, sizeof(s), "%s", in->serial);
    if (in->encrypted)
        say("ENC %s", s);
    if (in->pos)
        say("SONDE %s %u %.6f %.6f %.0f %.1f %.1f %.1f %u %.1f %.0f %d", s, in->frame, in->lat, in->lon,
            in->alt, (double)in->vn, (double)in->ve, (double)in->vu, in->sats, (double)in->batt_v,
            (double)off, in->fixed);
    else
        say("SONDE %s %u - - - - - - %u %.1f %.0f %d", s, in->frame, in->sats, (double)in->batt_v,
            (double)off, in->fixed);
}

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

/* a line of stdin, false: the end */
static bool command(char *line)
{
    unsigned v;

    if (sscanf(line, "freq %u", &v) == 1) {
        if (v < F_MIN || v > F_MAX)
            say("ERR freq");
        else
            tune(v);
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
            "usage: %s [-f hz] [-x ppm] [-l lna] [-p pga] [-a att0:att1] [-G]\n"
            "  RS41 radiosondes, receive only. -f frequency (403000000), -x correction\n"
            "  (ppm), -l -p -a the most sensitive gains of the AGC, -G no AGC\n",
            p);
    exit(2);
}

int main(int argc, char **argv)
{
    static int32_t raw[2 * 1024];
    static float complex x[1024 / DEC + 1];
    char line[256];
    size_t llen = 0;
    int opt;
    bool go = true;
    float complex dc = 0;
    double pw = 0;
    long npw = 0;
    time_t last = time(NULL);

    while ((opt = getopt(argc, argv, "f:x:l:p:a:Gh")) != -1) {
        switch (opt) {
        case 'f': cfg.freq = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'x': cfg.ppm = (float)atof(optarg); break;
        case 'l': cfg.lna = atoi(optarg); break;
        case 'p': cfg.pga = atoi(optarg); break;
        case 'a': sscanf(optarg, "%f:%f", &cfg.atten0, &cfg.atten1); break;
        case 'G': cfg.noagc = true; break;
        default: usage(argv[0]);
        }
    }
    if (cfg.freq < F_MIN || cfg.freq > F_MAX)
        usage(argv[0]);
    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    cal_tables_load(&ctab, NULL); /* none: no correction */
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
    tune(cfg.freq);

    dec_init();
    struct rs41_dem *d = rs41_dem_new(FS_D, on_frame, NULL);
    snd_pcm_t *p = capture();
    struct rx_meter meter;
    rx_meter_init(&meter, FS_D, 0); /* the channel is filtered already */
    if (!d || !p)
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
                go = command(line);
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
            continue;
        }
        rx_level_feed("linht-sonde", raw, (unsigned)n);
        rx_agc_poll(&agc);
        const float complex cdc = cal_tab_at(&ctab.rxdc, cfg.freq),
                            ciq = cal_rx_iq(&ctab, cfg.freq, rx_agc_pga(&agc, cfg.pga));
        /* decimation first: the corrections are linear (DC, IQ), they work
         * as well on the 25 kS/s that remain */
        int m = 0;
        for (snd_pcm_sframes_t i = 0; i < n; i++) {
            float complex v;
            if (!dec_push((raw[2 * i] + I * (float)raw[2 * i + 1]) / 2147483648.f, &v))
                continue;
            v = cal_iq(v - cdc, ciq);
            dc += 1e-4f * (v - dc); /* what is left of the SX1255's DC offset */
            x[m] = v - dc;
            pw += crealf(x[m]) * crealf(x[m]) + cimagf(x[m]) * cimagf(x[m]);
            npw++;
            if (rx_meter_push(&meter, x[m]))
                say("LEV %.1f", (double)(meter.db + rx_agc_reduction(&agc)));
            m++;
        }
        rs41_dem_push(d, x, m);
        if (time(NULL) != last) {
            unsigned found, bad;
            last = time(NULL);
            rs41_dem_counts(d, &found, &bad);
            say("STAT level %.1f frames %u bad %u", npw ? 10 * log10(pw / npw + 1e-15) : -150.0,
                found - bad, bad);
            pw = 0;
            npw = 0;
        }
    }
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    rs41_dem_free(d);
    sx1255_enable_rx(false);
    tx_off();
    return 0;
}
