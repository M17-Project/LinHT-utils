/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-cari: the LinHT as a CARI 2.1 slave (Common Amateur Radio Interface,
 * https://github.com/M17-Project/CARI, docs/commands.md). Run by linht-menu
 * (REMOTE) like the radio modes: it owns the SX1255 and hw:SX1255, status
 * lines go to stdout, "quit" on stdin ends it.
 *
 * One subdevice, 0x00: the SX1255, half duplex.
 *   Modulation mode I/Q only (demodulation and modulation are the master's).
 *   Receive 356-512 MHz at 125, 250 or 500 kS/s, transmit 420-450 MHz at
 *   125 kS/s only (a start at another rate is refused with status 8).
 *   Signal formats CF32, CS16, CS8. LNA gain 0-48 dB in 6 dB steps (rounded),
 *   the PGA as given with -p. Frequency correction (ppm). DC offset
 *   correction (0x09, on by default): on receive the SX1255's own offset,
 *   from the table of -R (CAL in linht-menu, see -K), interpolated for the
 *   frequency, then a DC tracker with a 1 s time constant for what is left
 *   (a notch of about +-0.16 Hz: a carrier in the middle survives), on
 *   transmit the LO leakage correction of tx_cal.yaml.
 *   The offset (measured 2026-12-06): the same at any LNA gain and sample
 *   rate, I from -0.3e-4 to +2.4e-4 of full scale over 360-510 MHz, Q about
 *   +1.5e-4, steady to +-0.1e-4. Without a table: the tracker alone, its DC
 *   bin about 45 dB down after the first seconds.
 * IQ imbalance (tables -I for RX, -X for TX, from -Q, interpolated for the
 *   frequency): DL z - w conj(z) after the DC correction, UL x - v conj(x)
 *   before the TX correction.
 * -Q measures w and v through the chip's own loopback (board PA off, nothing
 *   goes out, the user allowed it outside 420-450 MHz for this): a 10 kHz
 *   tone, the receiver 20 kHz above the transmitter. w at 10 frequencies
 *   360-510 MHz from the tone and its exact mirror in the receiver, v at 4
 *   frequencies 420-450 MHz by moving it until the transmitter's image (2 LO -
 *   tone, near -30 kHz) is at its smallest (the image power is a paraboloid
 *   in v, a few points find its bottom). "CAL iq rx MHZ RE IM DB0 DB1" and
 *   "CAL iq tx MHZ RE IM DB0 DB1" (image rejection before and after), then
 *   exits. 2026-12-06 at 433.5 MHz: RX 42.6 dB, TX 55.0 dB before, both
 *   beyond 85 dB after (the limit of the measurement).
 * -K measures the table: attenuators at their maximum, LNA 0 dB, the mean
 *   I/Q over 1.2 s at 10 frequencies (about 14 s), "CAL rxdc MHZ I Q" lines,
 *   then exits. Neither the attenuators nor the LNA move the offset (checked:
 *   within +-0.1e-4), it drifts by about that over minutes: the tracker
 *   above takes that.
 *   While the transmitter is keyed the DL stream sends nothing (with -T it
 *   sends the loopback: the transmitter 20 kHz below the middle).
 * Receive response: the SX1255's decimation droops like sinc(k f/fs)^N, about
 *   -4 dB at 0.2 fs, -9 dB at 0.3 fs and -16 to -18 dB at 0.4 fs, the same
 *   shape at all three rates (measured 2026-12-06: the median of the noise
 *   spectrum over 41 frequencies 360-510 MHz, the model fits it to 0.1 dB
 *   rms, measured and model differ by up to 0.5 dB at 0.47 fs, where the
 *   noise aliased from outside adds to the measurement). DL is corrected with
 *   the inverse of the model, a symmetric 63 tap FIR per rate (weighted least
 *   squares with a zero at fs/2): -0.3 to +0.1 dB up to 0.47 fs (94 % of the
 *   stream), -3.6 dB at 0.48 fs, -13.6 dB at 0.49 fs, a null at fs/2. It boosts
 *   the edge by 22 to 24 dB, the aliases near +-0.5 fs with it, and a strong
 *   signal there can clip in CS16 and CS8. -F streams the response as it is.
 * Transmit: the UL samples (|x| <= 1 the set output power, limited to 1)
 *   through the LO and gain (DPD) correction of tx_cal.yaml, the entry TETRA
 *   and SSB use (mixer -19.5 dB, amplitude 0.8). Without it: the mixer and DC
 *   of -M and -o, a third of full scale. The transmitter keys after 20 ms of
 *   samples, the last 2 ms are held back for the ramp down at an underrun or
 *   the end marker. Board PA first off, last on, a watchdog, and at most
 *   TX_MAX_S seconds per transmission (then it ends as with action 0x04).
 * Supervision: 0x00 the SoC temperature, 0x01 the battery voltage, 0x02 the
 *   current the battery supplies (from linht-chargerd, negative while
 *   charging).
 * Registers 0x00 (0x21, a write resets the device) and 0x01 (1) only.
 *
 * Status lines on stdout for linht-menu: "L<n> text", n 0..6, "TX 1" /
 * "TX 0" when the transmitter keys and unkeys, "STAT" once a second.
 */
#include <alsa/asoundlib.h>
#include <complex.h>
#include <errno.h>
#include <arpa/inet.h>
#include <getopt.h>
#include <ifaddrs.h>
#include <liblinht-ctrl.h>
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
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>
#include <zmq.h>

#include "../linht-tetra/mod.h"

#define SPI_DEV "/dev/spidev0.0"
#define GPIO_CHIP "/dev/gpiochip0"
#define SX_RST_PIN 22
#define RF_CAPTURE "hw:SX1255"
#define RF_PLAYBACK "hw:SX1255,1"
#define TX_CAL "/var/lib/linht/factory/tx_cal.yaml"
#define CTRL_PORT 17017

#define F_MIN 356000000ull
#define F_MAX 511999969ull
#define F_MIN_TX 420000000ull
#define F_MAX_TX 450000000ull
#define TX_RATE 125000
#define TX_MAX_S 600
#define TX_MIX -19.5f
#define TX_AMP 0.8f
#define TX_AMP_NOCAL 0.33f
#define TX_KEY_MS 20  /* samples before the transmitter keys */
#define TX_HOLD_MS 2  /* held back for the ramp down */
#define TX_FIFO_MS 100

#define RX_COMP_N 63

#define CARI_VERSION 0x21
#define IDENT "LinHT (M17 Project), SX1255, CARI 2.1 slave: 1 subdevice, I/Q, " \
              "RX 356-512 MHz, TX 420-450 MHz"

enum { ST_OK = 0, ST_MALFORMED = 1, ST_UNSUP = 2, ST_BIND = 3, ST_RANGE = 5,
       ST_ADDR = 6, ST_RO = 7, ST_STATE = 8 };
enum { F_CF32 = 0x40, F_CS16 = 0x41, F_CS8 = 0x44 };
enum { TX_IDLE = 0, TX_ON = 1, TX_TRIPPED = 2 };

/* ---- settings and state ------------------------------------------------- */

