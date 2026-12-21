/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-cal: the measurements of Setup > Calibration in linht-menu, each a
 * subcommand that prints "CAL ..." lines and exits. linht-menu checks the
 * results and saves them in settings.yaml (rf:), from where every program
 * that uses the SX1255 takes them (caltab.h).
 *
 *   linht-cal rxdc  [options]  CAL 2: the receiver's DC offset, 10 points
 *                              360-510 MHz, attenuators at their maximum,
 *                              LNA 0 dB: "CAL rxdc MHZ I Q" (about 14 s)
 *   linht-cal lo    [options]  CAL 1: the LO leakage correction (the DC added
 *                              to the baseband) for each mixer gain, through
 *                              the chip's loopback: "CAL lo MIX I Q DB" (20 s)
 *   linht-cal iq    [options]  CAL 5: the IQ imbalance through the chip's own
 *                              loopback, the board PA off: "CAL iq rx|tx MHZ
 *                              RE IM DB0 DB1" over the frequency, then "CAL iq
 *                              rxpga PGA DRE DIM" and "CAL iq txmix MIX DRE
 *                              DIM" over the gain, the difference to -p and
 *                              -M (about 90 s)
 *   linht-cal freq  [options]  CAL 3: the frequency correction against a
 *                              reference on air: "CAL freq ..." (about 20 s)
 *   linht-cal rtc   [options]  the speed of the battery-backed clock against
 *                              the crystal of the SX1255, which CAL 3 has
 *                              measured (-x): "CAL rtc ..." (100 s)
 *   linht-cal txresp [options] the transmitter's response over its 125 kS/s
 *                              band through the chip's loopback (nothing goes
 *                              out): "CAL txresp HZ DB DBCOMP", DBCOMP with the
 *                              compensation of txcomp.h (about 30 s)
 *   linht-cal dpd   [options]  CAL 4: the PA's predistortion for each DPD
 *                              entry of tx_cal.yaml, the board PA ON into a
 *                              dummy load: "CAL dpd MIX AMP result C2 C4 C6"
 *                              (about 12 s an entry)
 *
 * Options: -x PPM (freq: 0 for the raw error, else a detuning to test the
 * range with), -l LNA, -p PGA, -M MIX, -d DAC, -o DC (the TX DC correction,
 * lo and iq). Nothing here goes to the antenna: lo and iq use the chip's loopback
 * with the board PA off (the user allowed that outside 420-450 MHz too).
 * The measurements moved here from linht-cari (2026-12-07), unchanged.
 */
#include <alsa/asoundlib.h>
#include <complex.h>
#include <errno.h>
#include <fcntl.h>
#include <liblinht-ctrl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <linux/pps.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sx1255.h>
#include <sys/ioctl.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>

#include "../linht-tetra/mod.h"
#include "caltab.h"
#include "txcomp.h"

#define SPI_DEV "/dev/spidev0.0"
#define GPIO_CHIP "/dev/gpiochip0"
#define SX_RST_PIN 22
#define RF_CAPTURE "hw:SX1255"
#define RF_PLAYBACK "hw:SX1255,1"
#define TX_RATE 125000

static struct {
    float ppm, mix, amp;
    int lna, pga, dac;
    float complex dc;
    uint64_t freq; /* dpd */
} cfg = { .mix = -13.5f, .lna = 20, .pga = 24, .freq = 433500000 };

/* what the SX1255 is set to, as in linht-cari */
static struct {
    uint64_t rx_freq, tx_freq;
    int lna, rate;
    float ppm;
} par = { 433500000, 433500000, 18, 125000, 0 };

static pthread_mutex_t sx_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t quit;

static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

/* ---- the SX1255 and the sound card ------------------------------------------ */

static sx1255_rate_t sx_rate(int rate)
{
    return rate == 500000 ? SX1255_RATE_500K : rate == 250000 ? SX1255_RATE_250K
                                                              : SX1255_RATE_125K;
}

static uint32_t corr(uint64_t f)
{
    return (uint32_t)llround((double)f * (1.0 + par.ppm * 1e-6));
}

/* receive from a reset, the transmitter off. sx_lock held. */
static void sx_rx_config(void)
{
    sx1255_reset();
    sx1255_set_rate(sx_rate(par.rate));
    sx1255_set_rx_freq(corr(par.rx_freq));
    sx1255_set_tx_freq(corr(par.tx_freq));
    sx1255_set_lna_gain((uint8_t)par.lna);
    sx1255_set_pga_gain((uint8_t)cfg.pga);
    sx1255_set_dac_gain((int8_t)cfg.dac);
    sx1255_set_mixer_gain(cfg.mix);
    sx1255_enable_tx_pa(false);
    sx1255_enable_tx(false);
    sx1255_enable_rx(true);
}

static void rf_off(void)
{
    linht_ctrl_pa_enable_set(false); /* board PA first */
    sx1255_enable_tx_pa(false);
    sx1255_enable_tx(false);
    linht_ctrl_tx_rx_switch_set(false);
    linht_ctrl_red_led_set(false);
}

static snd_pcm_t *rf_pcm(const char *dev, snd_pcm_stream_t dir, snd_pcm_uframes_t period,
                         snd_pcm_uframes_t buffer, snd_pcm_uframes_t start)
{
    snd_pcm_t *p;
    snd_pcm_hw_params_t *hw;
    snd_pcm_sw_params_t *sw;
    unsigned rate = 96000; /* nominal, the SX1255 is the clock master */

    if (snd_pcm_open(&p, dev, dir, 0) < 0)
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
    snd_pcm_sw_params_set_start_threshold(p, sw, start);
    snd_pcm_sw_params_set_avail_min(p, sw, period);
    snd_pcm_sw_params(p, sw);
    snd_pcm_prepare(p);
    return p;
}

/* a property of linht-chargerd, NAN without it */
static double charger(const char *name)
{
    sd_bus *bus = NULL;
    double v = NAN;

    if (sd_bus_open_system(&bus) < 0)
        return NAN;
    if (sd_bus_get_property_trivial(bus, "org.m17project.linht.Charger1",
                                    "/org/m17project/linht/Charger1",
                                    "org.m17project.linht.Charger1", name, NULL, 'd', &v) < 0)
        v = NAN;
    sd_bus_flush_close_unref(bus);
    return v;
}

/* ---- freq: the frequency correction on air ----------------------------------- */

/*
 * The reference frequency error against a reference found on air, the
 * methods in order until one gives a result: "CAL freq try|fail|skip|found
 * ..." lines, then "CAL freq temp C" (the charger's die temperature, NAN
 * without it) and "CAL freq result PPM UNC METHOD WHERE" (PPM the correction
 * for rf: freq_corr, UNC its uncertainty), or "CAL freq none".
 * Raw: the SX1255 is tuned without any correction (-x 0), on whole MHz (on
 * the synthesizer's grid of 32 MHz / 2^20, so no rounding). -x detunes it on
 * purpose, to test the range: the result is then the correction on top.
 *
 * DVB-T/T2 (8 MHz channels 21-25): at 500 kS/s 1 MHz above (and below) the
 * channel's middle, an OFDM symbol's cyclic prefix repeats its end one
 * useful symbol Tu later. Tu is 1K..32K times 7/64 us: 56..1792 samples.
 * x[i] x*[i+Tu], folded over the symbol period, has a bump as wide as the
 * guard interval: found over the FFT sizes and guards of DVB-T and T2 (see
 * fc_cp), the radio's 48 kHz comb and the pilots cancel there, a plain
 * correlation saw them at every lag. 1 MHz is a whole number of carrier
 * spacings for each size, so the bump's phase is only the radio's own
 * offset: -2 pi f Tu, f known modulo 1/Tu (8K: +-558 Hz, +-1.2 ppm, 32K only
 * +-140 Hz: fc_coarse picks the branch there, about +-1 ppm). 2026-12-07
 * on channel 22 (8K): -49.9 Hz at 483 MHz with a plain correlation,
 * -0.103 ppm, a correction of -0.103 ppm then left +10 Hz: the
 * synthesizer's 30.5 Hz steps, not an error of the measurement.
 */
#define FC_RATE 500000
#define FC_N 524288  /* 1.05 s, 2^19 for one FFT over it */
#define FC_SEG 100000 /* 0.2 s, shorter than a DVB-T2 frame */
#define FC_FOUND 0.3  /* the prefix's correlation: noise reaches 0.16 */
/* dB. 2026-12-21, channel 22 with the attenuators: found down to 24 to 30 dB
 * weaker, with 18 dB (the -l 20 of the menu) only down to 12 dB weaker */
#define FC_LNA 48

/* x - its mean, n samples at FC_RATE after tuning to f */
static int fc_grab(snd_pcm_t *c, uint64_t f, double complex *x, int n)
{
    static int32_t raw[2 * 4096];
    double complex m = 0;
    int got = -FC_RATE / 5; /* 0.2 s for the PLL and the filters */

    sx1255_set_rx_freq(corr(f)); /* -x 0: raw, else detuned on purpose (a test) */
    sx1255_wait_pll_lock(false, true, 20000);
    snd_pcm_drop(c);
    snd_pcm_prepare(c);
    snd_pcm_start(c);
    while (got < n && !quit) {
        snd_pcm_sframes_t r = snd_pcm_readi(c, raw, 4096);
        if (r < 0) {
            snd_pcm_recover(c, (int)r, 1);
            snd_pcm_start(c);
            continue;
        }
        for (snd_pcm_sframes_t i = 0; i < r && got < n; i++, got++)
            if (got >= 0) {
                x[got] = raw[2 * i] / 2147483648.0 + I * (raw[2 * i + 1] / 2147483648.0);
                m += x[got];
            }
    }
    if (quit)
        return -1;
    m /= n;
    /* a first order high pass, about 2 kHz: the receiver's own noise near
     * DC (its offset wanders) correlates over milliseconds, at any lag,
     * and would hide the OFDM signal's correlation */
    double complex prev = 0, y = 0;
    const double a = 1 - 2 * M_PI * 2000.0 / FC_RATE;
    for (int i = 0; i < n; i++) {
        double complex v = x[i] - m;
        y = v - prev + a * y;
        prev = v;
        x[i] = y;
    }
    return 0;
}

/*
 * The cyclic prefix of an OFDM signal with useful symbol L and symbol period
 * ts (L + the guard tg, in samples, may be fractional): x[i] x*[i+L] folded
 * modulo ts. The prefix gives a bump tg wide at the symbol's start, tones
 * (the radio's 48 kHz comb, the multiplex's pilots) the same at every
 * position: the bump's sum minus its share of the whole fold is the prefix
 * alone. Returns its correlation coefficient (0 noise .. 1), *r the excess.
 */
static double fc_cp(const double complex *x, int n, int L, double ts, double tg, double complex *r)
{
    static double complex prof[2400];
    static double pw[2400];
    int m = (int)ceil(ts), g = (int)lround(tg);
    double complex tot = 0, win = 0, best_r = 0;
    double ptot = 0, pwin = 0, best = 0;

    if (m > 2400 || g < 2 || g >= m)
        return 0;
    memset(prof, 0, sizeof(prof[0]) * (size_t)m);
    memset(pw, 0, sizeof(pw[0]) * (size_t)m);
    for (int i = 0; i < n - L; i++) {
        int k = (int)fmod((double)i, ts);
        prof[k] += x[i] * conj(x[i + L]);
        pw[k] += creal(x[i] * conj(x[i]));
    }
    for (int k = 0; k < m; k++) {
        tot += prof[k];
        ptot += pw[k];
    }
    for (int k = 0; k < g; k++) {
        win += prof[k];
        pwin += pw[k];
    }
    for (int k = 0; k < m; k++) { /* the window from k, sliding around the fold */
        double complex ex = win - tot * ((double)g / m);
        double rho = pwin > 0 ? cabs(ex) / pwin : 0;
        if (rho > best) {
            best = rho;
            best_r = ex;
        }
        win += prof[(k + g) % m] - prof[k];
        pwin += pw[(k + g) % m] - pw[k];
    }
    *r = best_r;
    return best;
}

