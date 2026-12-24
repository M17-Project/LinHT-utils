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
 *   Signal formats CF32, CS16, CS8. Baseband compression (device capability
 *   0x00, parameter 0x0D): FLAC frames without the stream header, I and Q
 *   as 2 channels of 16 (CS16) or 8 (CS8) bits, the sample rate and the bit
 *   depth in every frame header. DL: one frame per ALSA period (1024, 2048 or
 *   4096 samples, 8.2 ms at every rate), one frame per message, libFLAC
 *   compression level -z (1). UL: every message decoded on its own. Not with
 *   CF32 (a start is refused with status 8). LNA gain 0-48 dB in 6 dB steps (rounded),
 *   the PGA as given with -p. Frequency correction (ppm). DC offset
 *   correction (0x09, on by default): on receive the SX1255's own offset,
 *   from the rx_dc table of settings.yaml (CAL 2, linht-cal rxdc, read with
 *   ../linht-cal/caltab.h), interpolated for the frequency, then a DC
 *   tracker with a 1 s time constant for what is left
 *   (a notch of about +-0.16 Hz: a carrier in the middle survives), on
 *   transmit the LO leakage correction of tx_cal.yaml.
 *   The offset (measured 2026-12-06): the same at any LNA gain and sample
 *   rate, I from -0.3e-4 to +2.4e-4 of full scale over 360-510 MHz, Q about
 *   +1.5e-4, steady to +-0.1e-4. Without a table: the tracker alone, its DC
 *   bin about 45 dB down after the first seconds.
 * IQ imbalance (the iq_rx and iq_tx tables, CAL 5, linht-cal iq): DL
 *   z - w conj(z) after the DC correction, UL x - v conj(x) after the DPD and
 *   before the LO leakage correction (txcor_apply), w and v for the frequency.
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
 * Transmit response: the chip's interpolation droops too, differently (-2.3
 *   dB at 25 kHz, -9.7 dB at 50 kHz, ../linht-cal/txcomp.h). UL is
 *   corrected with its inverse, flat to +-45 kHz, after the DPD and before
 *   the IQ and LO corrections (txcor_pre, txcomp_step, txcor_post), so what
 *   the master sends is what goes out. Up to 7.9 dB more near 45 kHz: a
 *   strong signal there can reach full scale. -F sends it as it is.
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
#include <FLAC/stream_decoder.h>
#include <FLAC/stream_encoder.h>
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

#include "../linht-cal/caltab.h"
#include "../linht-cal/txcomp.h"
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
              "RX 356-512 MHz, TX 420-450 MHz, FLAC baseband"

enum { ST_OK = 0, ST_MALFORMED = 1, ST_UNSUP = 2, ST_BIND = 3, ST_RANGE = 5,
       ST_ADDR = 6, ST_RO = 7, ST_STATE = 8 };
enum { F_CF32 = 0x40, F_CS16 = 0x41, F_CS8 = 0x44 };
enum { TX_IDLE = 0, TX_ON = 1, TX_TRIPPED = 2 };

/* ---- settings and state ------------------------------------------------- */


static struct {
    float ppm, mix;
    int lna, pga, dac;
    float att0, att1;
    float complex dc;
    const char *cal;
    int port;
    bool loop;   /* test: the board PA off, the chip's driver into its receiver */
    bool daemon; /* stdin not read (started by hand or by a unit) */
    bool flat_off; /* -F: DL and UL without the corrections of the chip's responses */
    float txw;     /* -P: the transmit power level, W (rf: tx_levels_lin), 0 = TETRA's */
    int flac_level; /* -z: libFLAC compression level of DL, 0-8 */
    struct cal_tables tab; /* the CAL tables of settings.yaml (caltab.h) */
} cfg = { .mix = -13.5f, .lna = 20, .pga = 24, .cal = TX_CAL, .port = CTRL_PORT, .flac_level = 1 };

/* the subdevice's parameters, written by the main thread only */
static struct {
    uint64_t rx_freq, tx_freq;
    int lna;
    int rate;
    float ppm;
    bool dc;
    uint8_t fmt;
    bool comp; /* 0x0D: FLAC baseband */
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
};/* ---- FLAC baseband (CARI "Compressed baseband") ------------------------------ */

struct flac_out {
    uint8_t *b;
    size_t n, cap;
};

/* the encoder's output: frames kept for the next message, the stream header
 * (fLaC, STREAMINFO: samples == 0) dropped */