/* a correction per frequency, MHZ:RE:IM,... ascending, linear in between */
struct ftab {
    int n;
    float f[16];
    float complex v[16];
};

static struct {
    float ppm, mix;
    int lna, pga, dac;
    float att0, att1;
    float complex dc;
    const char *cal;
    int port;
    bool loop;   /* test: the board PA off, the chip's driver into its receiver */
    bool daemon; /* stdin not read (started by hand or by a unit) */
    bool flat_off; /* DL without the receive response correction */
    struct ftab rxdc, rxiq, txiq; /* -R, -I, -X */
} cfg = { .mix = -13.5f, .lna = 20, .pga = 24, .cal = TX_CAL, .port = CTRL_PORT };

/* the subdevice's parameters, written by the main thread only */
static struct {
    uint64_t rx_freq, tx_freq;
    int lna;
    int rate;
    float ppm;
    bool dc;
    uint8_t fmt;
} par;

static pthread_mutex_t sx_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;
static void *zctx, *ctrl, *dl, *ul, *sp;
static int dl_port, ul_port, sp_port, sp_period;
static uint8_t sp_q[3];
static int sp_n;
static pthread_t rx_t, tx_t, wd_t;
static bool rx_alive, tx_alive;
static atomic_bool rx_run, tx_abort, tx_done, rx_pause, keyed, tx_eot;
static atomic_int tx_state;
static atomic_long beat_main, beat_tx, tx_since;
static volatile sig_atomic_t quit;
static char master[64] = "-";
static long master_at;
static bool reset_pending;

static long now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec;
}

static long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...)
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

static int bps(uint8_t fmt)
{
    return fmt == F_CF32 ? 8 : fmt == F_CS16 ? 4 : 2;
}

/* ---- the SX1255 ----------------------------------------------------------- */

static sx1255_rate_t sx_rate(int rate)
{
    return rate == 500000 ? SX1255_RATE_500K : rate == 250000 ? SX1255_RATE_250K
                                                              : SX1255_RATE_125K;
}

static uint32_t corr(uint64_t f)
{
    return (uint32_t)llround((double)f * (1.0 + par.ppm * 1e-6));
}

/* receive from a reset (a rate change alone leaves the decimation half set
 * up), the transmitter off. sx_lock held. */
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