/* the guard intervals of DVB-T (1/4..1/32) and DVB-T2 (also 1/128, 19/128,
 * 19/256), as fractions of the useful symbol */
static const double fc_guard[] = { 1.0 / 4, 1.0 / 8, 1.0 / 16, 1.0 / 32,
                                   1.0 / 128, 19.0 / 128, 19.0 / 256 };
static const char *const fc_gname[] = { "1/4", "1/8", "1/16", "1/32", "1/128", "19/128", "19/256" };
#define FC_GUARDS 7

/*
 * The coarse offset for the large FFT sizes, where the prefix alone is
 * ambiguous within +-fs/2L (32K: +-140 Hz, +-0.29 ppm): the multiplex's
 * pilots also repeat every Tu/4 (unambiguous within +-558 Hz for 32K). The
 * radio's own lines (the 48 kHz comb) bias that plain correlation, so the
 * lines more than 26 dB over the median of one FFT over the capture go
 * first. Tested 2026-12-07 by detuning on purpose by -0.9..+0.9 ppm: the
 * right branch each time, the coarse value within 4-7 Hz. Returns the
 * offset in Hz, NAN when the correlation at Tu/4 is too weak.
 */
static void fft(float complex *x, int n); /* with the IQ calibration */

static double fc_coarse(const double complex *x, int n, int L)
{
    static float complex y[FC_N];
    static float pw[FC_N];
    int q = L / 4;

    if (n != FC_N)
        return NAN;
    for (int i = 0; i < n; i++)
        y[i] = (float complex)x[i];
    fft(y, n);
    for (int i = 0; i < n; i++)
        pw[i] = crealf(y[i] * conjf(y[i]));
    /* the median from a sample of the bins, a full sort is not needed */
    static float smp[4096];
    for (int i = 0; i < 4096; i++)
        smp[i] = pw[(int)((long)i * n / 4096)];
    for (int i = 1; i < 4096; i++) /* insertion sort of 4096 */
        for (int j = i; j > 0 && smp[j - 1] > smp[j]; j--) {
            float t = smp[j];
            smp[j] = smp[j - 1];
            smp[j - 1] = t;
        }
    float lim = smp[2048] * 400.0f; /* 26 dB */
    for (int i = 0; i < n; i++)
        if (pw[i] > lim)
            for (int d = -1; d <= 1; d++)
                y[(i + d + n) % n] = 0;
    /* back: the inverse FFT as the conjugate of the FFT of the conjugate */
    for (int i = 0; i < n; i++)
        y[i] = conjf(y[i]);
    fft(y, n);
    double complex r = 0;
    double p = 0;
    for (int i = 0; i < n - q; i++) {
        double complex a = conj((double complex)y[i]), b = conj((double complex)y[i + q]);
        r += a * conj(b);
        p += creal(a * conj(a));
    }
    if (p <= 0 || cabs(r) / p < 0.02)
        return NAN;
    return -carg(r) / (2 * M_PI) * FC_RATE / q;
}

/* GNSS: PPS pulses on /dev/pps0 within 2.5 s */
static bool fc_pps(void)
{
    int fd = open("/dev/pps0", O_RDONLY);
    struct pps_fdata d;
    bool ok;

    if (fd < 0)
        return false;
    memset(&d, 0, sizeof(d));
    d.timeout.sec = 2;
    d.timeout.nsec = 500000000;
    ok = ioctl(fd, PPS_FETCH, &d) == 0;
    close(fd);
    return ok;
}

static int cal_freq(void)
{
    static const int lags[] = { 56, 112, 224, 448, 896, 1792 };
    static const char *const fft[] = { "1K", "2K", "4K", "8K", "16K", "32K" };
    static double complex x[FC_N];
    snd_pcm_t *c;
    int best_ch = 0, best_k = -1, best_g = 0;
    double best_m = 0;

    /* 1 GNSS */
    out("CAL freq try gnss");
    if (!fc_pps())
        out("CAL freq fail gnss no PPS (no fix, no antenna?)");
    else
        out("CAL freq fail gnss PPS present, the sample count is not implemented yet");

    /* 2 DVB-T/T2 */
    out("CAL freq try dvbt");
    par.rate = FC_RATE;
    par.lna = FC_LNA;
    par.ppm = cfg.ppm; /* -x: 0 for the error itself, else a detuning to test with */
    pthread_mutex_lock(&sx_lock);
    sx_rx_config();
    pthread_mutex_unlock(&sx_lock);
    c = rf_pcm(RF_CAPTURE, SND_PCM_STREAM_CAPTURE, 4096, 65536, 1);
    if (!c) {
        out("ERR capture");
        return 1;
    }
    /* 21-25 (26, 514 MHz, is beyond the receiver), then once more with the
     * gain of -l: a transmitter nearby may be too much for FC_LNA */
    for (int i = 0; i < 10 && !quit; i++) {
        int ch = 21 + i % 5;
        if (i == 5) {
            if (best_k >= 0 || cfg.lna / 6 * 6 == FC_LNA)
                break;
            par.lna = cfg.lna / 6 * 6;
            pthread_mutex_lock(&sx_lock);
            sx_rx_config();
            pthread_mutex_unlock(&sx_lock);
        }
        uint64_t f = 474000000ull + 8000000ull * (ch - 21) + 1000000;
        if (fc_grab(c, f, x, FC_N / 4) != 0)
            break;
        /* the strongest prefix over the FFT sizes and guard intervals */
        double m = 0;
        int k = -1, gk = 0;
        for (int i = 0; i < 6; i++)
            for (int j = 0; j < FC_GUARDS; j++) {
                double complex r;
                double rho = fc_cp(x, FC_N / 4, lags[i], lags[i] * (1 + fc_guard[j]),
                                   lags[i] * fc_guard[j], &r);
                if (rho > m) {
                    m = rho;
                    k = i;
                    gk = j;
                }
            }
        bool found = m > FC_FOUND;
        out("CAL freq %s dvbt ch%d %.0f MHz %s %s %.2f", found ? "found" : "skip", ch,
            (f - 1000000) / 1e6, k >= 0 ? fft[k] : "-", k >= 0 ? fc_gname[gk] : "-", m);
        if (found && m > best_m) {
            best_m = m;
            best_ch = ch;
            best_k = k;
            best_g = gk;
        }
    }
    if (best_k >= 0 && !quit) {
        /* 6 s: 3 at the middle + 1 MHz, 3 at - 1 MHz */
        double sum = 0, sum2 = 0;
        int n = 0;
        bool amb = false;
        uint64_t mid = 474000000ull + 8000000ull * (best_ch - 21);
        for (int t = 0; t < 6 && !quit; t++) {
            uint64_t f = t < 3 ? mid + 1000000 : mid - 1000000;
            if (fc_grab(c, f, x, FC_N) != 0)
                break;
            int L = lags[best_k];
            double complex r = 0;
            int seg = 0;
            /* 0.2 s at a time: a DVB-T2 frame (about 250 ms) starts with a P1
             * symbol that shifts the symbol grid, one fold over a second
             * would smear the prefix. The offset's phase is the same in all. */
            for (int i = 0; i + FC_SEG <= FC_N; i += FC_SEG) { /* 5 of them */
                double complex ri;
                if (fc_cp(x + i, FC_SEG, L, L * (1 + fc_guard[best_g]), L * fc_guard[best_g], &ri) >
                    FC_FOUND) {
                    r += ri;
                    seg++;
                }
            }
            if (seg < 2)
                break; /* lost it */
            /* -2 pi e L / fs, e known modulo fs / L */
            double e = -carg(r) / (2 * M_PI) * FC_RATE / L, span = (double)FC_RATE / L;
            double lim = 0.4 * span; /* the unambiguous range, a margin kept */
            if (L >= 896) { /* 16K, 32K: the coarse value picks the branch */
                double ec = fc_coarse(x, FC_N, L);
                if (!isnan(ec)) {
                    e += span * round((ec - e) / span);
                    /* its bias is under 10 Hz (measured), the margin 5 %:
                     * +-502 Hz, +-1.04 ppm at 482 MHz */
                    lim = 0.45 * FC_RATE / (L / 4.0);
                    if (fabs(ec - e) > 0.25 * span)
                        amb = true; /* the two disagree */
                }
            }
            if (fabs(e) > lim)
                amb = true; /* near the edge of the unambiguous range */
            /* the signal e Hz off where it should be: the LO -e Hz off, the
             * reference by -e/f too fast. The correction (freq_corr programs
             * f (1 + c)) is e/f. Checked on air: e -50 Hz at 483 MHz, a
             * correction of -0.103 ppm moved it by -61 Hz (two 30.5 Hz steps). */
            double ppm = e / (f / 1e6);
            sum += ppm;
            sum2 += ppm * ppm;
            n++;
        }
        if (n == 6 && amb) {
            out("CAL freq fail dvbt the offset is near +-%.0f Hz, ambiguous (%s)",
                0.5 * FC_RATE / lags[best_k], fft[best_k]);
        } else if (n == 6) {
            double mean = sum / n, sd = sqrt(fmax(0, sum2 / (n - 1.0) - mean * mean * n / (n - 1.0)));
            /* the spread of the six, plus 0.01 ppm for what differs between methods */
            double unc = sqrt(sd * sd / n + 0.01 * 0.01);
            /* the charger's die temperature: the TCXO's surroundings (biased
             * high while it charges, its inductor next to it warms) */
            out("CAL freq temp %.1f", charger("DieTemperature"));
            out("CAL freq result %+.4f %.4f dvbt ch%d %.0f MHz %s %s", mean, unc, best_ch, mid / 1e6,
                fft[best_k], fc_gname[best_g]);
            snd_pcm_drop(c);
            snd_pcm_close(c);
            return 0;
        } else if (!quit) {
            out("CAL freq fail dvbt lost the multiplex while measuring");
        }
    } else if (!quit) {
        out("CAL freq fail dvbt no multiplex on channels 21-25");
    }
    snd_pcm_drop(c);
    snd_pcm_close(c);
    if (quit)
        return 1;
    /* 3.. the others */
    out("CAL freq skip lte450 not implemented yet");
    out("CAL freq skip tetra not implemented yet");
    out("CAL freq skip ntp not implemented yet");
    out("CAL freq none");
    return 1;
}

/* ---- rxdc: the receiver's DC offset ------------------------------------------ */

#define RXDC_POINTS 10 /* 360 to 510 MHz, 16.7 MHz apart */

static int cal_rx_dc(void)
{
    static int32_t raw[2 * 1024];
    snd_pcm_t *p;

    linht_ctrl_atten_set(1, 31.5); /* no signal from outside */
    linht_ctrl_atten_set(2, 31.5);
    par.lna = 0;
    par.rate = 125000;
    pthread_mutex_lock(&sx_lock);
    sx_rx_config();
    pthread_mutex_unlock(&sx_lock);
    p = rf_pcm(RF_CAPTURE, SND_PCM_STREAM_CAPTURE, 1024, 16384, 1);
    if (!p) {
        out("ERR capture");
        return 1;
    }
    for (int k = 0; k < RXDC_POINTS && !quit; k++) {
        double si = 0, sq = 0;
        long n = 0;
        float mhz = 360.0f + 150.0f * (float)k / (RXDC_POINTS - 1);

        sx1255_set_rx_freq(corr((uint64_t)(mhz * 1e6)));
        snd_pcm_drop(p);
        snd_pcm_prepare(p);
        snd_pcm_start(p);
        for (long got = 0; got < 125000 * 135 / 100 && !quit;) { /* 0.15 s settle, 1.2 s */
            snd_pcm_sframes_t r = snd_pcm_readi(p, raw, 1024);
            if (r < 0) {
                snd_pcm_recover(p, (int)r, 1);
                snd_pcm_start(p);
                continue;
            }
            for (snd_pcm_sframes_t i = 0; i < r; i++, got++)
                if (got >= 125000 * 15 / 100) {
                    si += raw[2 * i] / 2147483648.0;
                    sq += raw[2 * i + 1] / 2147483648.0;
                    n++;
                }
        }
        if (n)
            out("CAL rxdc %.1f %+.7f %+.7f", mhz, si / n, sq / n);
    }
    snd_pcm_drop(p);
    snd_pcm_close(p);
    out("CAL rxdc done");
    return 0;
}