static FLAC__StreamEncoderWriteStatus dl_flac_write(const FLAC__StreamEncoder *e, const FLAC__byte *b,
                                                    size_t bytes, uint32_t samples, uint32_t frame, void *cd)
{
    struct flac_out *o = cd;
    (void)e;
    (void)frame;
    if (samples == 0)
        return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
    if (o->n + bytes > o->cap) {
        size_t c = (o->n + bytes) * 2;
        uint8_t *nb = realloc(o->b, c);
        if (!nb)
            return FLAC__STREAM_ENCODER_WRITE_STATUS_FATAL_ERROR;
        o->b = nb;
        o->cap = c;
    }
    memcpy(o->b + o->n, b, bytes);
    o->n += bytes;
    return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
}

static FLAC__StreamEncoder *dl_flac_open(int bits, int rate, int block, struct flac_out *o)
{
    FLAC__StreamEncoder *e = FLAC__stream_encoder_new();
    if (!e)
        return NULL;
    FLAC__stream_encoder_set_channels(e, 2);
    FLAC__stream_encoder_set_bits_per_sample(e, (uint32_t)bits);
    FLAC__stream_encoder_set_sample_rate(e, (uint32_t)rate);
    FLAC__stream_encoder_set_compression_level(e, (uint32_t)cfg.flac_level);
    FLAC__stream_encoder_set_blocksize(e, (uint32_t)block); /* after the level, which sets it too */
    FLAC__stream_encoder_set_streamable_subset(e, false); /* 500 kS/s, block sizes over 4608 */
    if (FLAC__stream_encoder_init_stream(e, dl_flac_write, NULL, NULL, NULL, o) !=
        FLAC__STREAM_ENCODER_INIT_STATUS_OK) {
        FLAC__stream_encoder_delete(e);
        return NULL;
    }
    return e;
}

static void *radio_rx(void *arg)
{
    snd_pcm_uframes_t per = (snd_pcm_uframes_t)(1024 * (par.rate / 125000));
    snd_pcm_t *p = rf_pcm(RF_CAPTURE, SND_PCM_STREAM_CAPTURE, per, per * 16, 1);
    uint8_t fmt = par.fmt;
    int32_t *raw = malloc(per * 8);
    uint8_t *buf = malloc(per * 8);
    FLAC__int32 *fl = par.comp ? malloc(per * 2 * sizeof(FLAC__int32)) : NULL;
    struct flac_out fo = { 0 };
    FLAC__StreamEncoder *enc = NULL;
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
    if (par.comp) { /* checked at the start: CS16 or CS8 */
        enc = fl ? dl_flac_open(fmt == F_CS16 ? 16 : 8, par.rate, (int)per, &fo) : NULL;
        if (!enc) {
            out("L3 DL: no FLAC encoder");
            goto end;
        }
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
                    dc0 = cal_tab_at(&cfg.tab.rxdc, (double)dc_f);
                    dc = 0;
                }
                float complex z = re + I * im - dc0;
                dc += dc_a * (z - dc);
                re = crealf(z - dc);
                im = cimagf(z - dc);
            }
            if (cfg.tab.rxiq.n) {
                if (iq_f != par.rx_freq) {
                    iq_f = par.rx_freq;
                    iqw = cal_rx_iq(&cfg.tab, (double)iq_f, cfg.pga); /* the PGA is fixed here */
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
                if (enc) {
                    fl[2 * i] = a;
                    fl[2 * i + 1] = b;
                }
            } else {
                int8_t a = (int8_t)lrintf(fmaxf(-128, fminf(127, re * 128))),
                       b = (int8_t)lrintf(fmaxf(-128, fminf(127, im * 128)));
                buf[2 * i] = (uint8_t)a;
                buf[2 * i + 1] = (uint8_t)b;
                if (enc) {
                    fl[2 * i] = a;
                    fl[2 * i + 1] = b;
                }
            }
        }
        /* the slave never waits for a slow or absent master */
        if (enc) { /* complete frames only: a short read waits for the rest of its block */
            if (!FLAC__stream_encoder_process_interleaved(enc, fl, (uint32_t)n)) {
                out("L3 DL: FLAC encoder failed");
                break;
            }
            if (fo.n) {
                zmq_send(dl, fo.b, fo.n, ZMQ_DONTWAIT);
                fo.n = 0;
            }
        } else {
            zmq_send(dl, buf, (size_t)n * (size_t)bps(fmt), ZMQ_DONTWAIT);
        }
    }
end:
    if (enc) { /* the last, shorter frame */
        FLAC__stream_encoder_finish(enc);
        if (fo.n)
            zmq_send(dl, fo.b, fo.n, ZMQ_DONTWAIT);
        FLAC__stream_encoder_delete(enc);
    }
    free(fo.b);
    free(fl);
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

/* n UL samples to unit-scale complex */
static void ul_convert(const uint8_t *b, int n, uint8_t fmt, float complex *o)
{
    for (int i = 0; i < n; i++)
        o[i] = ul_one(b, i, fmt);
}