/* key the transmitter at TX_RATE, sx_lock held */
static int rf_on(uint64_t f, float mix)
{
    sx1255_enable_rx(false);
    sx1255_reset(); /* without the reset all but the first transmission are noise */
    sx1255_set_rate(SX1255_RATE_125K);
    sx1255_set_rx_freq(corr(par.rx_freq));
    sx1255_set_tx_freq(corr(f));
    sx1255_set_dac_gain((int8_t)cfg.dac);
    sx1255_set_mixer_gain(mix);
    sx1255_enable_tx(true);
    if (sx1255_wait_pll_lock(true, false, 200000) != 0) {
        sx1255_enable_tx(false);
        return -1;
    }
    sx1255_enable_tx_pa(true);
    if (cfg.loop) { /* the chip's driver into its own receiver, the board PA off */
        sx1255_set_rx_freq(corr(f + 20000));
        sx1255_enable_rx(true);
        sx1255_enable_rf_loopback(true);
        return 0;
    }
    linht_ctrl_tx_rx_switch_set(true);
    linht_ctrl_pa_enable_set(true); /* board PA last */
    linht_ctrl_red_led_set(true);
    return 0;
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

/* ---- receive (DL) --------------------------------------------------------- */

/* the inverse of the SX1255 receive response per rate, symmetric (see the
 * comment at the top) */
static const float rx_comp[3][RX_COMP_N] = {
    /* 125 kS/s: sinc(0.976 f/fs)^6.78 */
    { 0.00851359f, -0.01419440f, 0.02110141f, -0.02931229f, 0.03887389f, -0.04982270f, 0.06215807f,
      -0.07586297f, 0.09087749f, -0.10711985f, 0.12446000f, -0.14274058f, 0.16174999f, -0.18124213f,
      0.20090741f, -0.22038867f, 0.23924596f, -0.25696227f, 0.27289164f, -0.28623752f, 0.29595494f,
      -0.30065010f, 0.29834306f, -0.28611133f, 0.25936242f, -0.21049315f, 0.12607969f, 0.01911502f,
      -0.27584040f, 0.75193942f, -1.67319784f, 3.28312969f, -1.67319784f, 0.75193942f, -0.27584040f,
      0.01911502f, 0.12607969f, -0.21049315f, 0.25936242f, -0.28611133f, 0.29834306f, -0.30065010f,
      0.29595494f, -0.28623752f, 0.27289164f, -0.25696227f, 0.23924596f, -0.22038867f, 0.20090741f,
      -0.18124213f, 0.16174999f, -0.14274058f, 0.12446000f, -0.10711985f, 0.09087749f, -0.07586297f,
      0.06215807f, -0.04982270f, 0.03887389f, -0.02931229f, 0.02110141f, -0.01419440f, 0.00851359f },
    /* 250 kS/s: sinc(0.966 f/fs)^7.13 */
    { 0.00924847f, -0.01540817f, 0.02289616f, -0.03179623f, 0.04215860f, -0.05402222f, 0.06738561f,
      -0.08222938f, 0.09848746f, -0.11606985f, 0.13483393f, -0.15460710f, 0.17515748f, -0.19621526f,
      0.21744093f, -0.23844246f, 0.25873660f, -0.27775472f, 0.29478574f, -0.30895166f, 0.31909991f,
      -0.32369236f, 0.32054475f, -0.30643621f, 0.27631601f, -0.22185001f, 0.12839753f, 0.03136099f,
      -0.31173367f, 0.82593603f, -1.80214513f, 3.44357799f, -1.80214513f, 0.82593603f, -0.31173367f,
      0.03136099f, 0.12839753f, -0.22185001f, 0.27631601f, -0.30643621f, 0.32054475f, -0.32369236f,
      0.31909991f, -0.30895166f, 0.29478574f, -0.27775472f, 0.25873660f, -0.23844246f, 0.21744093f,
      -0.19621526f, 0.17515748f, -0.15460710f, 0.13483393f, -0.11606985f, 0.09848746f, -0.08222938f,
      0.06738561f, -0.05402222f, 0.04215860f, -0.03179623f, 0.02289616f, -0.01540817f, 0.00924847f },
    /* 500 kS/s: sinc(0.722 f/fs)^14.44 */
    { 0.01182908f, -0.01968443f, 0.02923126f, -0.04057564f, 0.05378060f, -0.06889464f, 0.08591441f,
      -0.10481354f, 0.12550566f, -0.14787355f, 0.17173225f, -0.19685795f, 0.22295023f, -0.24965920f,
      0.27654437f, -0.30309614f, 0.32868546f, -0.35257018f, 0.37382016f, -0.39128343f, 0.40344415f,
      -0.40827400f, 0.40288803f, -0.38302769f, 0.34201859f, -0.26887247f, 0.14439188f, 0.06685138f,
      -0.43372107f, 1.09295279f, -2.28695291f, 4.05548171f, -2.28695291f, 1.09295279f, -0.43372107f,
      0.06685138f, 0.14439188f, -0.26887247f, 0.34201859f, -0.38302769f, 0.40288803f, -0.40827400f,
      0.40344415f, -0.39128343f, 0.37382016f, -0.35257018f, 0.32868546f, -0.30309614f, 0.27654437f,
      -0.24965920f, 0.22295023f, -0.19685795f, 0.17173225f, -0.14787355f, 0.12550566f, -0.10481354f,
      0.08591441f, -0.06889464f, 0.05378060f, -0.04057564f, 0.02923126f, -0.01968443f, 0.01182908f },
};/* the value of a table for f, linear between its points, the end values
 * beyond them, 0 for an empty table */
static float complex tab_at(const struct ftab *t, uint64_t f)
{
    float m = (float)(f / 1e6);

    if (t->n == 0)
        return 0;
    if (t->n == 1 || m <= t->f[0])
        return t->v[0];
    for (int i = 0; i < t->n - 1; i++)
        if (m <= t->f[i + 1]) {
            float a = (m - t->f[i]) / (t->f[i + 1] - t->f[i]);
            return t->v[i] + a * (t->v[i + 1] - t->v[i]);
        }
    return t->v[t->n - 1];
}

static void *radio_rx(void *arg)
{
    snd_pcm_uframes_t per = (snd_pcm_uframes_t)(1024 * (par.rate / 125000));
    snd_pcm_t *p = rf_pcm(RF_CAPTURE, SND_PCM_STREAM_CAPTURE, per, per * 16, 1);
    uint8_t fmt = par.fmt;
    int32_t *raw = malloc(per * 8);
    uint8_t *buf = malloc(per * 8);
    bool running = false;
    const float *h = rx_comp[par.rate == 500000 ? 2 : par.rate == 250000 ? 1 : 0];
    float complex hist[2 * RX_COMP_N] = { 0 }; /* doubled: a window without wrapping */
    int hn = 0;
    float complex dc = 0;
    const float dc_a = 1.0f / (1.0f * (float)par.rate); /* 1 s */
    uint64_t dc_f = 0;
    float complex dc0 = 0, iqw = 0;
    uint64_t iq_f = 0;

    (void)arg;
    if (!p || !raw || !buf) {
        out("L3 DL: no capture device");
        goto end;
    }
    while (atomic_load(&rx_run)) {
        if (atomic_load(&rx_pause)) { /* the transmitter has the chip */
            if (running) {
                snd_pcm_drop(p);
                running = false;
            }
            usleep(5000);
            continue;
        }
        if (!running) {
            snd_pcm_prepare(p);
            snd_pcm_start(p);
            running = true;
        }
        int w = snd_pcm_wait(p, 200);
        if (w <= 0) {
            if (w < 0) {
                snd_pcm_recover(p, w, 1);
                running = false;
            }
            continue;
        }
        snd_pcm_sframes_t n = snd_pcm_readi(p, raw, per);
        if (n < 0) {
            snd_pcm_recover(p, (int)n, 1);
            running = false;
            continue;
        }
        for (snd_pcm_sframes_t i = 0; i < n; i++) {
            float re = raw[2 * i] / 2147483648.0f, im = raw[2 * i + 1] / 2147483648.0f;
            if (par.dc) {
                if (dc_f != par.rx_freq) { /* retuned: the table's value at once */
                    dc_f = par.rx_freq;
                    dc0 = tab_at(&cfg.rxdc, dc_f);
                    dc = 0;
                }
                float complex z = re + I * im - dc0;
                dc += dc_a * (z - dc);
                re = crealf(z - dc);
                im = cimagf(z - dc);
            }
            if (cfg.rxiq.n) {
                if (iq_f != par.rx_freq) {
                    iq_f = par.rx_freq;
                    iqw = tab_at(&cfg.rxiq, iq_f);
                }
                float complex z = re + I * im;
                z -= iqw * conjf(z);
                re = crealf(z);
                im = cimagf(z);
            }
            if (!cfg.flat_off) {
                float ar = 0, ai = 0;
                hist[hn] = hist[hn + RX_COMP_N] = re + I * im;
                hn = (hn + 1) % RX_COMP_N;
                const float complex *w = &hist[hn]; /* w[0] the oldest */
                /* symmetric taps: the pairs first, then the middle one */
                for (int k = 0; k < RX_COMP_N / 2; k++) {
                    float complex v = w[k] + w[RX_COMP_N - 1 - k];
                    ar += h[k] * crealf(v);
                    ai += h[k] * cimagf(v);
                }
                re = ar + h[RX_COMP_N / 2] * crealf(w[RX_COMP_N / 2]);
                im = ai + h[RX_COMP_N / 2] * cimagf(w[RX_COMP_N / 2]);
            }
            if (fmt == F_CF32) {
                memcpy(buf + 8 * i, &re, 4);
                memcpy(buf + 8 * i + 4, &im, 4);
            } else if (fmt == F_CS16) {
                int16_t a = (int16_t)lrintf(fmaxf(-32768, fminf(32767, re * 32768))),
                        b = (int16_t)lrintf(fmaxf(-32768, fminf(32767, im * 32768)));
                memcpy(buf + 4 * i, &a, 2);
                memcpy(buf + 4 * i + 2, &b, 2);
            } else {
                buf[2 * i] = (uint8_t)(int8_t)lrintf(fmaxf(-128, fminf(127, re * 128)));
                buf[2 * i + 1] = (uint8_t)(int8_t)lrintf(fmaxf(-128, fminf(127, im * 128)));
            }
        }
        /* the slave never waits for a slow or absent master */
        zmq_send(dl, buf, (size_t)n * (size_t)bps(fmt), ZMQ_DONTWAIT);
    }
end:
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    free(raw);
    free(buf);
    return NULL;
}

/* ---- transmit (UL) -------------------------------------------------------- */

static void *watchdog(void *arg)
{
    (void)arg;
    for (;;) {
        long t;

        usleep(500000);
        t = now_s();
        if (t - atomic_load(&beat_main) > 8 ||
            (atomic_load(&keyed) && (t - atomic_load(&beat_tx) > 5 ||
                                     t - atomic_load(&tx_since) > TX_MAX_S + 10))) {
            linht_ctrl_pa_enable_set(false);
            linht_ctrl_tx_rx_switch_set(false);
            linht_ctrl_red_led_set(false);
            fprintf(stderr, "linht-cari: watchdog\n");
            _exit(3); /* linht-tx-off does the SX1255 */
        }
    }
    return NULL;
}

/* one UL sample of any format to unit scale */
static float complex ul_one(const uint8_t *b, int i, uint8_t fmt)
{
    if (fmt == F_CF32) {
        float re, im;
        memcpy(&re, b + 8 * i, 4);
        memcpy(&im, b + 8 * i + 4, 4);
        return (isfinite(re) ? re : 0) + I * (isfinite(im) ? im : 0);
    }
    if (fmt == F_CS16) {
        int16_t re, im;
        memcpy(&re, b + 4 * i, 2);
        memcpy(&im, b + 4 * i + 2, 2);
        return re / 32768.0f + I * (im / 32768.0f);
    }
    return (int8_t)b[2 * i] / 128.0f + I * ((int8_t)b[2 * i + 1] / 128.0f);
}

static float complex tx_iqv; /* the transmitter's IQ correction, per transmission */

/* n UL samples to unit-scale complex, with the transmitter's IQ correction */
static void ul_convert(const uint8_t *b, int n, uint8_t fmt, float complex *o)
{
    for (int i = 0; i < n; i++) {
        o[i] = ul_one(b, i, fmt);
        o[i] -= tx_iqv * conjf(o[i]);
    }
}

static void *radio_tx(void *arg)
{
    enum { FIFO = TX_RATE * TX_FIFO_MS / 1000, HOLD = TX_RATE * TX_HOLD_MS / 1000,
           KEY = TX_RATE * TX_KEY_MS / 1000, LOW = TX_RATE * 5 / 1000 };
    static float complex fifo[FIFO], cv[FIFO];
    static int32_t iq[2 * FIFO];
    zmq_msg_t pm; /* a UL message of any size, taken as room comes */
    bool have_pm = false;
    size_t pm_off = 0;
    uint8_t fmt = par.fmt;
    uint64_t f = par.tx_freq;

    tx_iqv = tab_at(&cfg.txiq, f);
    int head = 0, n = 0, end_state = TX_IDLE;
    struct tx_cal cal;
    struct txcor cor;
    float mix = cfg.mix;
    float complex last = 0;
    snd_pcm_t *p = NULL;
    bool have_cal;

    (void)arg;
    atomic_store(&beat_tx, now_s());
    have_cal = !cfg.loop && tx_cal_load(cfg.cal, TX_MIX, TX_AMP, &cal);
    txcor_init(&cor, have_cal ? &cal : NULL, TX_AMP_NOCAL);
    if (have_cal)
        mix = TX_MIX;
    else
        cor.dc = cfg.dc;
    if (!par.dc)
        cor.dc = 0;

    while (!atomic_load(&tx_abort) && !quit) {
        atomic_store(&beat_tx, now_s());
        /* read UL only while there is room: the master is paced by ZMQ */
        if (!atomic_load(&tx_eot) && n < FIFO - 256) {
            if (!have_pm) {
                zmq_pollitem_t it = { ul, 0, ZMQ_POLLIN, 0 };
                if (zmq_poll(&it, 1, atomic_load(&keyed) ? 1 : 20) > 0) {
                    zmq_msg_init(&pm);
                    int got = zmq_msg_recv(&pm, ul, ZMQ_DONTWAIT);
                    if (got == 0)
                        atomic_store(&tx_eot, true);
                    if (got > 0) {
                        have_pm = true;
                        pm_off = 0;
                    } else {
                        zmq_msg_close(&pm);
                    }
                }
            }
            if (have_pm) {
                size_t len = zmq_msg_size(&pm);
                int k = (int)((len - pm_off) / (size_t)bps(fmt));
                if (k > FIFO - n)
                    k = FIFO - n;
                ul_convert((const uint8_t *)zmq_msg_data(&pm) + pm_off, k, fmt, cv);
                for (int i = 0; i < k; i++)
                    fifo[(head + n + i) % FIFO] = cv[i];
                n += k;
                pm_off += (size_t)k * (size_t)bps(fmt);
                if (len - pm_off < (size_t)bps(fmt)) { /* a partial sample is dropped */
                    zmq_msg_close(&pm);
                    have_pm = false;
                }
            }
        }
        bool eot = atomic_load(&tx_eot);
        if (!atomic_load(&keyed)) {
            if (eot && n == 0)
                break; /* nothing to send */
            if (n < KEY && !eot)
                continue;
            p = rf_pcm(RF_PLAYBACK, SND_PCM_STREAM_PLAYBACK, 1024, 8192, 2048);
            atomic_store(&rx_pause, true);
            usleep(20000); /* the receive thread lets go of the chip */
            pthread_mutex_lock(&sx_lock);
            int r = p ? rf_on(f, mix) : -1;
            pthread_mutex_unlock(&sx_lock);
            if (r != 0) {
                out("L5 UL: transmitter failed");
                end_state = TX_TRIPPED;
                break;
            }
            atomic_store(&tx_since, now_s());
            atomic_store(&keyed, true);
            if (cfg.loop) /* test: DL shows the transmitter, 20 kHz below */
                atomic_store(&rx_pause, false);
            out("TX 1");
        }
        if (now_s() - atomic_load(&tx_since) > TX_MAX_S) {
            out("L5 UL: %d s limit, stopped", TX_MAX_S);
            break;
        }
        /* to the DAC: all but the held back ramp, unless the stream ended */
        snd_pcm_sframes_t room = snd_pcm_avail_update(p), delay = 0;
        if (room < 0) {
            snd_pcm_recover(p, (int)room, 1);
            continue;
        }
        snd_pcm_delay(p, &delay);
        int take = eot ? n : n - HOLD;
        if (take > room)
            take = (int)room;
        bool starving = !eot && !have_pm && n <= HOLD && delay < LOW &&
                        snd_pcm_state(p) == SND_PCM_STATE_RUNNING;
        bool finish = (eot && n <= HOLD) || starving;
        if (finish) {
            /* ramp down over what is left, then unkey */
            for (int i = 0; i < n; i++) {
                float g = (float)(n - i) / (float)(n + 1);
                last = fifo[(head + i) % FIFO] * g;
                float complex y = txcor_apply(&cor, last);
                iq[2 * i] = (int32_t)lrintf(fmaxf(-1, fminf(1, crealf(y))) * 2147483520.0f);
                iq[2 * i + 1] = (int32_t)lrintf(fmaxf(-1, fminf(1, cimagf(y))) * 2147483520.0f);
            }
            if (n > 0)
                snd_pcm_writei(p, iq, (snd_pcm_uframes_t)n);
            n = 0;
            if (starving) {
                end_state = TX_TRIPPED;
                out("L5 UL: underrun, tripped");
            }
            break;
        }
        if (take <= 0) {
            usleep(1000);
            continue;
        }
        for (int i = 0; i < take; i++) {
            last = fifo[(head + i) % FIFO];
            float complex y = txcor_apply(&cor, last);
            iq[2 * i] = (int32_t)lrintf(fmaxf(-1, fminf(1, crealf(y))) * 2147483520.0f);
            iq[2 * i + 1] = (int32_t)lrintf(fmaxf(-1, fminf(1, cimagf(y))) * 2147483520.0f);
        }
        snd_pcm_sframes_t w = snd_pcm_writei(p, iq, (snd_pcm_uframes_t)take);
        if (w < 0) {
            snd_pcm_recover(p, (int)w, 1);
            continue;
        }
        head = (head + (int)w) % FIFO;
        n -= (int)w;
    }
    if (atomic_load(&keyed)) {
        if (atomic_load(&tx_abort) || quit) {
            /* stop at once: a short ramp from the last sample */
            int k = 64;
            for (int i = 0; i < k; i++) {
                float complex y = txcor_apply(&cor, last * ((float)(k - i) / (float)k));
                iq[2 * i] = (int32_t)lrintf(crealf(y) * 2147483520.0f);
                iq[2 * i + 1] = (int32_t)lrintf(cimagf(y) * 2147483520.0f);
            }
            snd_pcm_drop(p);
            snd_pcm_prepare(p);
            snd_pcm_writei(p, iq, (snd_pcm_uframes_t)k);
            snd_pcm_start(p);
        }
        /* what is in the buffer goes out before the PA is off */
        for (int i = 0; i < 200; i++) {
            snd_pcm_sframes_t left;
            if (snd_pcm_state(p) != SND_PCM_STATE_RUNNING || snd_pcm_delay(p, &left) < 0 ||
                left < 64)
                break;
            usleep(2000);
        }
        pthread_mutex_lock(&sx_lock);
        rf_off();
        if (cfg.loop)
            sx1255_enable_rf_loopback(false);
        sx_rx_config(); /* back to receive */
        pthread_mutex_unlock(&sx_lock);
        atomic_store(&keyed, false);
        atomic_store(&rx_pause, false);
        out("TX 0");
    }
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    if (have_pm) /* not transmitted: discarded */
        zmq_msg_close(&pm);
    atomic_store(&tx_state, end_state);
    atomic_store(&tx_done, true);
    return NULL;
}

/* ---- streams and sockets -------------------------------------------------- */

static void rx_stop(void)
{
    if (!rx_alive)
        return;
    atomic_store(&rx_run, false);
    pthread_join(rx_t, NULL);
    rx_alive = false;
}

static bool tx_running(void)
{
    return tx_alive && !atomic_load(&tx_done);
}

static void tx_reap(void)
{
    if (tx_alive && atomic_load(&tx_done)) {
        pthread_join(tx_t, NULL);
        tx_alive = false;
    }
}

static void tx_stop(void)
{
    if (!tx_alive)
        return;
    atomic_store(&tx_abort, true);
    pthread_join(tx_t, NULL);
    tx_alive = false;
    if (atomic_load(&tx_state) != TX_TRIPPED)
        atomic_store(&tx_state, TX_IDLE);
}

static void *open_sock(int type, int port)
{
    char ep[32];
    void *s = zmq_socket(zctx, type);
    int zero = 0, hwm = type == ZMQ_PULL ? 4 : 64;

    if (!s)
        return NULL;
    zmq_setsockopt(s, ZMQ_LINGER, &zero, sizeof(zero));
    zmq_setsockopt(s, type == ZMQ_PULL ? ZMQ_RCVHWM : ZMQ_SNDHWM, &hwm, sizeof(hwm));
    if (type == ZMQ_PULL) {
        int b = 65536;
        zmq_setsockopt(s, ZMQ_RCVBUF, &b, sizeof(b));
    }
    snprintf(ep, sizeof(ep), "tcp://*:%d", port);
    if (zmq_bind(s, ep) != 0) {
        zmq_close(s);
        return NULL;
    }
    return s;
}

/* bind, rebind or close (port 0) one of the sockets: a status */
static int rebind(void **s, int *cur, int type, int port)
{
    if (port == *cur && *s)
        return ST_OK;
    if (port == 0) {
        if (*s)
            zmq_close(*s);
        *s = NULL;
        *cur = 0;
        return ST_OK;
    }
    void *n = open_sock(type, port);
    if (!n)
        return ST_BIND;
    if (*s)
        zmq_close(*s);
    *s = n;
    *cur = port;
    return ST_OK;
}

static void defaults(void)
{
    par.rx_freq = par.tx_freq = 433500000;
    par.lna = cfg.lna / 6 * 6;
    par.rate = 125000;
    par.ppm = cfg.ppm;
    par.dc = true;
    par.fmt = F_CF32;
}

static void device_reset(void)
{
    rx_stop();
    tx_stop();
    atomic_store(&tx_state, TX_IDLE);
    rebind(&dl, &dl_port, ZMQ_PUB, 0);
    rebind(&ul, &ul_port, ZMQ_PULL, 0);
    rebind(&sp, &sp_port, ZMQ_PUB, 0);
    sp_n = 0;
    defaults();
    pthread_mutex_lock(&sx_lock);
    sx_rx_config();
    pthread_mutex_unlock(&sx_lock);
}

/* ---- commands --------------------------------------------------------------- */

static const int par_size[0x0F] = { 8, 8, 4, 4, 4, 4, 4, 1, 1, 1, 1, 1, 4, 1, 1 };

static void put_rec(uint8_t *o, int *n, uint8_t id, const void *v, int len)
{
    o[(*n)++] = id;
    o[(*n)++] = (uint8_t)len;
    memcpy(o + *n, v, (size_t)len);
    *n += len;
}

static void put_range(uint8_t *o, int *n, uint8_t id, const void *lo, const void *hi, int len)
{
    put_rec(o, n, id, lo, len);
    put_rec(o, n, id, hi, len);
}

static int subdev_caps(uint8_t *o)
{
    static const uint8_t ex[] = { 0x00, 0x01, 0x02, 0x03, 0x12, F_CF32, F_CS16, F_CS8 };
    int n = 0;
    uint64_t rf0 = F_MIN, rf1 = F_MAX, tf0 = F_MIN_TX, tf1 = F_MAX_TX;
    float g0 = 0, g1 = 48, r[3] = { 125000, 250000, 500000 };

    for (unsigned i = 0; i < sizeof(ex); i++)
        put_rec(o, &n, ex[i], NULL, 0);
    put_range(o, &n, 0x80, &rf0, &rf1, 8);
    put_range(o, &n, 0x81, &tf0, &tf1, 8);
    put_range(o, &n, 0x82, &g0, &g1, 4);
    for (int i = 0; i < 3; i++)
        put_range(o, &n, 0x85, &r[i], &r[i], 4);
    return n;
}

static int get_param(uint8_t id, uint8_t *o, int *n)
{
    float v;
    uint8_t b;

    switch (id) {
    case 0x00: memcpy(o, &par.rx_freq, 8); *n = 8; return ST_OK;
    case 0x01: memcpy(o, &par.tx_freq, 8); *n = 8; return ST_OK;
    case 0x02: v = (float)par.lna; memcpy(o, &v, 4); *n = 4; return ST_OK;
    case 0x05: v = (float)par.rate; memcpy(o, &v, 4); *n = 4; return ST_OK;
    case 0x06: memcpy(o, &par.ppm, 4); *n = 4; return ST_OK;
    case 0x09: o[0] = par.dc; *n = 1; return ST_OK;
    case 0x0A: o[0] = par.fmt; *n = 1; return ST_OK;
    case 0x0B: o[0] = 0; *n = 1; return ST_OK;
    case 0x0E: b = (uint8_t)atomic_load(&tx_state); o[0] = b; *n = 1; return ST_OK;
    default: return ST_UNSUP;
    }
}

static int set_param(uint8_t id, const uint8_t *v)
{
    uint64_t u;
    float f;
    bool streaming = rx_alive || tx_running();

    switch (id) {
    case 0x00:
        memcpy(&u, v, 8);
        if (u < F_MIN || u > F_MAX)
            return ST_RANGE;
        par.rx_freq = u;
        if (!atomic_load(&keyed)) {
            pthread_mutex_lock(&sx_lock);
            sx1255_set_rx_freq(corr(u));
            pthread_mutex_unlock(&sx_lock);
        }
        return ST_OK;
    case 0x01: /* used at the next keying */
        memcpy(&u, v, 8);
        if (u < F_MIN_TX || u > F_MAX_TX)
            return ST_RANGE;
        par.tx_freq = u;
        return ST_OK;
    case 0x02:
        memcpy(&f, v, 4);
        if (!(f >= 0 && f <= 48))
            return ST_RANGE;
        par.lna = (int)lroundf(f / 6) * 6;
        if (!atomic_load(&keyed)) {
            pthread_mutex_lock(&sx_lock);
            sx1255_set_lna_gain((uint8_t)par.lna);
            pthread_mutex_unlock(&sx_lock);
        }
        return ST_OK;
    case 0x05:
        memcpy(&f, v, 4);
        if (f != 125000 && f != 250000 && f != 500000)
            return ST_RANGE;
        if (streaming)
            return ST_STATE;
        if ((int)f != par.rate) {
            par.rate = (int)f;
            pthread_mutex_lock(&sx_lock);
            sx_rx_config();
            pthread_mutex_unlock(&sx_lock);
        }
        return ST_OK;
    case 0x06:
        memcpy(&f, v, 4);
        if (!(f >= -100 && f <= 100))
            return ST_RANGE;
        par.ppm = f;
        if (!atomic_load(&keyed)) {
            pthread_mutex_lock(&sx_lock);
            sx1255_set_rx_freq(corr(par.rx_freq));
            pthread_mutex_unlock(&sx_lock);
        }
        return ST_OK;
    case 0x09:
        if (v[0] > 1)
            return ST_RANGE;
        par.dc = v[0]; /* receive at once, transmit at the next transmission */
        return ST_OK;
    case 0x0A:
        if (v[0] != F_CF32 && v[0] != F_CS16 && v[0] != F_CS8)
            return ST_RANGE;
        if (streaming)
            return ST_STATE;
        par.fmt = v[0];
        return ST_OK;
    case 0x0B:
        if (v[0] != 0)
            return ST_RANGE;
        if (streaming)
            return ST_STATE;
        return ST_OK;
    case 0x0E:
        return ST_RO;
    default: /* 0x03 power, 0x04 width, 0x07 AGC, 0x08 AFC, 0x0C deviation, 0x0D */
        return ST_UNSUP;
    }
}

static int action(uint8_t a)
{
    switch (a) {
    case 0x00: /* subdevice reset: streams stopped, trip cleared, sockets kept */
        rx_stop();
        tx_stop();
        atomic_store(&tx_state, TX_IDLE);
        pthread_mutex_lock(&sx_lock);
        sx_rx_config();
        pthread_mutex_unlock(&sx_lock);
        return ST_OK;
    case 0x01:
        if (!dl)
            return ST_STATE;
        if (rx_alive)
            return ST_OK;
        atomic_store(&rx_run, true);
        rx_alive = pthread_create(&rx_t, NULL, radio_rx, NULL) == 0;
        return rx_alive ? ST_OK : ST_STATE;
    case 0x02:
        rx_stop();
        return ST_OK;
    case 0x03:
        if (!ul || atomic_load(&tx_state) == TX_TRIPPED || par.rate != TX_RATE)
            return ST_STATE;
        if (tx_running())
            return atomic_load(&tx_eot) ? ST_STATE : ST_OK;
        tx_reap();
        atomic_store(&tx_abort, false);
        atomic_store(&tx_done, false);
        atomic_store(&tx_eot, false);
        atomic_store(&tx_state, TX_ON);
        tx_alive = pthread_create(&tx_t, NULL, radio_tx, NULL) == 0;
        if (!tx_alive) {
            atomic_store(&tx_state, TX_IDLE);
            return ST_STATE;
        }
        return ST_OK;
    case 0x04:
        if (atomic_load(&tx_state) == TX_TRIPPED) {
            tx_reap();
            return ST_OK;
        }
        tx_stop();
        return ST_OK;
    case 0x05:
        if (atomic_load(&tx_state) == TX_TRIPPED) {
            tx_reap();
            atomic_store(&tx_state, TX_IDLE);
        }
        return ST_OK;
    default:
        return ST_UNSUP;
    }
}

static uint32_t error_flags(void)
{
    uint32_t e = 0;
    bool txl = true, rxl = true;

    if (!atomic_load(&keyed)) {
        pthread_mutex_lock(&sx_lock);
        if (sx1255_get_pll_status(&txl, &rxl) == 0 && !rxl)
            e |= 1u << 0;
        pthread_mutex_unlock(&sx_lock);
    }
    if (atomic_load(&tx_state) == TX_TRIPPED)
        e |= 1u << 4;
    return e;
}

/* one CTRL message: the reply into r, its length */
static int command(const uint8_t *m, int len, bool multipart, uint8_t *r)
{
    uint8_t cid = len > 0 ? m[0] : 0xFF, st = ST_OK;
    int dn = 0;
    uint8_t *d = r + 4;

    if (multipart || len < 3 || (m[1] | m[2] << 8) != len) {
        st = ST_MALFORMED;
        goto reply;
    }
    switch (cid) {
    case 0x00: /* ping */
        if (len != 3) { st = ST_MALFORMED; break; }
        {
            uint32_t e = error_flags();
            memcpy(d, &e, 4);
            dn = 4;
        }
        break;
    case 0x01: /* set register */
        if (len != 5) { st = ST_MALFORMED; break; }
        if (m[3] == 0x00)
            reset_pending = true; /* after the reply */
        else
            st = m[3] == 0x01 ? ST_RO : ST_ADDR;
        break;
    case 0x02: { /* set parameter */
        if (len < 5) { st = ST_MALFORMED; break; }
        uint8_t id = m[4];
        if (id >= 0x0F) { st = ST_UNSUP; break; }
        if (len != 5 + par_size[id]) { st = ST_MALFORMED; break; }
        if (m[3] != 0) { st = ST_ADDR; break; }
        st = (uint8_t)set_param(id, m + 5);
        break;
    }
    case 0x03: /* action */
        if (len != 5) { st = ST_MALFORMED; break; }
        if (m[3] != 0) { st = ST_ADDR; break; }
        st = (uint8_t)action(m[4]);
        break;
    case 0x04: /* bind UL */
    case 0x05: { /* bind DL */
        if (len != 6) { st = ST_MALFORMED; break; }
        if (m[3] != 0) { st = ST_ADDR; break; }
        int port = m[4] | m[5] << 8;
        if (cid == 0x04) {
            if (tx_running()) {
                st = port == ul_port ? ST_OK : ST_STATE;
                break;
            }
            tx_reap();
            st = (uint8_t)rebind(&ul, &ul_port, ZMQ_PULL, port);
        } else {
            if (rx_alive) {
                st = port == dl_port ? ST_OK : ST_STATE;
                break;
            }
            st = (uint8_t)rebind(&dl, &dl_port, ZMQ_PUB, port);
        }
        break;
    }
    case 0x06: { /* bind supervision */
        if (len < 7) { st = ST_MALFORMED; break; }
        int port = m[3] | m[4] << 8, period = m[5] | m[6] << 8, nq = len - 7;
        uint8_t q[3];
        int k = 0;
        for (int i = 0; i < nq; i++) {
            if (m[7 + i] > 0x02) { st = ST_UNSUP; break; }
            bool dup = false;
            for (int j = 0; j < k; j++)
                dup |= q[j] == m[7 + i];
            if (!dup)
                q[k++] = m[7 + i];
        }
        if (st)
            break;
        if (port == 0 || k == 0) {
            rebind(&sp, &sp_port, ZMQ_PUB, 0);
            sp_n = 0;
            break;
        }
        if (period == 0) { st = ST_RANGE; break; }
        st = (uint8_t)rebind(&sp, &sp_port, ZMQ_PUB, port);
        if (!st) {
            memcpy(sp_q, q, (size_t)k);
            sp_n = k;
            sp_period = period;
        }
        break;
    }
    case 0x80: /* ident */
        if (len != 3) { st = ST_MALFORMED; break; }
        dn = (int)strlen(IDENT);
        memcpy(d, IDENT, (size_t)dn);
        break;
    case 0x81: /* get register */
        if (len != 4) { st = ST_MALFORMED; break; }
        if (m[3] == 0x00) { d[0] = CARI_VERSION; dn = 1; }
        else if (m[3] == 0x01) { d[0] = 1; dn = 1; }
        else st = ST_ADDR;
        break;
    case 0x82: /* subdevice capabilities */
        if (len != 4) { st = ST_MALFORMED; break; }
        if (m[3] != 0) { st = ST_ADDR; break; }
        dn = subdev_caps(d);
        break;
    case 0x83: { /* get parameter */
        if (len != 5) { st = ST_MALFORMED; break; }
        uint8_t id = m[4];
        if (id >= 0x0F) { st = ST_UNSUP; break; }
        if (m[3] != 0) { st = ST_ADDR; break; }
        st = (uint8_t)get_param(id, d, &dn);
        break;
    }
    case 0x84: /* supervision quantities */
        if (len != 3) { st = ST_MALFORMED; break; }
        d[0] = 0x00; d[1] = 0x01; d[2] = 0x02;
        dn = 3;
        break;
    case 0x85: /* device capabilities: supervision */
        if (len != 3) { st = ST_MALFORMED; break; }
        d[0] = 0x01; d[1] = 0;
        dn = 2;
        break;
    default:
        st = ST_UNSUP;
    }
reply:
    if (st)
        dn = 0;
    r[0] = cid;
    r[1] = (uint8_t)((4 + dn) & 0xFF);
    r[2] = (uint8_t)((4 + dn) >> 8);
    r[3] = st;
    return 4 + dn;
}

/* ---- supervision -------------------------------------------------------- */

static sd_bus *bus;

static double charger(const char *name)
{
    static int last_err;
    double v = NAN;
    int r;

    if (!bus && (r = sd_bus_open_system(&bus)) < 0) {
        bus = NULL;
        if (r != last_err)
            fprintf(stderr, "linht-cari: system D-Bus: %s\n", strerror(-r));
        last_err = r;
        return NAN;
    }
    r = sd_bus_get_property_trivial(bus, "org.m17project.linht.Charger1",
                                    "/org/m17project/linht/Charger1",
                                    "org.m17project.linht.Charger1", name, NULL, 'd', &v);
    if (r < 0) {
        if (r != last_err)
            fprintf(stderr, "linht-cari: %s from linht-chargerd: %s\n", name, strerror(-r));
        last_err = r;
        if (r == -ENOTCONN || r == -ECONNRESET) { /* reconnect at the next call */
            sd_bus_flush_close_unref(bus);
            bus = NULL;
        }
        return NAN;
    }
    last_err = 0;
    return v;
}

static void supervise(void)
{
    uint8_t pk[16];
    int n = 0;

    for (int i = 0; i < sp_n; i++) {
        float v = NAN;
        if (sp_q[i] == 0x00) {
            FILE *f = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
            long t;
            if (f && fscanf(f, "%ld", &t) == 1)
                v = t / 1000.0f;
            if (f)
                fclose(f);
        } else if (sp_q[i] == 0x01) {
            v = (float)charger("BatteryVoltage");
        } else {
            v = (float)-charger("BatteryCurrent");
        }
        pk[n++] = sp_q[i];
        memcpy(pk + n, &v, 4);
        n += 4;
    }
    zmq_send(sp, pk, (size_t)n, ZMQ_DONTWAIT);
}

/* ---- status lines for linht-menu -------------------------------------------- */

static void status(bool force)
{
    static char last[7][64];
    char l[7][64];
    static const char *const txs[] = { "idle", "transmitting", "TRIPPED" };
    long ago = master_at ? now_s() - master_at : -1;

    /* the first IPv4 address that is not loopback: where the master connects */
    char ip[INET_ADDRSTRLEN] = "?";
    struct ifaddrs *ifs, *i;
    if (getifaddrs(&ifs) == 0) {
        for (i = ifs; i; i = i->ifa_next)
            if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && strcmp(i->ifa_name, "lo")) {
                inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, ip, sizeof(ip));
                break;
            }
        freeifaddrs(ifs);
    }
    snprintf(l[0], 64, "%s:%d", ip, cfg.port);
    if (ago < 0)
        snprintf(l[1], 64, "Master: none yet");
    else
        snprintf(l[1], 64, "Master %.20s %lds", master, ago < 999 ? ago : 999);
    snprintf(l[2], 64, "RX %llu.%06llu %dk", (unsigned long long)(par.rx_freq / 1000000),
             (unsigned long long)(par.rx_freq % 1000000), par.rate / 1000);
    snprintf(l[3], 64, "DL %s%s", !dl ? "unbound" : rx_alive ? "running" : "stopped",
             atomic_load(&keyed) && rx_alive ? " (TX)" : "");
    snprintf(l[4], 64, "TX %llu.%06llu", (unsigned long long)(par.tx_freq / 1000000),
             (unsigned long long)(par.tx_freq % 1000000));
    snprintf(l[5], 64, "UL %s, %s", !ul ? "unbound" : "bound",
             txs[atomic_load(&tx_state) % 3]);
    if (sp)
        snprintf(l[6], 64, "SPVN %d qty, %d ms", sp_n, sp_period);
    else
        snprintf(l[6], 64, "SPVN off");
    for (int i = 0; i < 7; i++)
        if (force || strcmp(l[i], last[i])) {
            out("L%d %s", i, l[i]);
            memcpy(last[i], l[i], 64);
        }
}

