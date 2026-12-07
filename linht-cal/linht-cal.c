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
 *   linht-cal iq    [options]  CAL 5: the IQ imbalance through the chip's own
 *                              loopback, the board PA off: "CAL iq rx|tx MHZ
 *                              RE IM DB0 DB1" (about 30 s)
 *   linht-cal freq  [options]  CAL 3: the frequency correction against a
 *                              reference on air: "CAL freq ..." (about 20 s)
 *
 * Options: -x PPM (freq: 0 for the raw error, else a detuning to test the
 * range with), -l LNA, -p PGA, -M MIX, -d DAC, -o DC (the TX DC correction,
 * iq only). Nothing here goes to the antenna: iq uses the chip's loopback
 * with the board PA off (the user allowed that outside 420-450 MHz too).
 * The measurements moved here from linht-cari (2026-12-07), unchanged.
 */
#include <alsa/asoundlib.h>
#include <complex.h>
#include <errno.h>
#include <fcntl.h>
#include <liblinht-ctrl.h>
#include <linux/pps.h>
#include <math.h>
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
#include <sys/ioctl.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#define SPI_DEV "/dev/spidev0.0"
#define GPIO_CHIP "/dev/gpiochip0"
#define SX_RST_PIN 22
#define RF_CAPTURE "hw:SX1255"
#define RF_PLAYBACK "hw:SX1255,1"
#define TX_RATE 125000

static struct {
    float ppm, mix;
    int lna, pga, dac;
    float complex dc;
} cfg = { .mix = -13.5f, .lna = 20, .pga = 24 };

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
    par.lna = cfg.lna / 6 * 6;
    par.ppm = cfg.ppm; /* -x: 0 for the error itself, else a detuning to test with */
    pthread_mutex_lock(&sx_lock);
    sx_rx_config();
    pthread_mutex_unlock(&sx_lock);
    c = rf_pcm(RF_CAPTURE, SND_PCM_STREAM_CAPTURE, 4096, 65536, 1);
    if (!c) {
        out("ERR capture");
        return 1;
    }
    for (int ch = 21; ch <= 25 && !quit; ch++) { /* 26 (514 MHz) is beyond the receiver */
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

static int cal_iq(void)
{
    static float complex X[IQ_N];
    pthread_t t;
    snd_pcm_t *pb, *c;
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
    }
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

/* ---- main ------------------------------------------------------------------- */

static void on_signal(int s)
{
    (void)s;
    quit = 1;
}

static void usage(const char *p)
{
    fprintf(stderr,
            "usage: %s rxdc|iq|freq [-x PPM] [-l LNA] [-p PGA] [-M MIX] [-d DAC] [-o DC]\n"
            "  rxdc  the receiver's DC offset, 10 points 360-510 MHz (about 14 s)\n"
            "  iq    the IQ imbalance of RX (360-510 MHz) and TX (420-450 MHz), through\n"
            "        the chip's loopback, the board PA off (about 30 s)\n"
            "  freq  the frequency correction on air: GNSS, DVB-T/T2 (about 20 s)\n"
            "  -x  frequency correction, ppm (freq: 0 for the raw error, else a detuning\n"
            "      to test with)\n"
            "  -l -p  LNA and PGA gain, dB (20, 24), -M -d mixer and DAC gain, -o the TX\n"
            "      DC correction (0.04+0.03j)\n"
            "stdout: CAL ... lines, the last CAL ... done (rxdc, iq), result or none (freq)\n",
            p);
}

int main(int argc, char **argv)
{
    int c, r;

    if (argc < 2 || (strcmp(argv[1], "rxdc") && strcmp(argv[1], "iq") && strcmp(argv[1], "freq"))) {
        usage(argv[0]);
        return argc > 1 && !strcmp(argv[1], "-h") ? 0 : 1;
    }
    const char *what = argv[1];
    optind = 2;
    while ((c = getopt(argc, argv, "x:l:p:M:d:o:h")) != -1) {
        switch (c) {
        case 'x': cfg.ppm = (float)atof(optarg); break;
        case 'l': cfg.lna = atoi(optarg); break;
        case 'p': cfg.pga = atoi(optarg); break;
        case 'M': cfg.mix = (float)atof(optarg); break;
        case 'd': cfg.dac = atoi(optarg); break;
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
    r = !strcmp(what, "rxdc") ? cal_rx_dc() : !strcmp(what, "iq") ? cal_iq() : cal_freq();
    rf_off();
    sx1255_enable_rx(false);
    sx1255_cleanup();
    linht_ctrl_atten_cleanup();
    return r;
}