/* one UL sample to the DAC: the DPD, the compensation of the chip's
 * interpolation (txcomp.h, unless -F), the IQ and LO corrections */
static float complex ul_out(const struct txcor *cor, struct txcomp *tc, float complex x)
{
    float complex y = txcor_pre(cor, x);

    if (!cfg.flat_off)
        y = txcomp_step(tc, y);
    return txcor_post(cor, y);
}

/* a UL message of FLAC frames to unit-scale samples */
struct ul_flac {
    const uint8_t *in;
    size_t len, off;
    float complex *o;
    int n, cap, bad;
};

static FLAC__StreamDecoderReadStatus ul_flac_read(const FLAC__StreamDecoder *d, FLAC__byte *b, size_t *bytes,
                                                  void *cd)
{
    struct ul_flac *u = cd;
    size_t k = u->len - u->off;
    (void)d;
    if (k == 0) {
        *bytes = 0;
        return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
    }
    if (k > *bytes)
        k = *bytes;
    memcpy(b, u->in + u->off, k);
    u->off += k;
    *bytes = k;
    return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
}

static FLAC__StreamDecoderWriteStatus ul_flac_write(const FLAC__StreamDecoder *d, const FLAC__Frame *f,
                                                    const FLAC__int32 *const ch[], void *cd)
{
    struct ul_flac *u = cd;
    uint32_t bs = f->header.blocksize, bits = f->header.bits_per_sample;
    float s;
    (void)d;
    if (f->header.channels != 2 || bits < 4 || bits > 32) { /* not I/Q: dropped */
        u->bad++;
        return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
    }
    if (u->n + (int)bs > u->cap) {
        int c = (u->n + (int)bs) * 2;
        float complex *no = realloc(u->o, (size_t)c * sizeof(*no));
        if (!no)
            return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        u->o = no;
        u->cap = c;
    }
    s = 1.0f / (float)(1u << (bits - 1));
    for (uint32_t i = 0; i < bs; i++)
        u->o[u->n++] = (float)ch[0][i] * s + I * ((float)ch[1][i] * s);
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

static void ul_flac_error(const FLAC__StreamDecoder *d, FLAC__StreamDecoderErrorStatus st, void *cd)
{
    (void)d;
    (void)st;
    ((struct ul_flac *)cd)->bad++;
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
    FLAC__StreamDecoder *dec = NULL; /* with FLAC baseband: the decoded message in uf.o */
    struct ul_flac uf = { 0 };
    int uf_off = 0, bad_said = 0;
    uint8_t fmt = par.fmt;
    uint64_t f = par.tx_freq;
    int head = 0, n = 0, end_state = TX_IDLE;
    struct tx_cal cal;
    struct txcor cor;
    static struct txcomp tc; /* empty at each transmission */
    float mix = cfg.mix;
    float complex last = 0;
    snd_pcm_t *p = NULL;
    bool have_cal;

    (void)arg;
    atomic_store(&beat_tx, now_s());
    /* the power level's operating point (a tx_cal entry with its DPD), else
     * TETRA's: UL at full scale is the peak there */
    float tmix = TX_MIX, tamp = TX_AMP;
    if (cfg.txw > 0)
        cal_txlev_lin(&cfg.tab, cfg.txw, &tmix, &tamp);
    have_cal = !cfg.loop && tx_cal_load(cfg.cal, tmix, tamp, &cal);
    txcor_init(&cor, have_cal ? &cal : NULL, TX_AMP_NOCAL);
    txcomp_init(&tc);
    if (have_cal)
        mix = tmix;
    if (!have_cal || !cal.has_dc) /* none, or the default file: DPD only */
        cor.dc = cfg.dc;
    cor.dc = cal_tx_dc(&cfg.tab, mix, cor.dc); /* CAL 1 at this mixer gain */
    if (!par.dc)
        cor.dc = 0;
    cor.iq = cal_tx_iq(&cfg.tab, (double)f, mix); /* CAL 5, applied in txcor_apply */
    if (par.comp) {
        dec = FLAC__stream_decoder_new();
        if (!dec || FLAC__stream_decoder_init_stream(dec, ul_flac_read, NULL, NULL, NULL, NULL, ul_flac_write, NULL,
                                                     ul_flac_error, &uf) != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
            out("L5 UL: no FLAC decoder");
            end_state = TX_TRIPPED;
            goto done;
        }
    }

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
                    if (got > 0 && dec) { /* its frames at once, the message is free again */
                        uf.in = zmq_msg_data(&pm);
                        uf.len = (size_t)got;
                        uf.off = 0;
                        uf.n = 0;
                        uf_off = 0;
                        FLAC__stream_decoder_reset(dec);
                        FLAC__stream_decoder_process_until_end_of_stream(dec);
                        if (uf.bad != bad_said) {
                            out("L4 UL: FLAC: %d bad frames or lost syncs", uf.bad);
                            bad_said = uf.bad;
                        }
                        zmq_msg_close(&pm);
                        have_pm = uf.n > 0;
                    } else if (got > 0) {
                        have_pm = true;
                        pm_off = 0;
                    } else {
                        zmq_msg_close(&pm);
                    }
                }
            }
            if (have_pm && dec) {
                int k = uf.n - uf_off;
                if (k > FIFO - n)
                    k = FIFO - n;
                for (int i = 0; i < k; i++)
                    fifo[(head + n + i) % FIFO] = uf.o[uf_off + i];
                n += k;
                uf_off += k;
                if (uf_off >= uf.n)
                    have_pm = false;
            } else if (have_pm) {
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
                float complex y = ul_out(&cor, &tc, last);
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
            float complex y = ul_out(&cor, &tc, last);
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
                float complex y = ul_out(&cor, &tc, last * ((float)(k - i) / (float)k));
                iq[2 * i] = (int32_t)lrintf(fmaxf(-1, fminf(1, crealf(y))) * 2147483520.0f);
                iq[2 * i + 1] = (int32_t)lrintf(fmaxf(-1, fminf(1, cimagf(y))) * 2147483520.0f);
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
    if (have_pm && !dec) /* not transmitted: discarded */
        zmq_msg_close(&pm);
done:
    if (dec)
        FLAC__stream_decoder_delete(dec);
    free(uf.o);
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
    par.comp = false;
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
    case 0x0D: o[0] = par.comp; *n = 1; return ST_OK;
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
    case 0x0D: /* FLAC baseband: checked with the format at the start */
        if (v[0] > 1)
            return ST_RANGE;
        if (streaming)
            return ST_STATE;
        par.comp = v[0];
        return ST_OK;
    case 0x0E:
        return ST_RO;
    default: /* 0x03 power, 0x04 width, 0x07 AGC, 0x08 AFC, 0x0C deviation */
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
        if (par.comp && par.fmt == F_CF32) /* FLAC: integer formats only */
            return ST_STATE;
        atomic_store(&rx_run, true);
        rx_alive = pthread_create(&rx_t, NULL, radio_rx, NULL) == 0;
        return rx_alive ? ST_OK : ST_STATE;
    case 0x02:
        rx_stop();
        return ST_OK;
    case 0x03:
        if (!ul || atomic_load(&tx_state) == TX_TRIPPED || par.rate != TX_RATE ||
            ( par.comp && par.fmt == F_CF32 ))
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
    case 0x85: /* device capabilities: baseband compression, supervision */
        if (len != 3) { st = ST_MALFORMED; break; }
        d[0] = 0x00; d[1] = 0;
        d[2] = 0x01; d[3] = 0;
        dn = 4;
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
            "          [-o DC] [-C TX_CAL] [-P W] [-T]\n"
            "          [-D] [-F]\n"
            "  -c  CTRL REP port (%d)\n"
            "  -x  frequency correction, ppm (the default of parameter 0x06)\n"
            "  -l  LNA gain, dB (20, parameter 0x02), -p PGA gain, dB (24), -A attenuators\n"
            "  -M -d -o  mixer gain, DAC gain, DC correction without tx_cal.yaml\n"
            "  -C  TX calibration (" TX_CAL ")\n"
            "  -P  transmit power level, W (0.1 0.2 0.5 1 2 5, at most 1.2 W average,\n"
            "      rf: tx_levels_lin): the UL's full scale is the peak of that level\n"
            "  -z  FLAC compression level of a compressed DL, 0-8 (1)\n"
            "  -T  test: the board PA off, the transmitter into the chip's receiver\n"
            "      (RX = TX + 20 kHz), nothing to the antenna\n"
            "  -D  do not read stdin (by hand, or from a unit): SIGTERM ends it\n"
            "  -F  without the corrections of the chip's responses: DL (the receive\n"
            "      sinc droop) and UL (the transmit interpolation, txcomp.h)\n"
            "stdin: quit, or its end. stdout: L0..L6 status lines, TX 1|0, STAT\n",
            p, CTRL_PORT);
}

int main(int argc, char **argv)
{
    int c;

    while ((c = getopt(argc, argv, "c:x:l:p:A:M:d:o:C:P:z:TDFh")) != -1) {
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
        case 'P': cfg.txw = (float)atof(optarg); break;
        case 'z':
            cfg.flac_level = atoi(optarg);
            if (cfg.flac_level < 0 || cfg.flac_level > 8) {
                usage(argv[0]);
                return 2;
            }
            break;
        case 'F': cfg.flat_off = true; break;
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
    cal_tables_load(&cfg.tab, NULL); /* the CAL tables, none: no correction */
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