/* ---- receive DC calibration (-K) -------------------------------------------- */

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

/* ---- IQ calibration (-Q) ------------------------------------------------- */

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

/* "MHZ:RE:IM,MHZ:RE:IM,...", ascending */
static void parse_tab(const char *s, struct ftab *t)
{
    t->n = 0;
    while (s && *s && t->n < 16) {
        float f, re, im;
        if (sscanf(s, "%f:%f:%f", &f, &re, &im) != 3)
            break;
        t->f[t->n] = f;
        t->v[t->n++] = re + I * im;
        s = strchr(s, ',');
        if (s)
            s++;
    }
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
            "usage: %s [-c PORT] [-x PPM] [-l LNA] [-p PGA] [-A ATT0:ATT1] [-M MIX] [-d DAC]\n"
            "          [-o DC] [-C TX_CAL] [-R RX_DC] [-I RX_IQ] [-X TX_IQ] [-K] [-Q] [-T]\n"
            "          [-D] [-F]\n"
            "  -c  CTRL REP port (%d)\n"
            "  -x  frequency correction, ppm (the default of parameter 0x06)\n"
            "  -l  LNA gain, dB (20, parameter 0x02), -p PGA gain, dB (24), -A attenuators\n"
            "  -M -d -o  mixer gain, DAC gain, DC correction without tx_cal.yaml\n"
            "  -C  TX calibration (" TX_CAL ")\n"
            "  -T  test: the board PA off, the transmitter into the chip's receiver\n"
            "      (RX = TX + 20 kHz), nothing to the antenna\n"
            "  -D  do not read stdin (by hand, or from a unit): SIGTERM ends it\n"
            "  -F  DL without the correction of the receive response (sinc droop)\n"
            "  -R  receive DC table MHZ:I:Q,... (from -K), subtracted when 0x09 is on\n"
            "  -K  measure that table (attenuators at maximum, LNA 0), print it, exit\n"
            "  -I  RX IQ correction table, -X the TX one, MHZ:RE:IM,... (from -Q)\n"
            "  -Q  measure both through the chip's loopback, print them, exit\n"
            "stdin: quit, or its end. stdout: L0..L6 status lines, TX 1|0, STAT\n",
            p, CTRL_PORT);
}