/* ---- iq: the IQ imbalance of the receiver and the transmitter ------------------ */

#define IQ_TONE 10000.0 /* Hz above the transmitter */
#define IQ_OFS 20000    /* the receiver above the transmitter */
#define IQ_N 16384      /* 131 ms at 125 kS/s, 7.6 Hz a bin */
#define IQ_RX_POINTS 10 /* 360 to 510 MHz, as the DC table */
#define IQ_TX_POINTS 4  /* 420 to 450 MHz, where it transmits */

static pthread_mutex_t iq_lock = PTHREAD_MUTEX_INITIALIZER;
static float complex iq_v; /* the transmitter's correction being tried */
static atomic_bool iq_run;

static void fft(float complex *x, int n)
{
    for (int i = 1, j = 0; i < n; i++) {
        int b = n >> 1;
        for (; j & b; b >>= 1)
            j ^= b;
        j ^= b;
        if (i < j) {
            float complex t = x[i];
            x[i] = x[j];
            x[j] = t;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        float complex w = cexpf(-2 * I * (float)M_PI / len);
        for (int i = 0; i < n; i += len) {
            float complex u = 1;
            for (int k = 0; k < len / 2; k++) {
                float complex a = x[i + k], b = x[i + k + len / 2] * u;
                x[i + k] = a + b;
                x[i + k + len / 2] = a - b;
                u *= w;
            }
        }
    }
}

/* the tone, with the correction of the moment, as long as iq_run */
static void *iq_tx(void *arg)
{
    snd_pcm_t *p = arg;
    static int32_t b[2 * 1024];
    double ph = 0, w = 2 * M_PI * IQ_TONE / TX_RATE;

    while (atomic_load(&iq_run) && !quit) {
        pthread_mutex_lock(&iq_lock);
        float complex v = iq_v;
        pthread_mutex_unlock(&iq_lock);
        for (int i = 0; i < 1024; i++) {
            float complex x = 0.5f * cexpf(I * (float)ph);
            ph = remainder(ph + w, 2 * M_PI);
            x = x - v * conjf(x) + cfg.dc;
            b[2 * i] = (int32_t)lrintf(crealf(x) * 2147483520.0f);
            b[2 * i + 1] = (int32_t)lrintf(cimagf(x) * 2147483520.0f);
        }
        snd_pcm_sframes_t r = snd_pcm_writei(p, b, 1024);
        if (r < 0)
            snd_pcm_recover(p, (int)r, 1);
    }
    return NULL;
}

/* IQ_N fresh samples, Hann windowed, transformed */
static int iq_grab(snd_pcm_t *c, float complex *x)
{
    static int32_t raw[2 * 1024];
    int got = -4096; /* the first 33 ms are dropped */

    snd_pcm_drop(c);
    snd_pcm_prepare(c);
    snd_pcm_start(c);
    while (got < IQ_N && !quit) {
        snd_pcm_sframes_t r = snd_pcm_readi(c, raw, 1024);
        if (r < 0) {
            snd_pcm_recover(c, (int)r, 1);
            snd_pcm_start(c);
            continue;
        }
        for (snd_pcm_sframes_t i = 0; i < r && got < IQ_N; i++, got++)
            if (got >= 0) {
                float h = 0.5f - 0.5f * cosf(2 * (float)M_PI * got / IQ_N);
                x[got] = h * (raw[2 * i] / 2147483648.0f + I * (raw[2 * i + 1] / 2147483648.0f));
            }
    }
    if (quit)
        return -1;
    fft(x, IQ_N);
    return 0;
}

/* the bin of the largest value within +-w bins of k */
static int iq_peak(const float complex *X, int k, int w)
{
    int best = k;
    for (int i = k - w; i <= k + w; i++) {
        int j = (i + IQ_N) % IQ_N;
        if (cabsf(X[j]) > cabsf(X[(best + IQ_N) % IQ_N]))
            best = j;
    }
    return (best + IQ_N) % IQ_N;
}

/* the power of +-2 bins around k */
static double iq_pow(const float complex *X, int k)
{
    double s = 0;
    for (int i = k - 2; i <= k + 2; i++) {
        float complex v = X[(i + IQ_N) % IQ_N];
        s += crealf(v) * crealf(v) + cimagf(v) * cimagf(v);
    }
    return s;
}

/* the transmitter's image against its tone with correction v */
static double iq_tx_image(snd_pcm_t *c, float complex *X, float complex v, int kw)
{
    pthread_mutex_lock(&iq_lock);
    iq_v = v;
    pthread_mutex_unlock(&iq_lock);
    usleep(120000); /* the new samples through the playback buffer */
    if (iq_grab(c, X) != 0)
        return NAN;
    int ki = iq_peak(X, kw - (int)lround(2 * IQ_TONE * IQ_N / TX_RATE), 4);
    return iq_pow(X, ki) / iq_pow(X, kw);
}

/* the bottom of the image power around v, from 5 points d apart */
static float complex iq_step(snd_pcm_t *c, float complex *X, float complex v, float d, int kw,
                             double *f0)
{
    double f[5];
    const float complex at[5] = { 0, d, -d, I * d, -I * d };

    for (int i = 0; i < 5; i++)
        f[i] = iq_tx_image(c, X, v + at[i], kw);
    *f0 = f[0];
    double cx = f[1] + f[2] - 2 * f[0], cy = f[3] + f[4] - 2 * f[0];
    float dx = cx > 0 ? (float)(-(f[1] - f[2]) * d / (2 * cx)) : 0;
    float dy = cy > 0 ? (float)(-(f[3] - f[4]) * d / (2 * cy)) : 0;
    /* no more than one step d at a time */
    dx = fmaxf(-d, fminf(d, dx));
    dy = fmaxf(-d, fminf(d, dy));
    return v + dx + I * dy;
}

/* the transmitter at ftx, the receiver IQ_OFS above, both locked */
static void iq_tune(uint64_t ftx)
{
    sx1255_set_tx_freq(corr(ftx));
    sx1255_set_rx_freq(corr(ftx + IQ_OFS));
    sx1255_wait_pll_lock(true, true, 200000);
    usleep(100000);
}

/* the bin of the tone in the receiver */
static int iq_tone_bin(const float complex *X)
{
    return iq_peak(X, IQ_N - (int)lround((IQ_OFS - IQ_TONE) * IQ_N / TX_RATE), 40);
}

static int cal_iqbal(void)
{
    static float complex X[IQ_N];
    pthread_t t;
    snd_pcm_t *pb, *c;
    float complex vf = 0; /* the TX correction at the last frequency */
    int r = 1;

    linht_ctrl_pa_enable_set(false); /* nothing to the antenna */
    linht_ctrl_tx_rx_switch_set(false);
    sx1255_reset();
    sx1255_set_rate(SX1255_RATE_125K);
    sx1255_set_tx_freq(corr(433500000));
    sx1255_set_rx_freq(corr(433500000 + IQ_OFS));
    sx1255_set_lna_gain((uint8_t)(cfg.lna / 6 * 6));
    sx1255_set_pga_gain((uint8_t)cfg.pga);
    sx1255_set_dac_gain((int8_t)cfg.dac);
    sx1255_set_mixer_gain(cfg.mix);
    sx1255_enable_tx(true);
    if (sx1255_wait_pll_lock(true, false, 200000) != 0) {
        out("ERR TX PLL");
        sx1255_enable_tx(false);
        return 1;
    }
    sx1255_enable_tx_pa(true); /* the chip's driver, into its receiver */
    sx1255_enable_rx(true);
    sx1255_enable_rf_loopback(true);
    pb = rf_pcm(RF_PLAYBACK, SND_PCM_STREAM_PLAYBACK, 1024, 8192, 2048);
    c = rf_pcm(RF_CAPTURE, SND_PCM_STREAM_CAPTURE, 1024, 16384, 1);
    if (!pb || !c) {
        out("ERR sound");
        goto end;
    }
    atomic_store(&iq_run, true);
    if (pthread_create(&t, NULL, iq_tx, pb) != 0)
        goto end;
    usleep(300000);

    /* the receiver over its range: the tone and its exact mirror */
    for (int p = 0; p < IQ_RX_POINTS && !quit; p++) {
        float mhz = 360.0f + 150.0f * (float)p / (IQ_RX_POINTS - 1);
        float complex w = 0;
        double irr0 = 0, irr1 = 0;
        int kw = 0;

        iq_tune((uint64_t)(mhz * 1e6) - IQ_OFS);
        for (int n = 0; n < 3 && !quit; n++) {
            if (iq_grab(c, X) != 0)
                break;
            kw = iq_tone_bin(X);
            float complex A = X[kw], B = X[(IQ_N - kw) % IQ_N];
            w += B / conjf(A) / 3;
            irr0 += 20 * log10(cabsf(A) / cabsf(B)) / 3;
        }
        if (quit || iq_grab(c, X) != 0)
            break;
        /* a check on a fresh capture: the correction is linear, in the
         * spectrum B' = B - w conj(A) */
        float complex A = X[kw], B = X[(IQ_N - kw) % IQ_N];
        irr1 = 20 * log10(cabsf(A - w * conjf(B)) / cabsf(B - w * conjf(A)));
        out("CAL iq rx %.1f %+.6f %+.6f %.1f %.1f", mhz, crealf(w), cimagf(w), irr0, irr1);
    }

    /* the receiver over its PGA gain at 433.5 MHz: the difference to the
     * PGA of the frequency table (-p), added to it by the programs */
    {
        float complex wp[16];
        int ng = 0;

        iq_tune(433500000 - IQ_OFS);
        for (int g = 0; g <= 30 && !quit; g += 2, ng++) {
            float complex w = 0;

            sx1255_set_pga_gain((uint8_t)g);
            usleep(30000);
            for (int n = 0; n < 3 && !quit; n++) {
                if (iq_grab(c, X) != 0)
                    break;
                int kw = iq_tone_bin(X);
                w += X[(IQ_N - kw) % IQ_N] / conjf(X[kw]) / 3;
            }
            wp[ng] = w;
        }
        sx1255_set_pga_gain((uint8_t)cfg.pga);
        if (quit)
            goto stop;
        int ref = cfg.pga < 0 ? 0 : cfg.pga > 30 ? 15 : cfg.pga / 2;
        for (int i = 0; i < ng; i++)
            out("CAL iq rxpga %d %+.6f %+.6f", 2 * i, crealf(wp[i] - wp[ref]),
                cimagf(wp[i] - wp[ref]));
    }

    /* the transmitter over 420-450 MHz: its image near -30 kHz to the smallest */
    for (int p = 0; p < IQ_TX_POINTS && !quit; p++) {
        float mhz = 420.0f + 30.0f * (float)p / (IQ_TX_POINTS - 1);
        const float d[3] = { 0.02f, 0.006f, 0.002f };
        float complex v = 0;
        double f0 = 0, first = 0;

        pthread_mutex_lock(&iq_lock);
        iq_v = 0;
        pthread_mutex_unlock(&iq_lock);
        iq_tune((uint64_t)(mhz * 1e6));
        if (iq_grab(c, X) != 0)
            break;
        int kw = iq_tone_bin(X);
        for (int i = 0; i < 3 && !quit; i++) {
            v = iq_step(c, X, v, d[i], kw, &f0);
            if (i == 0)
                first = f0;
        }
        if (quit)
            break;
        double last = iq_tx_image(c, X, v, kw);
        out("CAL iq tx %.1f %+.6f %+.6f %.1f %.1f", mhz, crealf(v), cimagf(v),
            -10 * log10(first), -10 * log10(last));
        vf = v;
    }

    /* the transmitter over its mixer gain at 435 MHz, -37.5 to -7.5 dB: the
     * difference to the mixer gain of the frequency table (-M). From the
     * neighbour on, two finer rounds are enough. */
    {
        float complex vm[16], v = vf;
        double last = 1;
        int nm = 0;

        iq_tune(435000000);
        for (int i = 0; i < 16 && !quit; i++, nm++) {
            const float d[3] = { 0.02f, 0.006f, 0.002f };
            double f0;

            sx1255_set_mixer_gain(-37.5f + 2 * (float)i);
            usleep(30000);
            if (iq_grab(c, X) != 0)
                break;
            int kw = iq_tone_bin(X);
            for (int k = i == 0 ? 0 : 1; k < 3 && !quit; k++)
                v = iq_step(c, X, v, d[k], kw, &f0);
            if (quit)
                break;
            last = iq_tx_image(c, X, v, kw);
            vm[i] = v;
            (void)last;
        }
        sx1255_set_mixer_gain(cfg.mix);
        if (quit)
            goto stop;
        int ref = (int)lroundf((cfg.mix + 37.5f) / 2);
        ref = ref < 0 ? 0 : ref > 15 ? 15 : ref;
        for (int i = 0; i < nm; i++)
            out("CAL iq txmix %.1f %+.6f %+.6f", -37.5 + 2 * i, crealf(vm[i] - vm[ref]),
                cimagf(vm[i] - vm[ref]));
    }
stop:
    r = quit ? 1 : 0;
    atomic_store(&iq_run, false);
    pthread_join(t, NULL);
end:
    if (pb) {
        snd_pcm_drop(pb);
        snd_pcm_close(pb);
    }
    if (c) {
        snd_pcm_drop(c);
        snd_pcm_close(c);
    }
    sx1255_enable_rf_loopback(false);
    rf_off();
    sx1255_enable_rx(false);
    out("CAL iq done");
    return r;
}

/* ---- lo: the LO leakage correction over the mixer gain ------------------------ */

/*
 * As linht-m17 -L (the method of CAL 1 before, -72 dBc on a B210 at mixer
 * -13.5), for each mixer gain: the SX1255 loops its TX back into its RX
 * inside the chip, the board PA off, the receiver LO_OFS away, and a bowl
 * through six points of the carrier's power finds the DC with the least of
 * it, in rounds of 0.04, 0.01 and 0.0025. From -7.5 dB down, each from the
 * last one 2 dB larger (the leakage is about the same at the antenna, so
 * the baseband DC grows as the gain drops). At 433.5 MHz: it hardly
 * changes over 420-450 MHz.
 */

#define LO_OFS 20000.0
#define LO_N 512
static snd_pcm_t *lo_pl, *lo_cp;

static double lo_level(float complex v)
{
    static int32_t ob[2 * LO_N], ib[2 * LO_N];
    double complex acc = 0;
    int k = 0;

    for (int i = 0; i < LO_N; i++) {
        ob[2 * i] = (int32_t)(fminf(0.99f, fmaxf(-0.99f, crealf(v))) * 2147483647.f);
        ob[2 * i + 1] = (int32_t)(fminf(0.99f, fmaxf(-0.99f, cimagf(v))) * 2147483647.f);
    }
    /* 8 blocks (33 ms) settle through the buffers, 4 are measured */
    for (int b = 0; b < 12; b++) {
        for (int done = 0, tries = 0; done < LO_N; tries++) {
            snd_pcm_sframes_t w = snd_pcm_writei(lo_pl, ob + 2 * done, LO_N - done);

            if (tries > 4)
                return -1;
            if (w < 0 && snd_pcm_recover(lo_pl, (int)w, 1) < 0)
                return -1;
            done += w > 0 ? (int)w : 0;
        }
        for (int done = 0, tries = 0; done < LO_N; tries++) {
            snd_pcm_sframes_t r = snd_pcm_readi(lo_cp, ib + 2 * done, LO_N - done);

            if (tries > 4)
                return -1;
            if (r < 0) {
                if (snd_pcm_recover(lo_cp, (int)r, 1) < 0)
                    return -1;
                snd_pcm_start(lo_cp);
                continue;
            }
            done += (int)r;
        }
        if (b < 8)
            continue;
        for (int i = 0; i < LO_N; i++, k++) {
            double complex x = (ib[2 * i] + I * (double)ib[2 * i + 1]) / 2147483648.0;

            acc += x * cexp(I * 2 * M_PI * LO_OFS * k / TX_RATE);
        }
    }
    return pow(cabs(acc) / k, 2);
}

/* vertex of p = A x^2 + B y^2 + C xy + D x + E y + F through six points */
static bool lo_vertex(const double p[6], double *x, double *y)
{
    static const int px[6] = { 0, 1, -1, 0, 0, 1 }, py[6] = { 0, 0, 0, 1, -1, 1 };
    double m[6][7], c[6];

    for (int k = 0; k < 6; k++) {
        double a = px[k], b = py[k];
        double row[7] = { a * a, b * b, a * b, a, b, 1, p[k] };

        memcpy(m[k], row, sizeof(row));
    }
    for (int col = 0; col < 6; col++) {
        int piv = col;

        for (int r = col + 1; r < 6; r++)
            if (fabs(m[r][col]) > fabs(m[piv][col]))
                piv = r;
        for (int k = 0; k < 7; k++) {
            double t = m[col][k];

            m[col][k] = m[piv][k];
            m[piv][k] = t;
        }
        if (fabs(m[col][col]) < 1e-30)
            return false;
        for (int r = 0; r < 6; r++) {
            double f = m[r][col] / m[col][col];

            if (r == col)
                continue;
            for (int k = 0; k < 7; k++)
                m[r][k] -= f * m[col][k];
        }
    }
    for (int k = 0; k < 6; k++)
        c[k] = m[k][6] / m[k][k];
    double det = 4 * c[0] * c[1] - c[2] * c[2];
    if (c[0] <= 0 || det <= 0)
        return false; /* no bowl */
    *x = (-2 * c[1] * c[3] + c[2] * c[4]) / det;
    *y = (-2 * c[0] * c[4] + c[2] * c[3]) / det;
    return fabs(*x) <= 4 && fabs(*y) <= 4; /* not far outside the points */
}

/* one round around *dc: the leakage there (p0), and after if it improved */
static bool lo_round(float complex *dc, float step, double *p0, double *after)
{
    static const int px[6] = { 0, 1, -1, 0, 0, 1 }, py[6] = { 0, 0, 0, 1, -1, 1 };
    double p[6], x, y;

    *after = -1;
    for (int k = 0; k < 6; k++) {
        p[k] = lo_level(*dc + step * (px[k] + I * py[k]));
        if (p[k] < 0)
            return false;
    }
    *p0 = p[0];
    if (lo_vertex(p, &x, &y)) {
        float complex c = *dc + step * (float)x + I * step * (float)y;

        *after = lo_level(c);
        if (*after >= 0 && *after < p[0])
            *dc = c;
    }
    return true;
}

/*
 * The leakage drifts with the temperature: the same correction gave -47.5
 * and an hour later -57 dBc at mixer -25.5 (B210, 2026-12-07). The lower
 * the mixer gain the larger the baseband DC that cancels it, so the more
 * a drift costs: below about -27.5 dB the DC (0.4 of full scale at -31.5)
 * also drives the modulator nonlinear, carrier and image both near -35
 * dBc whatever the correction. Measuring it through the PA instead of the
 * loopback was tried and was no better. linht-tetra measures it again
 * before each transmission.
 */
static int cal_lo(void)
{
    static const float steps[3] = { 0.04f, 0.01f, 0.0025f };
    float complex dc;
    int r = 1;

    linht_ctrl_pa_enable_set(false);
    linht_ctrl_tx_rx_switch_set(false);
    sx1255_reset();
    sx1255_set_rate(SX1255_RATE_125K);
    sx1255_set_tx_freq(corr(433500000));
    sx1255_set_rx_freq(corr(433500000 + (uint64_t)LO_OFS));
    sx1255_set_lna_gain((uint8_t)(cfg.lna / 6 * 6));
    sx1255_set_pga_gain((uint8_t)cfg.pga);
    sx1255_set_dac_gain((int8_t)cfg.dac);
    sx1255_set_mixer_gain(-7.5f);
    sx1255_enable_rx(true);
    sx1255_enable_tx(true);
    if (sx1255_wait_pll_lock(true, true, 200000) != 0) {
        out("ERR no PLL lock");
        goto end;
    }
    sx1255_enable_tx_pa(true); /* the chip's driver only */
    sx1255_enable_rf_loopback(true);
    lo_pl = rf_pcm(RF_PLAYBACK, SND_PCM_STREAM_PLAYBACK, LO_N, 4 * LO_N, LO_N);
    lo_cp = rf_pcm(RF_CAPTURE, SND_PCM_STREAM_CAPTURE, LO_N, 16 * LO_N, 1);
    if (!lo_pl || !lo_cp) {
        out("ERR sound");
        goto end;
    }
    snd_pcm_start(lo_cp);
    /* the start: -o at -M, scaled to -7.5 dB */
    dc = cfg.dc * powf(10, (cfg.mix + 7.5f) / 20);
    for (int i = 15; i >= 0 && !quit; i--) {
        float mix = -37.5f + 2 * (float)i;
        double first = -1, last = -1, p0, after;

        sx1255_set_mixer_gain(mix);
        if (i < 15)
            dc *= powf(10, 2.0f / 20);
        for (int k = 0; k < 3 && !quit; k++) {
            if (!lo_round(&dc, steps[k], &p0, &after)) {
                out("ERR sound card");
                goto end;
            }
            if (first < 0)
                first = p0;
            last = after >= 0 && after < p0 ? after : p0;
        }
        if (quit)
            break;
        out("CAL lo %.1f %.4f %.4f %.1f", mix, crealf(dc), cimagf(dc), 10 * log10(last / first));
    }
    r = quit ? 1 : 0;
end:
    if (lo_pl) {
        snd_pcm_drop(lo_pl);
        snd_pcm_close(lo_pl);
        lo_pl = NULL;
    }
    if (lo_cp) {
        snd_pcm_drop(lo_cp);
        snd_pcm_close(lo_cp);
        lo_cp = NULL;
    }
    sx1255_enable_rf_loopback(false);
    rf_off();
    sx1255_enable_rx(false);
    out("CAL lo done");
    return r;
}


/* ---- txresp: the transmitter's response, through the loopback --------------- */

/*
 * A tone at each offset from -60 to +60 kHz in 2.5 kHz steps, the board PA
 * off, the chip's loopback on. The receiver is retuned for each so that the
 * tone always lands TR_AT above its centre: its own (larger) droop is then
 * the same for every tone and drops out. The tone's power is the sum of the
 * bins within +-80 Hz (the two synthesizers round to 30.5 Hz steps each
 * their own way, so it is not exactly at TR_AT). Two passes, the first
 * settles. Relative to the mean at +-5 kHz (0 Hz holds the LO leakage too).
 * The source of the constant in txcomp.h, and its check on any unit.
 */
#define TR_AT 5000.0
#define TR_N 16384

static atomic_long tr_hz;
static atomic_bool tr_run;

static void *tr_tx(void *arg)
{
    snd_pcm_t *p = arg;
    static int32_t b[2 * 1024];
    double ph = 0;

    while (atomic_load(&tr_run) && !quit) {
        double w = 2 * M_PI * (double)atomic_load(&tr_hz) / TX_RATE;
        for (int i = 0; i < 1024; i++) {
            float complex x = 0.5f * cexpf(I * (float)ph) + cfg.dc;
            ph = remainder(ph + w, 2 * M_PI);
            b[2 * i] = (int32_t)lrintf(crealf(x) * 2147483520.0f);
            b[2 * i + 1] = (int32_t)lrintf(cimagf(x) * 2147483520.0f);
        }
        snd_pcm_sframes_t r = snd_pcm_writei(p, b, 1024);
        if (r < 0)
            snd_pcm_recover(p, (int)r, 1);
    }
    return NULL;
}

static int cal_txresp(void)
{
    static int32_t raw[2 * 1024];
    static float complex x[TR_N];
    double db[64], ref = 0;
    int n = 0, r = 1;
    snd_pcm_t *pb, *c;
    pthread_t t;
    const uint64_t f = 433500000;

    linht_ctrl_pa_enable_set(false); /* nothing to the antenna */
    linht_ctrl_tx_rx_switch_set(false);
    sx1255_reset();
    sx1255_set_rate(SX1255_RATE_125K);
    sx1255_set_tx_freq(corr(f));
    sx1255_set_rx_freq(corr(f));
    sx1255_set_dac_gain((int8_t)cfg.dac);
    sx1255_set_mixer_gain(cfg.mix);
    sx1255_set_lna_gain((uint8_t)(cfg.lna / 6 * 6));
    sx1255_set_pga_gain((uint8_t)cfg.pga);
    sx1255_enable_tx(true);
    if (sx1255_wait_pll_lock(true, false, 200000) != 0) {
        out("ERR TX PLL");
        return 1;
    }
    sx1255_enable_tx_pa(true); /* the chip's driver, into its receiver */
    sx1255_enable_rx(true);
    sx1255_enable_rf_loopback(true);
    pb = rf_pcm(RF_PLAYBACK, SND_PCM_STREAM_PLAYBACK, 1024, 8192, 2048);
    c = rf_pcm(RF_CAPTURE, SND_PCM_STREAM_CAPTURE, 1024, 16384, 1);
    if (!pb || !c) {
        out("ERR sound");
        goto end;
    }
    atomic_store(&tr_hz, -60000);
    atomic_store(&tr_run, true);
    if (pthread_create(&t, NULL, tr_tx, pb) != 0)
        goto end;
    usleep(300000);
    for (int pass = 0; pass < 2 && !quit; pass++) {
        n = 0;
        for (long off = -60000; off <= 60000 && !quit; off += 2500, n++) {
            atomic_store(&tr_hz, off);
            sx1255_set_rx_freq(corr((uint64_t)((long)f + off - (long)TR_AT)));
            sx1255_wait_pll_lock(false, true, 200000);
            usleep(80000); /* the new tone through the playback buffer */
            snd_pcm_drop(c);
            snd_pcm_prepare(c);
            snd_pcm_start(c);
            int got = -2048;
            while (got < TR_N && !quit) {
                snd_pcm_sframes_t k = snd_pcm_readi(c, raw, 1024);
                if (k < 0) {
                    snd_pcm_recover(c, (int)k, 1);
                    snd_pcm_start(c);
                    continue;
                }
                for (int i = 0; i < k && got < TR_N; i++, got++)
                    if (got >= 0)
                        x[got] = (raw[2 * i] + I * (float)raw[2 * i + 1]) / 2147483648.0f;
            }
            double pw = 0;
            for (int b = -11; b <= 11; b++) {
                double complex q = 0, w = cexp(-I * 2 * M_PI * (TR_AT + b * TX_RATE / (double)TR_N) / TX_RATE), ph = 1;
                for (int i = 0; i < TR_N; i++, ph *= w)
                    q += (0.5 - 0.5 * cos(2 * M_PI * i / TR_N)) * x[i] * ph;
                pw += pow(cabs(q), 2);
            }
            db[n] = 10 * log10(pw + 1e-30);
        }
    }
    atomic_store(&tr_run, false);
    pthread_join(t, NULL);
    if (quit)
        goto end;
    for (int i = 0; i < n; i++) {
        long off = -60000 + 2500L * i;
        if (labs(off) == 5000)
            ref += db[i] / 2;
    }
    for (int i = 0; i < n; i++) {
        long off = -60000 + 2500L * i;
        out("CAL txresp %ld %+.2f %+.2f", off, db[i] - ref, db[i] - ref + txcomp_gain_db((double)off) -
                                                                 txcomp_gain_db(5000));
    }
    r = 0;
end:
    if (pb) {
        snd_pcm_drop(pb);
        snd_pcm_close(pb);
    }
    if (c) {
        snd_pcm_drop(c);
        snd_pcm_close(c);
    }
    sx1255_enable_rf_loopback(false);
    rf_off();
    sx1255_enable_rx(false);
    out("CAL txresp done");
    return r;
}

/* ---- dpd: the PA's predistortion, a closed loop through its own receiver ------ */

/*
 * CAL 4. The PA's output reaches the SX1255's receiver input past the
 * attenuators (coupling on the board near the GRF5604: the level follows
 * the board PA, not the attenuators). That copy has a frequency response
 * of its own but no distortion that matters: a filter, then the PA's
 * curve. A DPD fitted from it at once gave -43.6 dBc ACPR on a B210 (the
 * B210's own fit -46.7). In a loop it is better than both: transmit with
 * the DPD of the moment, fit what is left of the gain curve, R(a) of
 * DPD+PA (a linear filter plus a memoryless odd polynomial), and update
 * G(b) = G(b) R(a), b the DPD's output for the input a. Three rounds gave
 * -48.4 dBc on the B210 (the factory DPD of 2026-12-03 -47.1, none -35.9),
 * each round about halving the rest (2026-12-07).
 *
 * The signal: pi/4-DQPSK at 18 kBd with RRC 0.35 as TETRA, 1.6 s, through
 * txcor_apply of linht-tetra/mod.c with the entry's amplitude and the CAL 1
 * and CAL 5 tables, as the transmitters do it. The board PA is ON: a dummy
 * load on the antenna, 420-450 MHz only, an alarm cuts the PA after 8 s.
 */

#define DPD_SYMS 30000 /* 1.67 s at 18 kBd */
#define DPD_SPAN 8     /* RRC symbols on each side */
#define DPD_LEAD 37500 /* 0.3 s without a signal first */
#define DPD_TAIL 12500
#define DPD_TAPS 4     /* the linear filter of the fit, +-4 samples */
#define DPD_OFS 20000  /* the receiver above the transmitter */
#define DPD_TPL 4096   /* samples of the reference to find the delay with */
#define DPD_BLK 1000   /* samples per phase estimate */
#define DPD_EDGE 3000  /* samples left out at each end of the fit */
#define TX_CAL_FILE "/var/lib/linht/factory/tx_cal.yaml"
#define CAL_DPD_MAX 16 /* entries CAL 4 measures, as linht-menu keeps them */

static float complex *dpd_u; /* the signal, peak 1 */
static long dpd_n;
static snd_pcm_t *dpd_cp;
static int32_t *dpd_rx;
static long dpd_rxn, dpd_rxmax;
static atomic_bool dpd_go;

static void dpd_alarm(int s)
{
    (void)s;
    linht_ctrl_pa_enable_set(false);
    sx1255_enable_tx_pa(false);
    sx1255_enable_tx(false);
    linht_ctrl_tx_rx_switch_set(false);
    _exit(3);
}

static double dpd_rrc(double t)
{
    const double a = 0.35;
    double x;

    if (fabs(t) < 1e-9)
        return 1.0 - a + 4.0 * a / M_PI;
    if (fabs(fabs(t) - 1.0 / (4.0 * a)) < 1e-9) {
        x = (1.0 + 2.0 / M_PI) * sin(M_PI / (4.0 * a)) +
            (1.0 - 2.0 / M_PI) * cos(M_PI / (4.0 * a));
        return a / sqrt(2.0) * x;
    }
    x = sin(M_PI * t * (1.0 - a)) + 4.0 * a * t * cos(M_PI * t * (1.0 + a));
    return x / (M_PI * t * (1.0 - 16.0 * a * a * t * t));
}

/* the test signal, peak 1 */
static int dpd_signal(void)
{
    static const double d[4] = { M_PI / 4, 3 * M_PI / 4, -M_PI / 4, -3 * M_PI / 4 };
    float complex *sym = malloc(DPD_SYMS * sizeof(*sym));
    long n0 = (long)ceil(DPD_SPAN * (double)TX_RATE / 18000.0);
    long n1 = (long)floor((DPD_SYMS - DPD_SPAN - 2) * (double)TX_RATE / 18000.0);
    uint32_t r = 12345;
    double ph = 0, peak = 0;

    if (!sym)
        return -1;
    for (int k = 0; k < DPD_SYMS; k++) {
        r = r * 1103515245u + 12345u;
        ph += d[(r >> 16) & 3];
        sym[k] = cexpf(I * (float)ph);
    }
    dpd_n = n1 - n0;
    dpd_u = malloc((size_t)dpd_n * sizeof(*dpd_u));
    if (!dpd_u) {
        free(sym);
        return -1;
    }
    for (long n = 0; n < dpd_n; n++) {
        double t = (double)(n + n0) * 18000.0 / TX_RATE;
        long k0 = (long)floor(t);
        double complex acc = 0;

        for (long k = k0 - DPD_SPAN; k <= k0 + DPD_SPAN + 1; k++)
            acc += sym[k] * dpd_rrc(t - (double)k);
        dpd_u[n] = (float complex)acc;
        if (cabs(acc) > peak)
            peak = cabs(acc);
    }
    for (long n = 0; n < dpd_n; n++)
        dpd_u[n] /= (float)peak;
    free(sym);
    return 0;
}

static void *dpd_rec(void *arg)
{
    (void)arg;
    snd_pcm_start(dpd_cp);
    while (atomic_load(&dpd_go) && dpd_rxn < dpd_rxmax) {
        long want = dpd_rxmax - dpd_rxn > 1024 ? 1024 : dpd_rxmax - dpd_rxn;
        snd_pcm_sframes_t r = snd_pcm_readi(dpd_cp, dpd_rx + 2 * dpd_rxn, (snd_pcm_uframes_t)want);
        if (r < 0) {
            snd_pcm_recover(dpd_cp, (int)r, 1);
            snd_pcm_start(dpd_cp);
            continue;
        }
        dpd_rxn += r;
    }
    return NULL;
}

/* one transmission of tx (n frames) with the board PA on, the receiver
 * recording DPD_OFS above */
static int dpd_trx(const int32_t *tx, long n, float mix, int lna, int pga)
{
    snd_pcm_t *pb;
    pthread_t t;
    int r = -1;

    rf_off();
    sx1255_reset();
    sx1255_set_rate(SX1255_RATE_125K);
    sx1255_set_tx_freq(corr(cfg.freq));
    sx1255_set_rx_freq(corr(cfg.freq + DPD_OFS));
    sx1255_set_dac_gain((int8_t)cfg.dac);
    sx1255_set_mixer_gain(mix);
    sx1255_set_lna_gain((uint8_t)lna);
    sx1255_set_pga_gain((uint8_t)pga);
    pb = rf_pcm(RF_PLAYBACK, SND_PCM_STREAM_PLAYBACK, 1024, 16384, 4096);
    dpd_cp = rf_pcm(RF_CAPTURE, SND_PCM_STREAM_CAPTURE, 1024, 16384, 1);
    if (!pb || !dpd_cp) {
        out("ERR sound");
        goto end;
    }
    sx1255_enable_tx(true);
    if (sx1255_wait_pll_lock(true, false, 200000) != 0) {
        out("ERR TX PLL");
        goto end;
    }
    sx1255_enable_tx_pa(true);
    sx1255_enable_rx(true);
    sx1255_wait_pll_lock(false, true, 200000);
    linht_ctrl_tx_rx_switch_set(true);
    alarm(8);
    linht_ctrl_pa_enable_set(true); /* the board PA last */
    linht_ctrl_red_led_set(true);
    dpd_rxn = 0;
    dpd_rxmax = n + TX_RATE / 2;
    atomic_store(&dpd_go, true);
    if (pthread_create(&t, NULL, dpd_rec, NULL) != 0) {
        rf_off();
        alarm(0);
        goto end;
    }
    for (long k = 0; k < n && !quit;) {
        snd_pcm_sframes_t w = snd_pcm_writei(pb, tx + 2 * k, (snd_pcm_uframes_t)(n - k > 1024 ? 1024 : n - k));
        if (w < 0) {
            snd_pcm_recover(pb, (int)w, 1);
            continue;
        }
        k += w;
    }
    if (!quit)
        snd_pcm_drain(pb);
    rf_off(); /* the board PA first */
    alarm(0);
    atomic_store(&dpd_go, false);
    pthread_join(t, NULL);
    r = quit ? -1 : 0;
end:
    if (pb) {
        snd_pcm_drop(pb);
        snd_pcm_close(pb);
    }
    if (dpd_cp) {
        snd_pcm_drop(dpd_cp);
        snd_pcm_close(dpd_cp);
        dpd_cp = NULL;
    }
    sx1255_enable_rx(false);
    return r;
}

/* solve A x = b in place, A n x (n+1) with b as the last column */
static int csolve(double complex *a, int n, double complex *x)
{
    for (int c = 0; c < n; c++) {
        int p = c;
        for (int r = c + 1; r < n; r++)
            if (cabs(a[r * (n + 1) + c]) > cabs(a[p * (n + 1) + c]))
                p = r;
        if (cabs(a[p * (n + 1) + c]) < 1e-300)
            return -1;
        for (int k = 0; k <= n; k++) {
            double complex t = a[c * (n + 1) + k];
            a[c * (n + 1) + k] = a[p * (n + 1) + k];
            a[p * (n + 1) + k] = t;
        }
        for (int r = 0; r < n; r++) {
            if (r == c)
                continue;
            double complex f = a[r * (n + 1) + c] / a[c * (n + 1) + c];
            for (int k = c; k <= n; k++)
                a[r * (n + 1) + k] -= f * a[c * (n + 1) + k];
        }
    }
    for (int c = 0; c < n; c++)
        x[c] = a[c * (n + 1) + n] / a[c * (n + 1) + c];
    return 0;
}

/* the received copy matched to dpd_u, sample by sample, into z: the
 * receiver's DC out, the signal to 0 Hz, a low-pass, the delay from a
 * correlation, the phase in blocks (the synthesizers' rounding, the drift) */
static int dpd_match(float complex *z, double *level)
{
    long rn = dpd_rxn, nf = 1;
    double complex mean = 0;
    float complex *y, *a, *b;
    static float h[63];
    int r = -1;

    while (nf < rn)
        nf <<= 1;
    y = malloc((size_t)rn * sizeof(*y));
    a = calloc((size_t)nf, sizeof(*a));
    b = calloc((size_t)nf, sizeof(*b));
    if (!y || !a || !b)
        goto out;
    for (long n = 0; n < rn; n++)
        mean += (dpd_rx[2 * n] + I * (double)dpd_rx[2 * n + 1]) / 2147483648.0;
    mean /= (double)rn;
    for (int k = 0; k < 63; k++) {
        double t = k - 31, w = 0.54 - 0.46 * cos(2 * M_PI * k / 62);
        double fc = 30000.0 / TX_RATE;
        h[k] = (float)(w * (t == 0 ? 2 * fc : sin(2 * M_PI * fc * t) / (M_PI * t)));
    }
    for (long n = 0; n < rn; n++) {
        double complex v = (dpd_rx[2 * n] + I * (double)dpd_rx[2 * n + 1]) / 2147483648.0 - mean;
        a[n] = (float complex)(v * cexp(I * 2 * M_PI * DPD_OFS * (double)n / TX_RATE));
    }
    *level = 0;
    for (long n = 0; n < rn; n++) {
        float complex acc = 0;
        for (int k = 0; k < 63; k++) {
            long m = n - 31 + k;
            if (m >= 0 && m < rn)
                acc += h[k] * a[m];
        }
        y[n] = acc;
        *level += crealf(acc) * crealf(acc) + cimagf(acc) * cimagf(acc);
    }
    *level = 10 * log10(*level / (double)rn + 1e-30);
    /* the delay: y against a piece of the reference from the middle */
    long t0 = dpd_n / 2;
    memset(a, 0, (size_t)nf * sizeof(*a));
    memcpy(a, y, (size_t)rn * sizeof(*a));
    for (long i = 0; i < DPD_TPL; i++)
        b[i] = dpd_u[t0 + i];
    fft(a, (int)nf);
    fft(b, (int)nf);
    for (long k = 0; k < nf; k++)
        a[k] = conjf(a[k] * conjf(b[k]));
    fft(a, (int)nf);
    long best = 0;
    for (long k = 1; k < nf; k++)
        if (cabsf(a[k]) > cabsf(a[best]))
            best = k;
    long d = best - t0;
    if (d < 0 || d + dpd_n > rn) {
        out("ERR dpd: the signal not found (delay %ld)", d);
        goto out;
    }
    /* the phase per block, unwrapped, linear in between */
    long nb = dpd_n / DPD_BLK;
    double *ph = malloc((size_t)nb * sizeof(*ph));
    if (!ph)
        goto out;
    for (long k = 0; k < nb; k++) {
        double complex s = 0;
        for (long i = k * DPD_BLK; i < (k + 1) * DPD_BLK; i++)
            s += y[i + d] * conjf(dpd_u[i]);
        ph[k] = carg(s);
        if (k > 0)
            ph[k] = ph[k - 1] + remainder(ph[k] - ph[k - 1], 2 * M_PI);
    }
    for (long i = 0; i < dpd_n; i++) {
        double pos = ((double)i - DPD_BLK / 2.0) / DPD_BLK;
        long k = (long)floor(pos);
        double f = pos - (double)k, p;
        if (k < 0)
            p = ph[0];
        else if (k >= nb - 1)
            p = ph[nb - 1];
        else
            p = ph[k] + f * (ph[k + 1] - ph[k]);
        z[i] = y[i + d] * cexpf(-I * (float)p);
    }
    free(ph);
    r = 0;
out:
    free(y);
    free(a);
    free(b);
    return r;
}

/* R(a) of DPD+PA from z against dpd_u: z = sum h_q u[n-q] + sum c_k u
 * |u|^2k + dc, r the c_k over the filter's gain, the fit's residual dB */
static double dpd_fit(const float complex *z, float complex r[3])
{
    enum { NL = 2 * DPD_TAPS + 1, NP = NL + 4 };
    double complex A[NP * (NP + 1)], c[NP], x[NP];
    double e = 0, zz = 0;

    memset(A, 0, sizeof(A));
    for (long n = DPD_EDGE; n < dpd_n - DPD_EDGE; n++) {
        double complex u = dpd_u[n];
        double a2 = creal(u) * creal(u) + cimag(u) * cimag(u);
        for (int q = 0; q < NL; q++)
            x[q] = dpd_u[n - (q - DPD_TAPS)];
        x[NL] = u * a2;
        x[NL + 1] = u * a2 * a2;
        x[NL + 2] = u * a2 * a2 * a2;
        x[NL + 3] = 1;
        for (int i = 0; i < NP; i++) {
            double complex ci = conj(x[i]);
            for (int j = i; j < NP; j++)
                A[i * (NP + 1) + j] += ci * x[j];
            A[i * (NP + 1) + NP] += ci * z[n];
        }
    }
    for (int i = 0; i < NP; i++)
        for (int j = 0; j < i; j++)
            A[i * (NP + 1) + j] = conj(A[j * (NP + 1) + i]);
    if (csolve(A, NP, c) != 0)
        return NAN;
    double complex hs = 0;
    for (int q = 0; q < NL; q++)
        hs += c[q];
    for (int k = 0; k < 3; k++)
        r[k] = (float complex)(c[NL + k] / hs);
    for (long n = DPD_EDGE; n < dpd_n - DPD_EDGE; n++) {
        double complex u = dpd_u[n], m = c[NL + 3];
        double a2 = creal(u) * creal(u) + cimag(u) * cimag(u);
        for (int q = 0; q < NL; q++)
            m += c[q] * dpd_u[n - (q - DPD_TAPS)];
        m += u * (c[NL] * a2 + c[NL + 1] * a2 * a2 + c[NL + 2] * a2 * a2 * a2);
        e += pow(cabs(z[n] - m), 2);
        zz += pow(cabs(z[n]), 2);
    }
    return 10 * log10(e / zz);
}

/* the adjacent channel power the receiver sees: 18 kHz at -25 kHz against
 * 18 kHz at 0, dB, Hann-windowed 4096-point spectra averaged. Only below:
 * above, the receiver's own IM2 (at its centre, +20 kHz) is in the way. */
static double dpd_aclr(const float complex *z)
{
    enum { NF = 4096 };
    static float complex x[NF];
    double in = 0, adj = 0;

    for (long s0 = DPD_EDGE; s0 + NF <= dpd_n - DPD_EDGE; s0 += NF / 2) {
        for (int i = 0; i < NF; i++)
            x[i] = z[s0 + i] * (0.5f - 0.5f * cosf(2 * (float)M_PI * i / NF));
        fft(x, NF);
        for (int k = 0; k < NF; k++) {
            double f = (k < NF / 2 ? k : k - NF) * (double)TX_RATE / NF;
            double p = crealf(x[k]) * crealf(x[k]) + cimagf(x[k]) * cimagf(x[k]);
            if (fabs(f) <= 9000)
                in += p;
            else if (fabs(f + 25000) <= 9000)
                adj += p;
        }
    }
    return 10 * log10(adj / in);
}

static double complex dpd_poly(const float complex g[3], double a)
{
    double a2 = a * a;
    return 1 + a2 * (g[0] + a2 * (g[1] + a2 * g[2]));
}

/* G(b) = G(b) R(a), b = a |lut(a)| the DPD's output for a, refit on 50
 * points weighted by how often the signal has that amplitude. Where the
 * DPD is at its limit (the PA saturated, its LUT flat) nothing can be
 * corrected: those points are left out, else they bend the rest (at mixer
 * -13.5 the loop got worse round by round without this). */
static void dpd_update(const struct txcor *cor, float complex g[3], const float complex r[3])
{
    double complex M[3 * 4], x[3];
    static double hist[51];
    static bool have_hist;

    if (!have_hist) {
        for (long n = 0; n < dpd_n; n++) {
            int i = (int)lround(cabsf(dpd_u[n]) * 50);
            hist[i < 1 ? 1 : i > 50 ? 50 : i] += 1;
        }
        have_hist = true;
    }
    memset(M, 0, sizeof(M));
    double bprev = -1;
    for (int i = 1; i <= 50; i++) {
        double a = i / 50.0;
        double b = cor->cal ? a * cabsf(cor->lut[(int)lround(a * MOD_LUT)]) : a;
        if (cor->cal && i > 1 && b <= bprev * (1 + 1e-4))
            break; /* the LUT at its top: saturated from here */
        bprev = b;
        double complex t = (cor->cal ? dpd_poly(g, b) : 1) * dpd_poly(r, a) - 1;
        double v[3] = { b * b, b * b * b * b, b * b * b * b * b * b };
        double w = hist[i] + 1;
        for (int j = 0; j < 3; j++) {
            for (int k = 0; k < 3; k++)
                M[j * 4 + k] += w * v[j] * v[k];
            M[j * 4 + 3] += w * v[j] * t;
        }
    }
    if (csolve(M, 3, x) == 0)
        for (int k = 0; k < 3; k++)
            g[k] = (float complex)x[k];
}

/* one point, unless it is there already */
static void dpd_add(float *mix, float *amp, int *n, int max, float m, float a)
{
    for (int i = 0; i < *n; i++)
        if (fabsf(mix[i] - m) < 0.05f && fabsf(amp[i] - a) < 0.005f)
            return;
    if (*n < max) {
        mix[*n] = m;
        amp[(*n)++] = a;
    }
}

/*
 * The entries of tx_cal.yaml with a DPD (else the usual three), and the
 * points of the TX power levels of TETRA, SSB and CARI (rf: tx_levels_lin,
 * else caltab.h's): a new unit gets an entry for each of them.
 */
static int dpd_entries(const struct cal_tables *tab, float *mix, float *amp, int max)
{
    FILE *f = fopen(TX_CAL_FILE, "r");
    char l[256];
    int n = 0;
    float m = 0, a = 0;
    bool in = false, dpd = false;

    if (f) {
        for (;;) {
            char *got = fgets(l, sizeof(l), f);
            float v;
            if (!got || sscanf(l, " - mix_gain: %f", &v) == 1) {
                if (in && dpd && n < max) {
                    mix[n] = m;
                    amp[n++] = a;
                }
                if (!got)
                    break;
                m = v;
                in = true;
                dpd = false;
            } else if (sscanf(l, " amplitude: %f", &v) == 1) {
                a = v;
            } else if (strstr(l, "dpd_re:")) {
                dpd = true;
            }
        }
        fclose(f);
    }
    if (n == 0) {
        static const float dm[3] = { -13.5f, -19.5f, -19.5f }, da[3] = { 0.5f, 0.5f, 0.8f };
        for (int i = 0; i < 3; i++)
            dpd_add(mix, amp, &n, max, dm[i], da[i]);
    }
    if (tab->txlev_lin.n) {
        for (int i = 0; i < tab->txlev_lin.n; i++)
            dpd_add(mix, amp, &n, max, crealf(tab->txlev_lin.v[i]), cimagf(tab->txlev_lin.v[i]));
    } else {
        for (int i = 0; i < CAL_TXLEV_N; i++)
            dpd_add(mix, amp, &n, max, cal_txlev_lin_def[i][0], cal_txlev_lin_def[i][1]);
    }
    return n;
}

static int cal_dpd(void)
{
    static struct cal_tables tab;
    float mix[CAL_DPD_MAX], amp[CAL_DPD_MAX];
    int ne, r = 1;
    long ntx;
    int32_t *tx = NULL;
    float complex *z = NULL;

    if (cfg.freq < 420000000 || cfg.freq > 450000000) {
        out("ERR dpd transmits: 420-450 MHz only");
        return 1;
    }
    signal(SIGALRM, dpd_alarm);
    cal_tables_load(&tab, NULL);
    if (cfg.amp > 0) {
        mix[0] = cfg.mix;
        amp[0] = cfg.amp;
        ne = 1;
    } else {
        ne = dpd_entries(&tab, mix, amp, CAL_DPD_MAX);
    }
    if (dpd_signal() != 0)
        goto end;
    ntx = DPD_LEAD + dpd_n + DPD_TAIL;
    tx = malloc((size_t)ntx * 2 * sizeof(*tx));
    dpd_rx = malloc((size_t)(ntx + TX_RATE / 2) * 2 * sizeof(*dpd_rx));
    z = malloc((size_t)dpd_n * sizeof(*z));
    if (!tx || !dpd_rx || !z)
        goto end;
    for (int e = 0; e < ne && !quit; e++) {
        struct tx_cal tc;
        struct txcor cor;
        float complex g[3] = { 0, 0, 0 }, rr[3];
        bool have = tx_cal_load(TX_CAL_FILE, mix[e], amp[e], &tc) && tc.has_dpd;
        int lna = 18, pga = 12, rounds = have ? 5 : 6, k;
        double res = NAN, lvl = 0, best = INFINITY;
        bool sat = false;
        float complex gbest[3];

        if (have)
            memcpy(g, tc.c, sizeof(g));
        else
            memset(&tc, 0, sizeof(tc));
        memcpy(gbest, g, sizeof(g));
        tc.mix_gain = mix[e];
        tc.amplitude = amp[e];
        for (k = 0; k < rounds && !quit; k++) {
            tc.has_dpd = have || k > 0;
            memcpy(tc.c, g, sizeof(g));
            txcor_init(&cor, &tc, amp[e]);
            cor.iq = cal_tx_iq(&tab, (double)cfg.freq, mix[e]);
            cor.dc = cal_tx_dc(&tab, mix[e], cor.dc);
            for (long i = 0; i < ntx; i++) {
                long j = i - DPD_LEAD;
                float complex v = txcor_apply(&cor, j >= 0 && j < dpd_n ? dpd_u[j] : 0);
                float m = cabsf(v);
                if (m > 0.999f)
                    v *= 0.999f / m;
                tx[2 * i] = (int32_t)lrintf(crealf(v) * 2147483520.0f);
                tx[2 * i + 1] = (int32_t)lrintf(cimagf(v) * 2147483520.0f);
            }
            if (dpd_trx(tx, ntx, mix[e], lna, pga) != 0)
                goto end;
            if (dpd_match(z, &lvl) != 0)
                goto end;
            /* the receiver's gain: the copy between -45 and -20 dBFS */
            if (k == 0 && (lvl > -20 || lvl < -45)) {
                int step = (int)lround((-32 - lvl) / 2) * 2;
                int np = pga + step;
                np = np < 0 ? 0 : np > 30 ? 30 : np;
                if (np == pga) {
                    out("ERR dpd: the PA's copy at %.0f dBFS, out of reach", lvl);
                    goto end;
                }
                pga = np;
                k = -1;
                continue;
            }
            res = dpd_fit(z, rr);
            if (isnan(res))
                goto end;
            /* what is left, up to where the DPD can still reach (above it
             * the PA is saturated: nothing to correct there) */
            double rg = 0, rp = 0, top = 1, bprev = -1;
            if (cor.cal)
                for (int i = 1; i <= 50; i++) {
                    double a = i / 50.0, b = a * cabsf(cor.lut[(int)lround(a * MOD_LUT)]);
                    if (i > 1 && b <= bprev * (1 + 1e-4)) {
                        top = (i - 1) / 50.0;
                        break;
                    }
                    bprev = b;
                }
            for (int i = 1; i <= 10 && i / 10.0 <= top + 1e-9; i++) {
                double complex v = dpd_poly(rr, i / 10.0);
                rg = fmax(rg, fabs(20 * log10(cabs(v))));
                rp = fmax(rp, fabs(carg(v) * 180 / M_PI));
            }
            sat = top < 0.999;
            double acl = dpd_aclr(z);
            out("CAL dpd %.1f %.2f round %d %.1f dBFS fit %.1f dB rest %.2f dB %.2f deg aclr %.1f dB",
                mix[e], amp[e], k + 1, lvl, res, rg, rp, acl);
            /* the best is the one sent with the least adjacent power (the
             * rest misleads where the PA saturates), never an update not
             * sent */
            if (acl < best) {
                best = acl;
                memcpy(gbest, g, sizeof(g));
            }
            if ((rg < 0.03 && rp < 0.1) || k == rounds - 1)
                break;
            dpd_update(&cor, g, rr);
        }
        if (quit)
            break;
        memcpy(g, gbest, sizeof(g));
        out("CAL dpd %.1f %.2f result %+.4f %+.4f %+.4f %+.4f %+.4f %+.4f%s", mix[e], amp[e],
            crealf(g[0]), cimagf(g[0]), crealf(g[1]), cimagf(g[1]), crealf(g[2]), cimagf(g[2]),
            sat ? " saturated" : "");
    }
    r = quit ? 1 : 0;
end:
    rf_off();
    free(tx);
    free(dpd_rx);
    free(z);
    free(dpd_u);
    out("CAL dpd done");
    return r;
}

/* ---- main ------------------------------------------------------------------- */

/* ---- rtc: the speed of the battery-backed clock -------------------------------- */

/*
 * The AB1805 (I2C bus 0, 0x69) and the samples of the SX1255 are both timed
 * with CLOCK_MONOTONIC_RAW, the crystal of the processor cancels. The SX1255
 * is right after its frequency correction (CAL 3, -x). The clock gives its time
 * over I2C in hundredths, but those do not tick evenly, so only the moments
 * are used when the second changes.
 *
 * The chip does not change its registers while they are read: reading all the
 * time makes the change late, by 0.5 ms or more, even a few reads before it do.
 * So there is one read in each second, at most 0.15 ms before or after the expected
 * moment (more in the beginning), and it says: it has changed already, or not yet. The line between the
 * two kinds is the speed (measured: 0.05 ms sharp, 5 of 240 on the wrong side).
 *
 * The chip corrects its crystal in steps of 1.907 ppm: XTCAL (0x1d, bits 7 and
 * 6, -122.07 ppm each) and OFFSETX (0x14, steps, doubled by bit 7). The driver
 * sets both from a crystal frequency in mHz, in the device tree or written to
 * RTC_XT, and rounds towards 0.
 *
 * A watch crystal is slower when it is warm, by 4 ppm 11 degrees above its best
 * temperature: measure with the radio at the temperature it has when it is off.
 *
 * While the radio is on the crystal of the processor keeps the time, nothing
 * corrects it (-39 ppm on one radio, 3.4 s a day). The samples give its error on
 * the way: "CAL rtc cpu PPM", negative when it is slow.
 *
 * Out: "CAL rtc N PPM" while it measures, "CAL rtc temp C" (the charger's die), then "CAL rtc result PPM UNC XT": how
 * fast the clock is now and what to write to RTC_XT.
 */
#define RTC_BUS "/dev/i2c-0"
#define RTC_ADDR 0x69
#define RTC_S 100
#define RTC_STEP 1.907349
#define RTC_XTCAL 122.07
#define RTC_XT_NOM 32768000.0
static struct { double t[4 * RTC_S], v[4 * RTC_S]; int n; } rtc_sx;
static struct { double t[2 * RTC_S], s[2 * RTC_S]; bool after[2 * RTC_S]; int n; } rtc_ck;
static pthread_mutex_t rtc_lock = PTHREAD_MUTEX_INITIALIZER;

static double rtc_raw(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC_RAW, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

static int rtc_read(int fd, uint8_t reg, uint8_t *b, int n)
{
    struct i2c_msg m[2] = { { RTC_ADDR, 0, 1, &reg }, { RTC_ADDR, I2C_M_RD, (uint16_t)n, b } };
    struct i2c_rdwr_ioctl_data d = { m, 2 };

    return ioctl(fd, I2C_RDWR, &d) == 2 ? 0 : -1;
}

/* the straight line through v over t: the slope and its uncertainty */
static double rtc_line(const double *t, const double *v, int n, double *unc)
{
    double mt = 0, mv = 0, tt = 0, tv = 0, e = 0;

    for (int i = 0; i < n; i++) {
        mt += t[i] / n;
        mv += v[i] / n;
    }
    for (int i = 0; i < n; i++) {
        tt += (t[i] - mt) * (t[i] - mt);
        tv += (t[i] - mt) * (v[i] - mv);
    }
    const double g = tv / tt;
    for (int i = 0; i < n; i++) {
        const double d = v[i] - mv - g * (t[i] - mt);
        e += d * d;
    }
    *unc = sqrt(e / (n - 2) / tt);
    return g;
}

/* a line of slope g (seconds of CLOCK_MONOTONIC_RAW in one of the RTC): how far
 * the reads on its wrong side are from it, in seconds, with the best offset */
static double rtc_breaks(double g)
{
    double a = -0.01, b = 0.01, best = 0; /* the first moment is near 0 */

    for (int k = 0; k < 40; k++) {
        const double m[2] = { a + (b - a) / 3, b - (b - a) / 3 };
        double e[2] = { 0, 0 };
        for (int q = 0; q < 2; q++)
            for (int i = 0; i < rtc_ck.n; i++) {
                const double d = rtc_ck.t[i] - m[q] - g * rtc_ck.s[i];
                e[q] += rtc_ck.after[i] ? fmax(0, -d) : fmax(0, d);
            }
        if (e[0] < e[1])
            b = m[1];
        else
            a = m[0];
        best = fmin(e[0], e[1]);
    }
    return best;
}

/* the slope, and half the width of what fits nearly as well */
static double rtc_fit(double *unc)
{
    double a = 1 - 400e-6, b = 1 + 400e-6, lo, hi;

    for (int k = 0; k < 50; k++) {
        const double m1 = a + (b - a) / 3, m2 = b - (b - a) / 3;
        if (rtc_breaks(m1) < rtc_breaks(m2))
            b = m2;
        else
            a = m1;
    }
    const double g = (a + b) / 2, limit = rtc_breaks(g) + 0.05e-3;
    for (a = g - 400e-6, b = g; b - a > 1e-9;)
        if (rtc_breaks((a + b) / 2) > limit)
            a = (a + b) / 2;
        else
            b = (a + b) / 2;
    lo = b;
    for (a = g, b = g + 400e-6; b - a > 1e-9;)
        if (rtc_breaks((a + b) / 2) > limit)
            b = (a + b) / 2;
        else
            a = (a + b) / 2;
    hi = a;
    *unc = (hi - lo) / 2;
    return (hi + lo) / 2;
}

/* the samples of the SX1255, about twice in a second */
static void *rtc_samples(void *arg)
{
    static int32_t b[2 * 4096];
    snd_pcm_t *c = arg;
    snd_pcm_status_t *st;
    uint64_t n = 0;
    double next = 0, t0 = 0, n0 = 0;

    snd_pcm_status_alloca(&st);
    while (!quit) {
        const snd_pcm_sframes_t k = snd_pcm_readi(c, b, 4096);
        struct timespec h;
        if (k < 0) { /* samples are lost: no result is better than a wrong one */
            pthread_mutex_lock(&rtc_lock);
            rtc_sx.n = -1;
            pthread_mutex_unlock(&rtc_lock);
            return NULL;
        }
        n += (uint64_t)k;
        if (snd_pcm_status(c, st) < 0)
            continue;
        snd_pcm_status_get_htstamp(st, &h);
        const double t = (double)h.tv_sec + h.tv_nsec * 1e-9, v = (double)(n + snd_pcm_status_get_avail(st)) / TX_RATE;
        if (t < next)
            continue;
        if (next == 0) { /* the start settles */
            next = t + 1;
            continue;
        }
        if (t0 == 0) {
            t0 = t;
            n0 = v;
        }
        next = t + 0.5;
        pthread_mutex_lock(&rtc_lock);
        if (rtc_sx.n < 4 * RTC_S) {
            rtc_sx.t[rtc_sx.n] = t - t0;
            rtc_sx.v[rtc_sx.n++] = v - n0;
        }
        pthread_mutex_unlock(&rtc_lock);
    }
    return NULL;
}

static int cal_rtc(void)
{
    const int fd = open(RTC_BUS, O_RDWR | O_CLOEXEC);
    const struct sched_param sp = { .sched_priority = 40 };
    snd_pcm_t *c;
    snd_pcm_sw_params_t *sw;
    pthread_t th;
    uint8_t b[2], x14, x1d;
    double t0, aim = 0, uc = 0, us = 0, ppm = 0, cpu = 0;
    bool ok = true;

    if (fd < 0 || rtc_read(fd, 0x14, &x14, 1) != 0 || rtc_read(fd, 0x1d, &x1d, 1) != 0) {
        out("ERR RTC");
        return 1;
    }
    par.rate = TX_RATE;
    par.ppm = 0;
    pthread_mutex_lock(&sx_lock);
    sx_rx_config();
    pthread_mutex_unlock(&sx_lock);
    c = rf_pcm(RF_CAPTURE, SND_PCM_STREAM_CAPTURE, 4096, 65536, 1);
    if (!c) {
        out("ERR capture");
        return 1;
    }
    snd_pcm_sw_params_alloca(&sw);
    if (snd_pcm_sw_params_current(c, sw) < 0 || snd_pcm_sw_params_set_tstamp_mode(c, sw, SND_PCM_TSTAMP_ENABLE) < 0 ||
        snd_pcm_sw_params_set_tstamp_type(c, sw, SND_PCM_TSTAMP_TYPE_MONOTONIC_RAW) < 0 || snd_pcm_sw_params(c, sw) < 0 ||
        pthread_create(&th, NULL, rtc_samples, c) != 0) {
        out("ERR capture");
        snd_pcm_close(c);
        return 1;
    }
    sched_setscheduler(0, SCHED_FIFO, &sp); /* this thread, it sleeps nearly always */
    const double begin = rtc_raw();
    double said = begin;
    unsigned dice = 1;
    /* about when it changes, to begin with */
    int first = -1, v = -1;
    while (!quit && ok && v == first && rtc_raw() - begin < 3) {
        ok = rtc_read(fd, 0x01, b, 1) == 0;
        v = (b[0] >> 4 & 7) * 10 + (b[0] & 15);
        if (first < 0)
            first = v;
        usleep(200);
    }
    ok = ok && v != first;
    t0 = rtc_raw();
    for (int i = 1; !quit && ok && i <= RTC_S; i++) {
        /* wide first, the first moment was found with many reads and is late */
        const double wide = 0.15 + 0.85 * exp(-i / 5.0);
        const double at = t0 + i + aim + ((dice = dice * 1103515245u + 12345) / 65536 % 1001 / 500.0 - 1) * wide * 1e-3;
        while (!quit && rtc_raw() < at - 0.02)
            usleep(10000);
        while (rtc_raw() < at - 0.0003)
            usleep(50);
        while (rtc_raw() < at)
            ;
        const double a = rtc_raw();
        ok = rtc_read(fd, 0x01, b, 1) == 0;
        const bool after = (b[0] >> 4 & 7) * 10 + (b[0] & 15) == (v + i) % 60;
        if (a - at < 0.003) { /* else this program was late, and it says nothing */
            rtc_ck.t[rtc_ck.n] = (a + rtc_raw()) / 2 - t0;
            rtc_ck.after[rtc_ck.n] = after;
            rtc_ck.s[rtc_ck.n++] = i;
            aim += (after ? -0.3 : 0.3) * wide * 1e-3; /* towards the moment, and after it */
        }
        if (rtc_raw() - said < 10 || rtc_ck.n < 20)
            continue;
        said = rtc_raw();
        pthread_mutex_lock(&rtc_lock);
        ok = ok && rtc_sx.n >= 0;
        if (ok && rtc_sx.n > 8) {
            const double gc = 1 / rtc_fit(&uc), gs = rtc_line(rtc_sx.t, rtc_sx.v, rtc_sx.n, &us);
            /* a correction of -0.1 ppm: the crystal is 0.1 ppm high */
            ppm = (gc / gs * (1 - cfg.ppm * 1e-6) - 1) * 1e6;
            cpu = ((1 - cfg.ppm * 1e-6) / gs - 1) * 1e6;
        }
        pthread_mutex_unlock(&rtc_lock);
        out("CAL rtc %d %+.2f (%.2f %.2f) %d", (int)(said - begin), ppm, uc * 1e6, us * 1e6, rtc_ck.n);
    }
    const bool full = !quit && ok && rtc_ck.n > RTC_S / 2;
    quit = 1;
    pthread_join(th, NULL);
    snd_pcm_close(c);
    close(fd);
    if (!full) {
        out("CAL rtc none");
        return 1;
    }
    const int off = (int8_t)(uint8_t)(x14 << 1) / 2 * (x14 & 0x80 ? 2 : 1);
    const double have = RTC_STEP * off - RTC_XTCAL * (x1d >> 6), want = have - ppm;
    /* the nearest step, from its middle: the driver cuts the rest off */
    const int coarse = want < -RTC_XTCAL ? 1 : 0;
    const int step = (int)lround((want + RTC_XTCAL * coarse) / RTC_STEP);
    const double mid = RTC_STEP * (step + (step > 0 ? 0.5 : step < 0 ? -0.5 : 0)) - RTC_XTCAL * coarse;
    out("CAL rtc temp %.1f", charger("DieTemperature"));
    out("CAL rtc cpu %+.2f", cpu);
    out("CAL rtc set now %+.1f ppm, wanted %+.1f", have, want);
    out("CAL rtc result %+.2f %.2f %.0f", ppm, hypot(uc, 2 * us) * 1e6, RTC_XT_NOM * (1 - mid * 1e-6));
    return 0;
}

static void on_signal(int s)
{
    (void)s;
    quit = 1;
}

static void usage(const char *p)
{
    fprintf(stderr,
            "usage: %s lo|rxdc|iq|freq|rtc [-x PPM] [-l LNA] [-p PGA] [-M MIX] [-d DAC] [-o DC]\n"
            "  lo    the LO leakage correction for each mixer gain -37.5..-7.5 dB, through\n"
            "        the chip's loopback, the board PA off (about 20 s)\n"
            "  rxdc  the receiver's DC offset, 10 points 360-510 MHz (about 14 s)\n"
            "  iq    the IQ imbalance of RX (360-510 MHz, then over the PGA gain) and TX\n"
            "        (420-450 MHz, then over the mixer gain), through the chip's loopback,\n"
            "        the board PA off (about 90 s)\n"
            "  freq  the frequency correction on air: GNSS, DVB-T/T2 (about 20 s)\n"
            "  rtc   the speed of the battery-backed clock against the crystal of the\n"
            "        SX1255, -x its frequency correction (100 s)\n"
            "  txresp  the transmitter's response over the band through the loopback, and\n"
            "        with the compensation of txcomp.h (linht-cari UL), about 30 s\n"
            "  dpd   the PA's predistortion, the board PA ON: a dummy load on the antenna!\n"
            "        each DPD entry of tx_cal.yaml and each point of the TX power levels\n"
            "        (rf: tx_levels_lin), or -M MIX -a AMP alone, at -f HZ\n"
            "        (433500000, 420-450 MHz only), about 15 s an entry\n"
            "  -x  frequency correction, ppm (freq: 0 for the raw error, else a detuning\n"
            "      to test with)\n"
            "  -l -p  LNA and PGA gain, dB (20, 24), -M -d mixer and DAC gain, -o the TX\n"
            "      DC correction (0.04+0.03j)\n"
            "stdout: CAL ... lines, the last CAL ... done (lo, rxdc, iq), result or none (freq, rtc)\n",
            p);
}

int main(int argc, char **argv)
{
    int c, r;

    if (argc < 2 || (strcmp(argv[1], "lo") && strcmp(argv[1], "rxdc") && strcmp(argv[1], "iq") &&
                     strcmp(argv[1], "freq") && strcmp(argv[1], "dpd") && strcmp(argv[1], "rtc") &&
                     strcmp(argv[1], "txresp"))) {
        usage(argv[0]);
        return argc > 1 && !strcmp(argv[1], "-h") ? 0 : 1;
    }
    const char *what = argv[1];
    optind = 2;
    while ((c = getopt(argc, argv, "x:l:p:M:d:o:a:f:h")) != -1) {
        switch (c) {
        case 'x': cfg.ppm = (float)atof(optarg); break;
        case 'l': cfg.lna = atoi(optarg); break;
        case 'p': cfg.pga = atoi(optarg); break;
        case 'M': cfg.mix = (float)atof(optarg); break;
        case 'd': cfg.dac = atoi(optarg); break;
        case 'a': cfg.amp = (float)atof(optarg); break;
        case 'f': cfg.freq = strtoull(optarg, NULL, 10); break;
        case 'o': {
            float re = 0, im = 0;
            if (sscanf(optarg, "%f%fj", &re, &im) >= 1)
                cfg.dc = re + im * I;
            break;
        }
        default: usage(argv[0]); return c == 'h' ? 0 : 1;
        }
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);

    par.ppm = cfg.ppm;
    par.lna = cfg.lna / 6 * 6;
    if (sx1255_init(SPI_DEV, GPIO_CHIP, SX_RST_PIN) != 0) {
        out("ERR SX1255");
        return 1;
    }
    linht_ctrl_pa_enable_set(false); /* nothing to the antenna */
    linht_ctrl_tx_rx_switch_set(false);
    if (linht_ctrl_atten_init() == 0) {
        linht_ctrl_atten_set(1, 0);
        linht_ctrl_atten_set(2, 0);
    }
    r = !strcmp(what, "lo")     ? cal_lo()
        : !strcmp(what, "rxdc") ? cal_rx_dc()
        : !strcmp(what, "iq")   ? cal_iqbal()
        : !strcmp(what, "dpd")  ? cal_dpd()
        : !strcmp(what, "txresp") ? cal_txresp()
        : !strcmp(what, "rtc")  ? cal_rtc()
                                : cal_freq();
    rf_off();
    sx1255_enable_rx(false);
    sx1255_cleanup();
    linht_ctrl_atten_cleanup();
    return r;
}