int main(int argc, char **argv)
{
    int c;
    bool cal = false, cal_q = false;

    while ((c = getopt(argc, argv, "c:x:l:p:A:M:d:o:C:R:I:X:KQTDFh")) != -1) {
        switch (c) {
        case 'c': cfg.port = atoi(optarg); break;
        case 'x': cfg.ppm = (float)atof(optarg); break;
        case 'l': cfg.lna = atoi(optarg); break;
        case 'p': cfg.pga = atoi(optarg); break;
        case 'A': sscanf(optarg, "%f:%f", &cfg.att0, &cfg.att1); break;
        case 'M': cfg.mix = (float)atof(optarg); break;
        case 'd': cfg.dac = atoi(optarg); break;
        case 'o': {
            float re = 0, im = 0;
            if (sscanf(optarg, "%f%fj", &re, &im) >= 1)
                cfg.dc = re + im * I;
            break;
        }
        case 'C': cfg.cal = optarg; break;
        case 'T': cfg.loop = true; break;
        case 'D': cfg.daemon = true; break;
        case 'F': cfg.flat_off = true; break;
        case 'R': parse_tab(optarg, &cfg.rxdc); break;
        case 'K': cal = true; break;
        case 'Q': cal_q = true; break;
        case 'I': parse_tab(optarg, &cfg.rxiq); break;
        case 'X': parse_tab(optarg, &cfg.txiq); break;
        default: usage(argv[0]); return c == 'h' ? 0 : 1;
        }
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);

    defaults();
    if (sx1255_init(SPI_DEV, GPIO_CHIP, SX_RST_PIN) != 0) {
        out("L0 ERR SX1255");
        return 1;
    }
    linht_ctrl_pa_enable_set(false);
    linht_ctrl_tx_rx_switch_set(false);
    if (linht_ctrl_atten_init() == 0) {
        linht_ctrl_atten_set(1, cfg.att0);
        linht_ctrl_atten_set(2, cfg.att1);
    }
    if (cal || cal_q) {
        int r = cal ? cal_rx_dc() : cal_iq();
        sx1255_enable_rx(false);
        sx1255_cleanup();
        linht_ctrl_atten_cleanup();
        return r;
    }
    pthread_mutex_lock(&sx_lock);
    sx_rx_config();
    pthread_mutex_unlock(&sx_lock);

    zctx = zmq_ctx_new();
    ctrl = open_sock(ZMQ_REP, cfg.port);
    if (!ctrl) {
        out("L0 ERR port %d", cfg.port);
        return 1;
    }
    atomic_store(&beat_main, now_s());
    pthread_create(&wd_t, NULL, watchdog, NULL);
    status(true);

    long next_sp = 0, next_st = 0;
    static uint8_t m[65536 + 16], r[1024];
    while (!quit) {
        /* CTRL and stdin (fd 0): "quit" or its end stop the program */
        zmq_pollitem_t it[2] = { { ctrl, 0, ZMQ_POLLIN, 0 }, { NULL, 0, ZMQ_POLLIN, 0 } };
        atomic_store(&beat_main, now_s());
        int np = zmq_poll(it, cfg.daemon ? 1 : 2, 50);

        if (np > 0 && !cfg.daemon && (it[1].revents & ZMQ_POLLIN)) {
            char line[64];
            if (!fgets(line, sizeof(line), stdin) || !strncmp(line, "quit", 4))
                break;
        }
        if (np > 0 && (it[0].revents & ZMQ_POLLIN)) {
            zmq_msg_t msg;
            int more = 0, len;
            size_t ms = sizeof(more);
            bool multi = false;

            zmq_msg_init(&msg);
            len = zmq_msg_recv(&msg, ctrl, 0);
            if (len >= 0) {
                const char *peer = zmq_msg_gets(&msg, "Peer-Address");
                if (peer)
                    snprintf(master, sizeof(master), "%s", peer);
                master_at = now_s();
                int k = len < (int)sizeof(m) ? len : (int)sizeof(m);
                memcpy(m, zmq_msg_data(&msg), (size_t)k);
                zmq_getsockopt(ctrl, ZMQ_RCVMORE, &more, &ms);
                while (more) { /* a multipart message is malformed: drain it */
                    multi = true;
                    zmq_msg_t x;
                    zmq_msg_init(&x);
                    zmq_msg_recv(&x, ctrl, 0);
                    zmq_msg_close(&x);
                    zmq_getsockopt(ctrl, ZMQ_RCVMORE, &more, &ms);
                }
                int rn = command(m, len, multi, r);
                zmq_send(ctrl, r, (size_t)rn, 0);
                if (reset_pending) {
                    reset_pending = false;
                    device_reset();
                }
                status(false);
            }
            zmq_msg_close(&msg);
        }
        if (tx_alive && atomic_load(&tx_done))
            tx_reap();
        long t = now_ms();
        if (sp && sp_n && t >= next_sp) {
            supervise();
            next_sp = t + sp_period;
        }
        if (t >= next_st) {
            status(false);
            out("STAT"); /* alive: linht-menu stops a child silent for 6 s */
            next_st = t + 1000;
        }
    }
    rx_stop();
    tx_stop();
    pthread_mutex_lock(&sx_lock);
    rf_off();
    sx1255_enable_rx(false);
    pthread_mutex_unlock(&sx_lock);
    sx1255_cleanup();
    linht_ctrl_atten_cleanup();
    if (dl)
        zmq_close(dl);
    if (ul)
        zmq_close(ul);
    if (sp)
        zmq_close(sp);
    zmq_close(ctrl);
    zmq_ctx_term(zctx);
    if (bus)
        sd_bus_unref(bus);
    out("L0 stopped");
    return 0;
}
