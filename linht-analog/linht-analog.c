/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Built once per program (Makefile): linht-analog (FM, AM, USB, LSB) and,
 * with LINHT_DAPNET, LINHT_APRS, LINHT_DMR, LINHT_YSF, LINHT_NXDN, LINHT_DSTAR
 * or LINHT_DPMR, linht-dapnet, linht-aprs, linht-dmr, linht-ysf, linht-nxdn,
 * linht-dstar and linht-dpmr: that mode's decoder on the FM receiver's
 * discriminator, receive only, no speaker.
 *
 * linht-analog: the analog modes of the LinHT, FM, USB and LSB (receive and
 * transmit) and AM (receive), run by linht-menu like linht-m17 -R: it owns
 * the SX1255 and hw:SX1255, commands come on stdin, events go to stdout.
 *
 * FM receive, 125 kS/s I/Q: DC blocker, channel filter to 25 kS/s (12.5 or
 * 25 kHz channels), discriminator, noise squelch, CTCSS or DCS decoding,
 * de-emphasis, 300 Hz high pass, to 48 kHz for the speaker.
 * AM and SSB receive: a 4.5 kHz channel to 25 kS/s, a 3.6 kHz one to
 * 8333 S/s, then the envelope (AM, its own carrier the level reference), or
 * the phasing method (USB: I - H{Q}, LSB: I + H{Q}, H a Hilbert FIR, I
 * delayed as much), the audio band of lo and hi (SSB), an AGC (fast attack,
 * a hang of 0.4 s, slow decay, its gain limited so that the noise stays well
 * under the speech), to 48 kHz.
 * FM transmit: microphone at 48 kHz, 300 Hz high pass, pre-emphasis,
 * clipper, 3 kHz low pass, the CTCSS tone or the DCS code added, FM at
 * 125 kS/s, on RX + shift.
 * SSB transmit: microphone at 48 kHz, 300 Hz high pass, to 8333 S/s, the
 * audio band of lo and hi (the same filter as on receive), a leveler (fast attack, a hold of 0.3 s, slow
 * decay, 15.6 dB at most), the analytic signal (USB: x + jH{x}, LSB:
 * x - jH{x}, H the receive Hilbert FIR, x delayed as much), its envelope
 * limited to 1, to 125 kS/s, then the LO and gain (DPD) correction of
 * tx_cal.yaml, the entry TETRA uses (mixer -19.5 dB, amplitude 0.8). Without
 * it: the mixer and DC of -M and -o, a third of full scale, no DPD. On the
 * receive frequency.
 * The transmitter: 420 to 450 MHz only.
 *
 * Tones: 0 none, 88.5 a CTCSS tone (Hz), D023N or D023I a DCS code
 * (octal, normal or inverted). DCS: the 23-bit Golay (23,12) word of the
 * code, polynomial 0xC75, data = 0x800 | code, check bits on top, sent
 * LSB first at 134.4 bit/s, repeated. Normal: a 1 is a positive deviation.
 *
 * linht-dapnet (DAPNET): FM receive on a 25 kHz channel, the speaker off, the
 * POCSAG decoder of pocsag.h on the discriminator (512, 1200 and 2400
 * bit/s, either polarity), every page as "PAGE RIC FUNC BAUD ERRORS ok|damaged
 * TEXT". It does not transmit.
 *
 * linht-aprs (APRS): the same receiver with the AFSK 1200 decoder of aprs.h,
 * every packet as "APRS SRC LAT LON TO TEXT" (LAT and LON in degrees or "-",
 * TO the addressee of a message or "-", TEXT the object, comment, status
 * or message), the whole packet in TNC2 form to the journal. No transmit.
 *
 * linht-dmr (DMR): the receiver on a 12.5 kHz channel with dmr.h, signalling
 * only (the voice is AMBE+2 and stays undecoded), no speaker, no transmit:
 *   DMR CALL SLOT CC G|P SRC DST FLAGS   a call (FLAGS: E emergency, X
 *                                        encrypted, - neither)
 *   DMR END SLOT SRC                     its end (terminator or quiet)
 *   DMR ALIAS SLOT SRC TEXT              the talker alias
 *   DMR GPS SLOT SRC LAT LON             the position in the link control
 *   DMR DATA SLOT CC G|P SRC DST FORMAT  a data header
 *   DMR CSBK SLOT CC OPCODE SRC DST      a CSBK (OPCODE in hex)
 * SLOT 0: not known (a mobile's uplink).
 *
 * linht-ysf, linht-nxdn, linht-dstar, linht-dpmr: the same, with
 * ysf.h, nxdn.h, dstar.h, dpmr.h (fsk4.h their demodulator, dvfec.h their
 * codes), signalling only:
 *   YSF CALL SRC DST G|I DGID DT        DST "-" not known, DT the data type
 *   YSF RPT SRC DOWN UP                 the repeater's callsigns
 *   YSF END SRC
 *   NXDN CALL|END|DATA RAN G|I SRC DST  unit and group IDs
 *   DSTAR CALL MY YOUR RPT1 RPT2 FLAGS  MY as CALL/SUFFIX, FLAGS in hex
 *   DSTAR TEXT MY TEXT                  the slow data text message
 *   DSTAR END MY
 *   DPMR CALL|END CALLED CALLING CC E|- the IDs as 7 digits, colour code
 * Callsigns with spaces inside have them as "_".
 *
 * Emphasis: 6 dB/octave from 212 Hz (750 us, TIA-603), normalised to 1 kHz.
 * Pre-emphasis on transmit and de-emphasis on receive can be set apart.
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
#include <strings.h>
#include <sx1255.h>
#include <time.h>
#include <unistd.h>

#include "../linht-m17/dsp.h"
#include "../linht-cal/caltab.h"
#include "../linht-tetra/mod.h"
#include "../nr/nr.h"
#include "../rxagc/rx_agc.h"
#include "../rxagc/rx_meter.h"
#if defined(LINHT_DAPNET) || defined(LINHT_APRS) || defined(LINHT_DMR) || defined(LINHT_YSF) || \
    defined(LINHT_NXDN) || defined(LINHT_DSTAR) || defined(LINHT_DPMR)
#define LINHT_DATA /* a decoder program, receive only */
#endif
#if defined(LINHT_DAPNET)
#define PROG "linht-dapnet"
#define DM_ONE DM_DAPNET
#include "pocsag.h"
#elif defined(LINHT_APRS)
#define PROG "linht-aprs"
#define DM_ONE DM_APRS
#include "aprs.h"
#elif defined(LINHT_DMR)
#define PROG "linht-dmr"
#define DM_ONE DM_DMR
#include "dmr.h"
#elif defined(LINHT_YSF)
#define PROG "linht-ysf"
#define DM_ONE DM_YSF
#include "ysf.h"
#elif defined(LINHT_NXDN)
#define PROG "linht-nxdn"
#define DM_ONE DM_NXDN
#include "nxdn.h"
#elif defined(LINHT_DSTAR)
#define PROG "linht-dstar"
#define DM_ONE DM_DSTAR
#include "dstar.h"
#elif defined(LINHT_DPMR)
#define PROG "linht-dpmr"
#define DM_ONE DM_DPMR
#include "dpmr.h"
#else
#define PROG "linht-analog"
#endif

#define SPI_DEV "/dev/spidev0.0"
#define GPIO_CHIP "/dev/gpiochip0"
#define SX_RST_PIN 22
#define RF_CAPTURE "hw:SX1255"
#define RF_PLAYBACK "hw:SX1255,1"
#define F_MIN 356000000u    /* the PLL locks from 356 MHz ... */
#define F_MAX 511999969u    /* ... to the top of the frequency register */
#define F_MIN_TX 420000000u /* transmit: 420 to 450 MHz only */
#define F_MAX_TX 450000000u
#define TX_MAX_S 180

#define RF_RATE 125000
#define IF_RATE 25000 /* after the channel filter */
#define SUB_RATE 5000 /* sub-audio, for CTCSS and DCS */
#define AUDIO_RATE 48000
#define DCS_BPS 134.4
#define NB_RATE (IF_RATE / 3) /* AM and SSB, 8333 S/s */
#define HIL_N 129             /* Hilbert and band filter taps at NB_RATE */
#define SSB_GMAX 1800.0f      /* the AGC top gain: noise about -29 dBFS, as som_rx */
#define AM_GMAX 4000.0f       /* the same for AM: 1 / carrier, at most this */
#define TX_CAL "/var/lib/linht/factory/tx_cal.yaml"
#define SSB_MIX -19.5f        /* SSB transmit: the tx_cal entry of TETRA, */
#define SSB_AMP 0.8f          /* ACPR -46.7 dBc with TETRA */
#define SSB_AMP_NOCAL 0.33f   /* without that entry: backed off, no DPD */
#define SSB_TX_LEVEL 0.6f     /* the leveler's envelope, Hilbert peaks above it limited */
#define SSB_TX_GMAX 6.0f      /* the leveler's top gain: the mic noise stays low */

enum { A_FM, A_AM, A_USB, A_LSB };
static const char *const mode_name[] = { "fm", "am", "usb", "lsb" };

/* ---- settings, changed by the commands, read by the threads ------------ */

enum { T_NONE, T_CTCSS, T_DCS };
struct tone {
    int kind;
    float hz;      /* CTCSS */
    uint32_t word; /* DCS, 23 bits, LSB first on air */
    bool inv;
    char name[8];
};

static struct {
    int mode;       /* A_FM ... */
    int lo, hi;     /* SSB audio band, Hz */
    int fgen;       /* +1 at each change of lo or hi */
    uint32_t retune; /* a new frequency for the receiver, 0 none */
    uint32_t freq;
    int shift;      /* Hz, TX = RX + shift */
    bool wide;      /* 25 kHz channel, else 12.5 */
    int sq;         /* 0 open, 1..9 tighter */
    bool pre, de;   /* pre-emphasis on TX, de-emphasis on RX */
    float mic_db;   /* microphone gain */
    int nr;         /* noise reduction, NR_RX | NR_TX */
    int txpll;      /* TX PLL loop bandwidth, kHz: 75 (default) .. 300 */
    struct tone rx_tone, tx_tone;
    int gen;        /* +1 at each change, the threads rebuild */
    long burst_end; /* 1750 Hz until then, ms of mono_ms() */
} set = { .freq = 433500000, .lo = 300, .hi = 3000, .sq = 3, .pre = true, .de = true,
         .mic_db = 12, .txpll = 75 };
static pthread_mutex_t setl = PTHREAD_MUTEX_INITIALIZER;

/* DAPNET and APRS: FM receive with a decoder, no speaker, no transmitter */
static bool pager;
/* which decoder: DAPNET, APRS (wide channel), the digital voice modes
 * (narrow, signalling only) */
enum { DM_DAPNET, DM_APRS, DM_DMR, DM_YSF, DM_NXDN, DM_DSTAR, DM_DPMR };
static const char *const dm_name[] = { "dapnet", "aprs", "dmr", "ysf", "nxdn", "dstar", "dpmr" };
#ifdef LINHT_DATA
enum { DM_FIRST = DM_ONE, DM_LAST = DM_ONE }; /* its own mode only */
static int dmode = DM_ONE;
#if defined(LINHT_DAPNET)
static struct pocsag pg;
#elif defined(LINHT_APRS)
static struct aprs ap;
#elif defined(LINHT_DMR)
static struct dmr dm;
#elif defined(LINHT_YSF)
static struct ysf ys;
#elif defined(LINHT_NXDN)
static struct nxdn nx;
#elif defined(LINHT_DSTAR)
static struct dstar dsr;
#else
static struct dpmr dp;
#endif
#else
enum { DM_FIRST = 1, DM_LAST = 0 }; /* linht-analog: none of them */
static int dmode;
#endif

static void ev(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#ifdef LINHT_DAPNET
static void on_page(void *user, const struct pocsag_page *p)
{
    (void)user;
    ev("PAGE %u %d %d %d %s %s", p->ric, p->func, p->baud, p->errors, p->damaged ? "damaged" : "ok",
       p->text);
}
#endif

#ifdef LINHT_APRS
static void on_aprs(void *user, const struct aprs_pkt *p)
{
    char la[16] = "-", lo[16] = "-", text[300];

    (void)user;
    if (p->pos) {
        snprintf(la, sizeof(la), "%.5f", p->lat);
        snprintf(lo, sizeof(lo), "%.5f", p->lon);
    }
    if (p->object[0])
        snprintf(text, sizeof(text), "%s%s%s", p->object, p->text[0] ? " " : "", p->text);
    else
        snprintf(text, sizeof(text), "%s", p->text);
    for (char *c = text; *c; c++) /* one line */
        if (*c == '\n' || *c == '\r')
            *c = ' ';
    ev("APRS %s %s %s %s %s", p->src, la, lo, p->msg ? p->msg_to : "-", text);
    fprintf(stderr, PROG ": %s\n", p->tnc2); /* the journal */
}
#endif
#ifdef LINHT_DMR
static void on_dmr(void *user, const struct dmr_ev *e)
{
    char t[48];
    (void)user;
    switch (e->type) {
    case DMR_EV_CALL:
        ev("DMR CALL %d %d %c %u %u %s%s%s", e->slot, e->cc, e->group ? 'G' : 'P', e->src, e->dst,
           e->emergency ? "E" : "", e->encrypted ? "X" : "", e->emergency || e->encrypted ? "" : "-");
        break;
    case DMR_EV_END: ev("DMR END %d %u", e->slot, e->src); break;
    case DMR_EV_ALIAS:
        snprintf(t, sizeof(t), "%s", e->text);
        ev("DMR ALIAS %d %u %s", e->slot, e->src, t);
        break;
    case DMR_EV_GPS: ev("DMR GPS %d %u %.5f %.5f", e->slot, e->src, e->lat, e->lon); break;
    case DMR_EV_DATA:
        ev("DMR DATA %d %d %c %u %u %d", e->slot, e->cc, e->group ? 'G' : 'P', e->src, e->dst, e->opcode);
        break;
    case DMR_EV_CSBK: ev("DMR CSBK %d %d %X %u %u", e->slot, e->cc, e->opcode, e->src, e->dst); break;
    }
}

#endif
#ifdef LINHT_YSF
static void on_ysf(void *user, const struct ysf_ev *e)
{
    (void)user;
    if (e->type == YSF_EV_CALL)
        ev("YSF CALL %s %s %c %d %d", e->src, e->dst[0] ? e->dst : "-", e->group ? 'G' : 'I', e->dgid, e->dt);
    else if (e->type == YSF_EV_RPT)
        ev("YSF RPT %s %s %s", e->src, e->down[0] ? e->down : "-", e->up[0] ? e->up : "-");
    else
        ev("YSF END %s", e->src);
}

#endif
#ifdef LINHT_NXDN
static void on_nxdn(void *user, const struct nxdn_ev *e)
{
    (void)user;
    ev("NXDN %s %d %c %u %u", e->type == NXDN_EV_CALL ? "CALL" : e->type == NXDN_EV_END ? "END" : "DATA", e->ran,
       e->group ? 'G' : 'I', e->src, e->dst);
}

#endif
#ifdef LINHT_DSTAR
static void on_dstar(void *user, const struct dstar_ev *e)
{
    (void)user;
    if (e->type == DSTAR_EV_CALL)
        ev("DSTAR CALL %s %s %s %s %02X", e->my, e->your[0] ? e->your : "-", e->rpt1[0] ? e->rpt1 : "-",
           e->rpt2[0] ? e->rpt2 : "-", e->flags);
    else if (e->type == DSTAR_EV_TEXT)
        ev("DSTAR TEXT %s %s", e->my, e->text);
    else
        ev("DSTAR END %s", e->my);
}

#endif
#ifdef LINHT_DPMR
static void on_dpmr(void *user, const struct dpmr_ev *e)
{
    (void)user;
    ev("DPMR %s %s %s %d %s", e->type == DPMR_EV_CALL ? "CALL" : "END", e->called[0] ? e->called : "-",
       e->calling[0] ? e->calling : "-", e->cc, e->emergency ? "E" : "-");
}
#endif

static struct {
    float ppm, mix, att0, att1;
    float txw, scale; /* -P / "power": watts (0: -M as given), FM amplitude scale */
    int lna, pga, dac;
    bool noagc;
    float complex dc;
    const char *audio, *cal;
} rad = { .mix = -13.5f, .scale = 1, .lna = 48, .pga = 24, .audio = "plughw:AUDIO", .cal = TX_CAL };

static volatile sig_atomic_t quit;
static struct cal_tables ctab; /* Setup > Calibration (caltab.h) */
static struct rx_agc agc;
static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool rx_run, tx_run, tx_stop, tx_on;
static atomic_long beat_main, beat_tx, tx_since;
static uint32_t tx_freq;

/*
 * The loopback test (-L): the FM transmitter into the chip's own receiver,
 * nothing to the antenna. The microphone is replaced by 3 s of silence and
 * 3 s of a 1 kHz tone at 60 % of the peak deviation, the receiver (20 kHz
 * above) is saved as int32 I/Q at 125 kS/s.
 */
#define LOOP_OFS 20000
#define LOOP_S 6
static bool loop_test;
static long loop_t0;

static long long mono_ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static long now_s(void)
{
    return (long)(mono_ns() / 1000000000LL);
}

static long mono_ms(void)
{
    return (long)(mono_ns() / 1000000LL);
}

static void ev(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ev(const char *fmt, ...)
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

static int32_t full(float v)
{
    double x = (double)v * 2147483648.0;

    return x >= 2147483647.0 ? INT32_MAX : x <= -2147483648.0 ? INT32_MIN : (int32_t)x;
}

/* ---- tones ---------------------------------------------------------------- */

static uint32_t golay(uint32_t data)
{
    uint32_t cw = data & 0xfff, c = cw;

    for (int i = 0; i < 12; i++) {
        if (cw & 1)
            cw ^= 0xC75;
        cw >>= 1;
    }
    return (cw << 12) | c;
}

/* "0", "off", "88.5", "D023N", "D754I": false when it is none of them */
static bool tone_parse(const char *s, struct tone *t)
{
    memset(t, 0, sizeof(*t));
    if (!strcmp(s, "0") || !strcasecmp(s, "off") || !strcasecmp(s, "none")) {
        snprintf(t->name, sizeof(t->name), "off");
        return true;
    }
    if (s[0] == 'D' || s[0] == 'd') {
        unsigned code = 0;
        int n = 0;
        char pol = 'N';

        if (sscanf(s + 1, "%3o%n", &code, &n) != 1 || n != 3)
            return false;
        if (s[4])
            pol = (char)(s[4] & ~0x20);
        if ((pol != 'N' && pol != 'I') || (s[4] && s[5]))
            return false;
        t->kind = T_DCS;
        t->word = golay(0x800 | code);
        t->inv = pol == 'I';
        snprintf(t->name, sizeof(t->name), "D%03o%c", code, pol);
        return true;
    }
    char *e;
    double hz = strtod(s, &e);
    if (*e || hz < 60 || hz > 260)
        return false;
    t->kind = T_CTCSS;
    t->hz = (float)hz;
    snprintf(t->name, sizeof(t->name), "%.1f", hz);
    return true;
}

/* the standard CTCSS tones: a decoded tone must beat its neighbours */
static const float ctcss_std[] = {
    67.0f, 69.3f, 71.9f, 74.4f, 77.0f, 79.7f, 82.5f, 85.4f, 88.5f, 91.5f, 94.8f, 97.4f,
    100.0f, 103.5f, 107.2f, 110.9f, 114.8f, 118.8f, 123.0f, 127.3f, 131.8f, 136.5f,
    141.3f, 146.2f, 151.4f, 156.7f, 159.8f, 162.2f, 165.5f, 167.9f, 171.3f, 173.8f,
    177.3f, 179.9f, 183.5f, 186.2f, 189.9f, 192.8f, 196.6f, 199.5f, 203.5f, 206.5f,
    210.7f, 218.1f, 225.7f, 229.1f, 233.6f, 241.8f, 250.3f, 254.1f,
};
#define CTCSS_N (int)(sizeof(ctcss_std) / sizeof(ctcss_std[0]))

/* ---- small filters -------------------------------------------------------- */

struct biquad {
    float b0, b1, b2, a1, a2, z1, z2;
};

static float bq_run(struct biquad *q, float x)
{
    float y = q->b0 * x + q->z1;

    q->z1 = q->b1 * x - q->a1 * y + q->z2;
    q->z2 = q->b2 * x - q->a2 * y;
    return y;
}

/* RBJ high pass */
static void bq_highpass(struct biquad *q, double fs, double f, double Q)
{
    double w = 2 * M_PI * f / fs, c = cos(w), al = sin(w) / (2 * Q), a0 = 1 + al;

    *q = (struct biquad){ (float)((1 + c) / 2 / a0), (float)(-(1 + c) / a0), (float)((1 + c) / 2 / a0),
                          (float)(-2 * c / a0), (float)((1 - al) / a0), 0, 0 };
}

/* first order H(s) = (s / z + 1) / (s / p + 1), bilinear, scaled to gain g */
static void bq_shelf(struct biquad *q, double fs, double fz, double fp, double g)
{
    double k = 2 * fs, wz = 2 * M_PI * fz, wp = 2 * M_PI * fp;
    double b0 = k / wz + 1, b1 = -k / wz + 1, a0 = k / wp + 1, a1 = -k / wp + 1;

    *q = (struct biquad){ (float)(g * b0 / a0), (float)(g * b1 / a0), 0, (float)(a1 / a0), 0, 0, 0 };
}

/* |H(f)| of a first order shelf, to normalise it to 1 kHz */
static double shelf_gain(double f, double fz, double fp)
{
    return sqrt(1 + (f / fz) * (f / fz)) / sqrt(1 + (f / fp) * (f / fp));
}

/* 4th order Butterworth high pass at 300 Hz: the sub-audio out of the voice */
static void hp300_init(struct biquad q[2], double fs)
{
    bq_highpass(&q[0], fs, 300, 0.5412);
    bq_highpass(&q[1], fs, 300, 1.3066);
}

/* 750 us: 212 Hz, an upper corner well above the voice band keeps it stable */
#define EMPH_HZ 212.2
#define EMPH_TOP 9000.0

/* ---- receiver ------------------------------------------------------------- */

static snd_pcm_t *rf_pcm(const char *dev, snd_pcm_stream_t dir, snd_pcm_uframes_t period,
                         snd_pcm_uframes_t buffer, snd_pcm_uframes_t start)
{
    snd_pcm_t *p;
    snd_pcm_hw_params_t *hw;
    snd_pcm_sw_params_t *sw;
    unsigned rate = 96000; /* nominal, the SX1255 is the clock master */
    int r = snd_pcm_open(&p, dev, dir, 0);

    if (r < 0) {
        ev("ERR %s: %s", dev, snd_strerror(r));
        return NULL;
    }
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_sw_params_alloca(&sw);
    snd_pcm_hw_params_any(p, hw);
    if ((r = snd_pcm_hw_params_set_access(p, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
        (r = snd_pcm_hw_params_set_format(p, hw, SND_PCM_FORMAT_S32_LE)) < 0 ||
        (r = snd_pcm_hw_params_set_channels(p, hw, 2)) < 0 ||
        (r = snd_pcm_hw_params_set_rate_near(p, hw, &rate, NULL)) < 0 ||
        (r = snd_pcm_hw_params_set_period_size_near(p, hw, &period, NULL)) < 0 ||
        (r = snd_pcm_hw_params_set_buffer_size_near(p, hw, &buffer)) < 0 ||
        (r = snd_pcm_hw_params(p, hw)) < 0) {
        ev("ERR %s: %s", dev, snd_strerror(r));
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

/* the speaker, 48 kHz mono, written without waiting: its clock is not ours */
static snd_pcm_t *audio_open(snd_pcm_stream_t dir, int mode)
{
    snd_pcm_t *p;
    int e = snd_pcm_open(&p, rad.audio, dir, mode);

    if (e < 0) {
        ev("ERR %s: %s", rad.audio, snd_strerror(e));
        return NULL;
    }
    e = snd_pcm_set_params(p, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1, AUDIO_RATE,
                           1, 80000);
    if (e < 0) {
        ev("ERR %s: %s", rad.audio, snd_strerror(e));
        snd_pcm_close(p);
        return NULL;
    }
    if (dir == SND_PCM_STREAM_PLAYBACK) {
        /* playing from the first write, behind 40 ms of silence against the
         * uneven arrival of the RX blocks, not once the 80 ms buffer is full:
         * the speaker comes about 40 ms sooner */
        static const int16_t z[AUDIO_RATE / 25];
        snd_pcm_sw_params_t *sw;

        snd_pcm_sw_params_alloca(&sw);
        if (snd_pcm_sw_params_current(p, sw) == 0 &&
            snd_pcm_sw_params_set_start_threshold(p, sw, 1) == 0)
            snd_pcm_sw_params(p, sw);
        snd_pcm_writei(p, z, sizeof(z) / sizeof(z[0]));
    }
    return p;
}

struct rxdsp {
    struct dsp_cdec chan;   /* 125k -> 25k */
    double complex dc;      /* double: its step is 3e-6 of the signal */
    float complex prev;
    struct dsp_rs sub1;     /* 25k -> 5k, sub-audio */
    struct biquad sub_lp[2];
    float sub_dc;
    struct biquad de, hp[2];
    struct dsp_rs up;       /* 25k -> 48k */
    float dev;
    /* noise squelch: the second difference of the discriminator */
    float d1, d2;
    double nacc;
    int nn;
    float noise;            /* 0 strong signal ... about 1 no signal */
    double yacc;            /* the channel's energy in the block */
    int settle;             /* blocks before the squelch may open */
    bool open;
    long closing;           /* ms when it began to close, 0 not */
    /* CTCSS: Goertzel over 0.4 s at 5 kS/s, every 0.1 s */
    float hist[2000];
    int hn;
    bool tone_ok;
    int tone_hits;
    /* DCS: bit clock, 23-bit register */
    float ph, last;
    uint32_t reg;
    int dcs_run, dcs_miss;
    /* AM and SSB at NB_RATE */
    int mode;
    struct dsp_cdec nb;     /* 25k -> 8333 */
    float hil[HIL_N], bp[HIL_N];
    float qi[2 * HIL_N], qq[2 * HIL_N], qa[2 * HIL_N];
    int qn;
    float carrier, env, gain;
    int hang;
    struct dsp_rs up8;      /* 8333 -> 48k */
    double apw;             /* the audio out, for STAT */
    long apn;
};

/* the SSB audio band: a low pass at hi minus one at lo */
static void bp_build(float *h, int lo, int hi)
{
    static float a[HIL_N], b[HIL_N];

    dsp_lowpass(a, HIL_N, (float)hi / NB_RATE, 1);
    dsp_lowpass(b, HIL_N, (float)lo / NB_RATE, 1);
    for (int i = 0; i < HIL_N; i++)
        h[i] = a[i] - b[i];
}

/* Hilbert: 2 / (pi n) at odd n, Hamming window */
static void hil_build(float *h)
{
    for (int i = 0; i < HIL_N; i++) {
        int k = i - HIL_N / 2;
        float w = 0.54f - 0.46f * cosf(2 * (float)M_PI * i / (HIL_N - 1));
        h[i] = (k & 1) ? w * 2 / ((float)M_PI * k) : 0;
    }
}

static void rx_build(struct rxdsp *d, int mode, bool wide, int lo, int hi)
{
    static float ch[201], s1[101], up[48 * 32], nb[61], up8[144 * 16];

    dsp_cdec_free(&d->chan);
    dsp_rs_free(&d->sub1);
    dsp_rs_free(&d->up);
    dsp_cdec_free(&d->nb);
    dsp_rs_free(&d->up8);
    memset(d, 0, sizeof(*d));
    d->mode = mode;
    d->noise = 1;     /* no signal until measured: the squelch stays shut */
    d->settle = 10;   /* 200 ms: the first blocks of the chip can be silent */
    d->carrier = -1;  /* AM: from the first envelope, no burst at the start */
    if (mode != A_FM) {
        dsp_lowpass(ch, 201, 4500.0f / RF_RATE, 1);
        dsp_cdec_init(&d->chan, RF_RATE / IF_RATE, ch, 201);
        dsp_lowpass(nb, 61, 3600.0f / IF_RATE, 1);
        dsp_cdec_init(&d->nb, IF_RATE / NB_RATE, nb, 61);
        hil_build(d->hil);
        bp_build(d->bp, lo, hi);
        /* 8333 -> 48k: L 144, M 25, the prototype at 1.2 MHz */
        dsp_lowpass(up8, 144 * 16, 3600.0f / (NB_RATE * 144.0f), 144);
        dsp_rs_init(&d->up8, 144, 25, up8, 144 * 16);
        return;
    }
    /* Carson: 2 x (2.5 + 3) or 2 x (5 + 3) kHz */
    dsp_lowpass(ch, 201, (wide ? 8500.0f : 6000.0f) / RF_RATE, 1);
    dsp_cdec_init(&d->chan, RF_RATE / IF_RATE, ch, 201);
    dsp_lowpass(s1, 101, 800.0f / IF_RATE, 1);
    dsp_rs_init(&d->sub1, 1, IF_RATE / SUB_RATE, s1, 101);
    {
        /* 4th order low pass at 300 Hz: CTCSS and DCS, no voice */
        double w = 2 * M_PI * 300 / SUB_RATE, c = cos(w);
        const double Q[2] = { 0.5412, 1.3066 };
        for (int i = 0; i < 2; i++) {
            double al = sin(w) / (2 * Q[i]), a0 = 1 + al;
            d->sub_lp[i] = (struct biquad){ (float)((1 - c) / 2 / a0), (float)((1 - c) / a0),
                                            (float)((1 - c) / 2 / a0), (float)(-2 * c / a0),
                                            (float)((1 - al) / a0), 0, 0 };
        }
    }
    bq_shelf(&d->de, IF_RATE, EMPH_TOP, EMPH_HZ, shelf_gain(1000, EMPH_HZ, EMPH_TOP));
    hp300_init(d->hp, IF_RATE);
    /* 25k -> 48k: L 48, M 25, the prototype at 1.2 MHz, 3.6 kHz audio */
    dsp_lowpass(up, 48 * 32, 3600.0f / (IF_RATE * 48.0f), 48);
    dsp_rs_init(&d->up, 48, 25, up, 48 * 32);
    d->dev = wide ? 5000 : 2500;
}

static float goertzel(const float *x, int n, float hz, float fs)
{
    float c = 2 * cosf(2 * (float)M_PI * hz / fs), s1 = 0, s2 = 0;

    for (int i = 0; i < n; i++) {
        float s = x[i] + c * s1 - s2;
        s2 = s1;
        s1 = s;
    }
    return s1 * s1 + s2 * s2 - c * s1 * s2;
}

/* the CTCSS tone t in the last 0.4 s: the strongest standard tone near it,
 * and most of the sub-audio */
static bool ctcss_check(struct rxdsp *d, float hz)
{
    const int n = 2000;
    float buf[2000], e = 0, p, best = 0;

    for (int i = 0; i < n; i++) {
        buf[i] = d->hist[(d->hn + i) % n];
        e += buf[i] * buf[i];
    }
    p = goertzel(buf, n, hz, SUB_RATE);
    for (int i = 0; i < CTCSS_N; i++) {
        if (fabsf(ctcss_std[i] - hz) < 1.0f || fabsf(ctcss_std[i] - hz) > 12)
            continue;
        float q = goertzel(buf, n, ctcss_std[i], SUB_RATE);
        if (q > best)
            best = q;
    }
    /* a pure tone gives p = e * n / 2 */
    return e > 0 && p > 0.25f * e * n / 2 && p > 3 * best;
}

/* the 23 rotations of the word, or of its inverse: errors at most 2 */
static bool dcs_match(uint32_t reg, uint32_t word)
{
    for (int r = 0; r < 23; r++) {
        uint32_t w = ((word >> r) | (word << (23 - r))) & 0x7fffff;
        if (__builtin_popcount((reg ^ w) & 0x7fffff) <= 2)
            return true;
    }
    return false;
}

static void dcs_bit(struct rxdsp *d, float x, const struct tone *t)
{
    /* a clock of 134.4 Hz, pulled towards the zero crossings */
    float step = (float)(DCS_BPS / SUB_RATE);

    if ((x > 0) != (d->last > 0)) {
        float err = d->ph - 0.5f; /* the crossing should fall at phase 0.5 */
        d->ph -= 0.1f * err;
    }
    d->last = x;
    d->ph += step;
    if (d->ph < 1)
        return;
    d->ph -= 1; /* the middle of a bit */
    bool b = (x > 0) != t->inv;
    d->reg = ((d->reg >> 1) | ((uint32_t)b << 22)) & 0x7fffff;
    if (dcs_match(d->reg, t->word)) {
        d->dcs_miss = 0;
        if (d->dcs_run < 1000)
            d->dcs_run++;
    } else if (++d->dcs_miss > 23) {
        d->dcs_run = 0;
    }
}

/* one sample at 25 kS/s in AM or SSB: the audio, at 48 kHz, into pcm */
static void nb_sample(struct rxdsp *d, float complex y, int16_t *pcm, int *pn)
{
    float complex z;
    float a;

    if (!dsp_cdec_push(&d->nb, y, &z))
        return;
    if (d->mode == A_AM) {
        /* the envelope against the carrier: the modulation, any level, but
         * without a carrier the noise is not raised to full level */
        float e = cabsf(z);
        if (d->carrier < 0)
            d->carrier = e;
        d->carrier += 0.002f * (e - d->carrier); /* about 60 ms */
        float g = d->carrier > 1 / AM_GMAX ? 1 / d->carrier : AM_GMAX;
        a = 0.7f * (e - d->carrier) * g;
    } else {
        /* phasing: I delayed by the Hilbert FIR's delay, H{Q} */
        int n = d->qn;
        float hq = 0;
        d->qi[n] = d->qi[n + HIL_N] = crealf(z);
        d->qq[n] = d->qq[n + HIL_N] = cimagf(z);
        d->qn = (n + 1) % HIL_N;
        const float *q = &d->qq[d->qn];          /* q[0] the oldest */
        for (int k = 1; k < HIL_N; k += 2)
            hq += d->hil[k] * q[HIL_N - 1 - k];
        float i0 = d->qi[d->qn + HIL_N / 2];
        float x = d->mode == A_USB ? i0 - hq : i0 + hq;
        /* the audio band */
        d->qa[n] = d->qa[n + HIL_N] = x;
        const float *xa = &d->qa[d->qn];
        float b = 0;
        for (int k = 0; k < HIL_N; k++)
            b += d->bp[k] * xa[HIL_N - 1 - k];
        /* AGC: attack in a few samples, hold, then about 0.25 s decay */
        float m = fabsf(b);
        if (m > d->env) {
            d->env += 0.3f * (m - d->env);
            d->hang = NB_RATE * 4 / 10;
        } else if (d->hang > 0) {
            d->hang--;
        } else {
            d->env *= 0.9995f;
        }
        float g = d->env > 1e-12f ? 0.35f / d->env : SSB_GMAX;
        d->gain = g < SSB_GMAX ? g : SSB_GMAX;
        a = b * d->gain;
    }
    float o[8];
    int m = dsp_rs_push(&d->up8, a, o);
    for (int j = 0; j < m && *pn < 4096; j++) {
        float v = o[j] * 32767;
        d->apw += o[j] * o[j];
        d->apn++;
        pcm[(*pn)++] = (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
    }
}

static void *radio_rx(void *arg)
{
    static int32_t raw[2 * 1024];
    static struct rxdsp d;
    snd_pcm_t *p = rf_pcm(RF_CAPTURE, SND_PCM_STREAM_CAPTURE, 1024, 16384, 1);
    snd_pcm_t *spk = NULL;
    struct nr *nr = NULL; /* opened when it is first needed */
    bool nr_on = false, nr_was = false;
    int16_t pcm[4096];
    int pn = 0, gen = -1, fgen = -1, idle = 0;
    struct tone tone = { 0 };
    int sq = 0;
    bool de = true;
    long last = now_s();
    double pw = 0;
    long pcnt = 0;
    struct rx_meter meter;
    /* the noise measure below which the squelch opens, by level. Measured
     * against the audio S+N/N (B210, 1 kHz at 1.5 kHz deviation, 2026-12-22):
     * 0.01 17 dB, 0.03 11 dB, 0.07 10 dB, 0.25 4.5 dB, 0.38 2 dB, 0.7 below
     * 1 dB, no signal 1.1. The levels open from about 2, 3, 4.5, 6, 8, 10, 12,
     * 15 and 18 dB (they were 0.5 to 10.5 dB, and 3 opened on noise) */
    const float sq_thr[10] = { 9, 0.38f, 0.30f, 0.21f, 0.15f, 0.10f, 0.07f, 0.035f, 0.02f, 0.01f };

    (void)arg;
    rx_agc_reapply(&agc);
    if (p)
        snd_pcm_start(p);
    rx_meter_init(&meter, IF_RATE, 0); /* behind the channel filter */
    while (p && atomic_load(&rx_run)) {
        int w = snd_pcm_wait(p, 200);
        snd_pcm_sframes_t n;

        pthread_mutex_lock(&setl);
        if (set.gen != gen) {
            gen = set.gen;
            fgen = set.fgen;
            rx_build(&d, set.mode, set.wide, set.lo, set.hi);
            tone = set.rx_tone;
            sq = set.sq;
            de = set.de;
            if (d.mode != A_FM) { /* no squelch, no tones */
                d.open = d.tone_ok = true;
                tone.kind = T_NONE;
            }
        }
        if (set.fgen != fgen) {
            fgen = set.fgen;
            if (d.mode != A_FM)
                bp_build(d.bp, set.lo, set.hi);
        }
        nr_on = set.nr & NR_RX;
        uint32_t rt = set.retune, lf = set.freq;
        set.retune = 0;
        pthread_mutex_unlock(&setl);
        /* the CAL corrections for where it listens: DC, IQ imbalance (with
         * the PGA gain the AGC set) */
        const float complex cdc = cal_tab_at(&ctab.rxdc, lf),
                            ciq = cal_rx_iq(&ctab, lf, rx_agc_pga(&agc, rad.pga));
        if (rt) { /* here: this thread alone touches the chip while receiving */
            sx1255_set_rx_freq((uint32_t)llround(rt * (1.0 + rad.ppm * 1e-6)));
            ev("RX %s %u", mode_name[d.mode], rt);
        }
        if (w == 0)
            continue;
        n = w < 0 ? w : snd_pcm_readi(p, raw, 1024);
        if (n < 0) {
            if (snd_pcm_recover(p, (int)n, 1) < 0)
                break;
            snd_pcm_start(p);
            continue;
        }
        rx_level_feed(PROG, raw, (unsigned)n);
        rx_agc_poll(&agc);
        for (snd_pcm_sframes_t i = 0; i < n; i++) {
            float complex z = raw[2 * i] / 2147483648.0f + I * (raw[2 * i + 1] / 2147483648.0f), y;

            pw += crealf(z) * crealf(z) + cimagf(z) * cimagf(z);
            z = cal_iq(z - cdc, ciq);
            /* what CAL leaves of the DC (drift, gain steps), about 2.7 s. The
             * former 40 ms (2e-4) took away a carrier within a few Hz of the
             * channel: AM lost it (the audio distorted), an FM carrier sank */
            d.dc += 3e-6 * (z - d.dc);
            if (!dsp_cdec_push(&d.chan, (float complex)(z - d.dc), &y))
                continue;
            if (rx_meter_push(&meter, y))
                ev("LEV %.1f", meter.db + rx_agc_reduction(&agc));
            if (d.mode != A_FM) {
                nb_sample(&d, y, pcm, &pn);
                continue;
            }
            /* the discriminator, in units of the peak deviation */
            float f = cargf(y * conjf(d.prev)) * (IF_RATE / (2 * (float)M_PI)) / d.dev;
            d.prev = y;
            if (pager) {
                switch (dmode) {
#if defined(LINHT_DAPNET)
                case DM_DAPNET: pocsag_push(&pg, f); break;
#elif defined(LINHT_APRS)
                case DM_APRS: aprs_push(&ap, f); break;
#elif defined(LINHT_DMR)
                case DM_DMR: dmr_push(&dm, f); break;
#elif defined(LINHT_YSF)
                case DM_YSF: ysf_push(&ys, f); break;
#elif defined(LINHT_NXDN)
                case DM_NXDN: nxdn_push(&nx, f); break;
#elif defined(LINHT_DSTAR)
                case DM_DSTAR: dstar_push(&dsr, f); break;
#elif defined(LINHT_DPMR)
                case DM_DPMR: dpmr_push(&dp, f); break;
#endif
                }
            }

            /* noise: the second difference, large on noise, small on voice */
            float dd = f - 2 * d.d1 + d.d2;
            d.d2 = d.d1;
            d.d1 = f;
            d.nacc += dd * dd;
            d.yacc += crealf(y) * crealf(y) + cimagf(y) * cimagf(y);
            if (++d.nn == IF_RATE / 50) { /* 20 ms */
                /* no signal reads about 1 (measured 2026-12-05: 0.30 with 0.33,
                 * the channel filter narrows the noise), full quieting 0 */
                float ref = (float)(IF_RATE / d.dev) * (IF_RATE / d.dev) * 0.10f;
                float v = (float)(d.nacc / d.nn) / ref;
                /* a silent block (no samples yet, DC only) is no signal,
                 * not a quieted one */
                if (d.yacc / d.nn < 1e-14)
                    v = 1;
                /* light smoothing: the squelch follows the carrier within
                 * one or two blocks, the hysteresis and the tail keep it
                 * from flapping */
                d.noise += (v < d.noise ? 0.6f : 0.5f) * (v - d.noise);
                d.nacc = 0;
                d.yacc = 0;
                d.nn = 0;
                bool was = d.open;
                if (d.settle > 0)
                    d.settle--;
                else if (sq == 0)
                    d.open = true;
                else if (d.noise < sq_thr[sq]) {
                    d.open = true;
                    d.closing = 0;
                } else if (d.open && d.noise > 1.3f * sq_thr[sq]) {
                    if (!d.closing)
                        d.closing = mono_ms();
                    else if (mono_ms() - d.closing > 150) /* the tail */
                        d.open = false;
                }
                if (d.open != was)
                    ev("SQ %s", d.open ? "open" : "closed");
            }

            /* sub-audio, 5 kS/s */
            float s;
            if (dsp_rs_push(&d.sub1, f, &s)) {
                s = bq_run(&d.sub_lp[1], bq_run(&d.sub_lp[0], s));
                d.sub_dc += 2e-4f * (s - d.sub_dc); /* the carrier offset */
                s -= d.sub_dc;
                d.hist[d.hn] = s;
                d.hn = (d.hn + 1) % 2000;
                if (tone.kind == T_CTCSS && d.hn % 500 == 0) {
                    /* 0..4: on at 2, off at 0, a word of voice does not cut it */
                    bool ok = ctcss_check(&d, tone.hz);
                    d.tone_hits = ok ? (d.tone_hits < 4 ? d.tone_hits + 1 : 4)
                                     : (d.tone_hits > 0 ? d.tone_hits - 1 : 0);
                }
                if (tone.kind == T_DCS)
                    dcs_bit(&d, s, &tone);
            }
            bool tok = tone.kind == T_NONE ||
                       (tone.kind == T_CTCSS && d.tone_hits >= (d.tone_ok ? 1 : 2)) ||
                       (tone.kind == T_DCS && d.dcs_run >= 23);
            if (tok != d.tone_ok) {
                d.tone_ok = tok;
                if (tone.kind != T_NONE)
                    ev("TONE %s", tok ? "ok" : "no");
            }

            /* voice */
            float a = de ? bq_run(&d.de, f) : f;
            a = bq_run(&d.hp[1], bq_run(&d.hp[0], a));
            /* silent in the tail as well: the squelch holds open across a
             * short fade, but the noise after the carrier is not played */
            if (!(d.open && d.tone_ok) || d.closing)
                a = 0;
            float o[3];
            int m = dsp_rs_push(&d.up, a, o);
            for (int j = 0; j < m && pn < 4096; j++) {
                float v = o[j] * 0.45f * 32767;
                d.apw += (o[j] * 0.45f) * (o[j] * 0.45f);
                d.apn++;
                pcm[pn++] = (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
            }
        }
        /* the speaker: open while the squelch is, closed 1 s after */
        bool talk = d.open && d.tone_ok && !pager;
        idle = talk ? 0 : idle + 1;
        if (!spk && talk)
            spk = audio_open(SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK), nr_was = false;
        if (spk && idle > 125) { /* 1024 frames at 125k: 8 ms, 125 of them */
            snd_pcm_drop(spk);
            snd_pcm_close(spk);
            spk = NULL;
        }
        if (spk && nr_on) {
            if (!nr)
                nr = nr_open(AUDIO_RATE);
            else if (!nr_was) /* another reception, or switched on now */
                nr_reset(nr);
            if (nr)
                nr_run16(nr, pcm, pn);
        }
        nr_was = nr_on;
        if (spk) {
            snd_pcm_sframes_t wr = snd_pcm_writei(spk, pcm, (snd_pcm_uframes_t)pn);
            if (wr == -EPIPE || wr == -ESTRPIPE) {
                snd_pcm_recover(spk, (int)wr, 1);
                int16_t z[2400] = { 0 }; /* 50 ms ahead, against the next one */
                snd_pcm_writei(spk, z, 2400);
                snd_pcm_writei(spk, pcm, (snd_pcm_uframes_t)pn);
            }
        }
        pn = 0;
        pcnt += n;
        if (now_s() != last) {
            last = now_s();
            ev("STAT level %.1f noise %.2f sq %s tone %s audio %.1f",
               10 * log10(pw / (pcnt ? pcnt : 1) + 1e-15), d.mode == A_FM ? d.noise : 0,
               d.open ? "open" : "closed", tone.kind == T_NONE ? "-" : d.tone_ok ? "ok" : "no",
               10 * log10(d.apw / (d.apn ? d.apn : 1) + 1e-15));
            pw = 0;
            pcnt = 0;
            d.apw = 0;
            d.apn = 0;
        }
    }
    nr_close(nr);
    if (spk)
        snd_pcm_close(spk);
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    return NULL;
}

/* ---- transmitter ---------------------------------------------------------- */

#define MIC_N (AUDIO_RATE / 2) /* 0.5 s */
static struct {
    pthread_mutex_t lock;
    float s[MIC_N];
    int head, n;
} mic = { .lock = PTHREAD_MUTEX_INITIALIZER };
static atomic_bool mic_run;

static void *mic_thread(void *arg)
{
    snd_pcm_t *p = audio_open(SND_PCM_STREAM_CAPTURE, 0);
    int16_t b[480];

    (void)arg;
    while (p && atomic_load(&mic_run)) {
        snd_pcm_sframes_t r = snd_pcm_readi(p, b, 480);

        if (r < 0) {
            if (snd_pcm_recover(p, (int)r, 1) < 0)
                break;
            continue;
        }
        pthread_mutex_lock(&mic.lock);
        for (int i = 0; i < r; i++) {
            if (mic.n == MIC_N) { /* the clocks drift: keep the delay short */
                mic.head = (mic.head + 1) % MIC_N;
                mic.n--;
            }
            mic.s[(mic.head + mic.n++) % MIC_N] = b[i] / 32768.0f;
        }
        pthread_mutex_unlock(&mic.lock);
    }
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    return NULL;
}

static void sx_setup(uint32_t f, float mix)
{
    sx1255_reset();
    sx1255_set_rate(SX1255_RATE_125K);
    sx1255_set_rx_freq((uint32_t)llround(f * (1.0 + rad.ppm * 1e-6)));
    sx1255_set_tx_freq((uint32_t)llround(f * (1.0 + rad.ppm * 1e-6)));
    sx1255_set_lna_gain((uint8_t)rad.lna);
    sx1255_set_pga_gain((uint8_t)rad.pga);
    sx1255_set_dac_gain((int8_t)rad.dac);
    sx1255_set_mixer_gain(mix);
    sx1255_set_tx_pll_bw((uint16_t)set.txpll);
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

/* the PA on, after rf_on(..., false) */
static void pa_on(void)
{
    sx1255_enable_tx_pa(true);
    linht_ctrl_tx_rx_switch_set(true);
    linht_ctrl_pa_enable_set(true); /* board PA last */
    linht_ctrl_red_led_set(true);
}

static int rf_on(uint32_t f, float mix, bool pa)
{
    sx1255_enable_rx(false);
    sx_setup(f, mix); /* without the reset all but the first transmission are noise */
    sx1255_enable_tx(true);
    if (sx1255_wait_pll_lock(true, false, 200000) != 0) {
        sx1255_enable_tx(false);
        return -1;
    }
    atomic_store(&tx_since, now_s());
    atomic_store(&tx_on, true);
    if (loop_test) { /* the chip's driver into its receiver, the board PA off */
        sx1255_enable_tx_pa(true);
        sx1255_set_rx_freq((uint32_t)llround((f + LOOP_OFS) * (1.0 + rad.ppm * 1e-6)));
        sx1255_enable_rx(true);
        sx1255_enable_rf_loopback(true);
        return 0;
    }
    if (pa)
        pa_on();
    return 0;
}

static void *watchdog(void *arg)
{
    (void)arg;
    for (;;) {
        long t;

        usleep(500000);
        t = now_s();
        if (t - atomic_load(&beat_main) > 8 ||
            (atomic_load(&tx_on) && (t - atomic_load(&beat_tx) > 5 ||
                                      t - atomic_load(&tx_since) > TX_MAX_S + 10))) {
            linht_ctrl_pa_enable_set(false);
            linht_ctrl_tx_rx_switch_set(false);
            linht_ctrl_red_led_set(false);
            fprintf(stderr, PROG ": watchdog\n");
            _exit(3); /* linht-tx-off does the SX1255 */
        }
    }
    return NULL;
}

#define TX_CHUNK 960 /* 20 ms of audio */

/* ---- SSB transmit ---------------------------------------------------------- */

struct ssbtx {
    struct dsp_rs dec;    /* 48k -> 8333 */
    struct dsp_rs ui, uq; /* 8333 -> 125k */
    float hil[HIL_N], bp[HIL_N];
    float xa[2 * HIL_N], xb[2 * HIL_N];
    int n;
    float env;
    int hang;
    bool lsb;
    struct txcor cor;
};

static void ssbtx_init(struct ssbtx *s, bool lsb, int lo, int hi, const struct tx_cal *cal)
{
    static float dec[25 * 144], up[15 * 48];

    memset(s, 0, sizeof(*s));
    s->lsb = lsb;
    hil_build(s->hil);
    bp_build(s->bp, lo, hi);
    /* 48k -> 8333: L 25, M 144, the prototype at 1.2 MHz */
    dsp_lowpass(dec, 25 * 144, 3700.0f / (AUDIO_RATE * 25.0f), 25);
    dsp_rs_init(&s->dec, 25, 144, dec, 25 * 144);
    /* 8333 -> 125k: L 15, M 1 */
    dsp_lowpass(up, 15 * 48, 3700.0f / RF_RATE, 15);
    dsp_rs_init(&s->ui, 15, 1, up, 15 * 48);
    dsp_rs_init(&s->uq, 15, 1, up, 15 * 48);
    txcor_init(&s->cor, cal, SSB_AMP_NOCAL);
    if (!cal)
        s->cor.dc = rad.dc;
}

static void ssbtx_free(struct ssbtx *s)
{
    dsp_rs_free(&s->dec);
    dsp_rs_free(&s->ui);
    dsp_rs_free(&s->uq);
}

/* one microphone sample at 48 kHz in, the DAC values at 125 kS/s to out
 * (at most 15), returns how many */
static int ssbtx_push(struct ssbtx *s, float v, float complex *out)
{
    float x, oi[16], oq[16];
    int n = s->n;

    if (!dsp_rs_push(&s->dec, v, &x))
        return 0;
    /* the audio band */
    s->xa[n] = s->xa[n + HIL_N] = x;
    s->n = (n + 1) % HIL_N;
    const float *a = &s->xa[s->n]; /* a[0] the oldest */
    float b = 0;
    for (int k = 0; k < HIL_N; k++)
        b += s->bp[k] * a[HIL_N - 1 - k];
    /* the leveler: attack in about 2 ms, hold 0.3 s, then about 0.5 s decay */
    float m = fabsf(b);
    if (m > s->env) {
        s->env += 0.05f * (m - s->env);
        s->hang = NB_RATE * 3 / 10;
    } else if (s->hang > 0) {
        s->hang--;
    } else {
        s->env *= 0.99975f;
    }
    b *= s->env > SSB_TX_LEVEL / SSB_TX_GMAX ? SSB_TX_LEVEL / s->env : SSB_TX_GMAX;
    /* the analytic signal: the band delayed as much as the Hilbert FIR */
    s->xb[n] = s->xb[n + HIL_N] = b;
    const float *q = &s->xb[s->n];
    float h = 0;
    for (int k = 1; k < HIL_N; k += 2)
        h += s->hil[k] * q[HIL_N - 1 - k];
    float yi = q[HIL_N / 2], yq = s->lsb ? -h : h;
    float e = sqrtf(yi * yi + yq * yq);
    if (e > 1) {
        yi /= e;
        yq /= e;
    }
    int k = dsp_rs_push(&s->ui, yi, oi);
    dsp_rs_push(&s->uq, yq, oq);
    for (int j = 0; j < k; j++)
        out[j] = txcor_apply(&s->cor, oi[j] + I * oq[j]);
    return k;
}

static void *radio_tx(void *arg)
{
    static float lp[101], up[125 * 40];
    static int32_t iq[2 * (TX_CHUNK * 125 / 48 + 8)];
    struct biquad hp[2], pre;
    struct dsp_rs ip, flt;
    float dev, sub_dev, mic_g, ph_sub = 0, ph_b = 0, dcs_ph = 0;
    double ph = 0;
    int dcs_bit = 0;
    unsigned under = 0;
    struct tone tone;
    bool use_pre;
    pthread_t mt;
    bool have_mic;
    snd_pcm_t *p;
    bool ok = true;
    long last_stat = 0;
    static struct ssbtx sx;
    static float complex cq[TX_CHUNK * 125 / 48 + 32];
    struct tx_cal cal;
    bool ssb, have_cal = false, nr_on;
    struct nr *nr;
    float mix = rad.mix;
    int lo, hi;
    float complex txiq, txdc; /* CAL 5 and CAL 1 for FM, at the mixer gain used */

    (void)arg;
    atomic_store(&beat_tx, now_s());
    pthread_mutex_lock(&setl);
    ssb = set.mode == A_USB || set.mode == A_LSB;
    lo = set.lo;
    hi = set.hi;
    dev = set.wide ? 5000 : 2500;
    sub_dev = set.wide ? 600 : 350;
    mic_g = powf(10, set.mic_db / 20);
    nr_on = set.nr & NR_TX;
    tone = set.tx_tone;
    use_pre = set.pre;
    pthread_mutex_unlock(&setl);
    hp300_init(hp, AUDIO_RATE);
    bq_shelf(&pre, AUDIO_RATE, EMPH_HZ, EMPH_TOP, 1 / shelf_gain(1000, EMPH_HZ, EMPH_TOP));
    dsp_lowpass(lp, 101, 3000.0f / AUDIO_RATE, 1); /* after the clipper */
    dsp_rs_init(&flt, 1, 1, lp, 101);
    /* 48k -> 125k: L 125, M 48, the prototype at 6 MHz */
    dsp_lowpass(up, 125 * 40, 4000.0f / (AUDIO_RATE * 125.0f), 125);
    dsp_rs_init(&ip, 125, 48, up, 125 * 40);
    if (ssb) {
        /* the loopback test has no PA to correct: no DPD there */
        /* the power level's operating point (rf: tx_levels_lin, a tx_cal
         * entry with its DPD), else TETRA's */
        float smix = SSB_MIX, samp = SSB_AMP;
        if (rad.txw > 0)
            cal_txlev_lin(&ctab, rad.txw, &smix, &samp);
        have_cal = !loop_test && tx_cal_load(rad.cal, smix, samp, &cal);
        if (have_cal)
            mix = smix;
        else if (!loop_test)
            ev("ERR no TX calibration for SSB: %.0f %% of full scale, no DPD",
               SSB_AMP_NOCAL * 100);
        ssbtx_init(&sx, set.mode == A_LSB, lo, hi, have_cal ? &cal : NULL);
        /* CAL 5 and CAL 1 at the mixer gain used, in txcor_apply */
        sx.cor.iq = cal_tx_iq(&ctab, tx_freq, mix);
        sx.cor.dc = cal_tx_dc(&ctab, mix, sx.cor.dc);
    }
    txiq = cal_tx_iq(&ctab, tx_freq, mix);
    txdc = cal_tx_dc(&ctab, mix, rad.dc);

    nr = nr_on && !loop_test ? nr_open(AUDIO_RATE) : NULL;
    mic.n = mic.head = 0;
    atomic_store(&mic_run, true);
    have_mic = pthread_create(&mt, NULL, mic_thread, NULL) == 0;
    p = rf_pcm(RF_PLAYBACK, SND_PCM_STREAM_PLAYBACK, 1024, 8192, 4096);
    if (!p || rf_on(tx_freq, mix, !ssb) != 0) {
        ev("ERR transmitter");
        ok = false;
    }
    if (ok && ssb && !loop_test) {
        /* without samples there is no LO correction, and the carrier is
         * nearly as strong as the signal: first silence with the correction
         * in it, then the PA */
        static int32_t lead[2 * 4096];
        const float complex z = txcor_apply(&sx.cor, 0);
        for (int i = 0; i < 4096; i++) {
            lead[2 * i] = full(crealf(z));
            lead[2 * i + 1] = full(cimagf(z));
        }
        ok = snd_pcm_writei(p, lead, 4096) == 4096;
        usleep(8000);
        if (ok)
            pa_on();
        else
            ev("ERR transmitter");
    }
    if (ok)
        ev("TX on %u", tx_freq);
    while (ok && !atomic_load(&tx_stop) && !quit) {
        float a[TX_CHUNK];
        int got;
        long burst;

        atomic_store(&beat_tx, now_s());
        if (now_s() != last_stat) {
            last_stat = now_s();
            ev("STAT tx %ld s", last_stat - atomic_load(&tx_since));
        }
        pthread_mutex_lock(&setl);
        burst = set.burst_end;
        pthread_mutex_unlock(&setl);
        pthread_mutex_lock(&mic.lock);
        while (mic.n > 4 * TX_CHUNK) { /* the clocks drift: keep the delay short */
            mic.head = (mic.head + 1) % MIC_N;
            mic.n--;
        }
        got = mic.n < TX_CHUNK ? mic.n : TX_CHUNK;
        for (int i = 0; i < got; i++)
            a[i] = mic.s[(mic.head + i) % MIC_N];
        mic.head = (mic.head + got) % MIC_N;
        mic.n -= got;
        pthread_mutex_unlock(&mic.lock);
        for (int i = got; i < TX_CHUNK; i++)
            a[i] = 0;
        if (nr) { /* at the level that it was trained for, not the one of the microphone */
            for (int i = 0; i < TX_CHUNK; i++)
                a[i] *= mic_g;
            nr_run(nr, a, TX_CHUNK);
            for (int i = 0; i < TX_CHUNK; i++)
                a[i] /= mic_g;
        }
        if (loop_test) { /* silence, then the tone at 60 % deviation */
            static double tph;
            bool tone_on = mono_ms() - loop_t0 >= 3000;
            for (int i = 0; i < TX_CHUNK; i++) {
                a[i] = tone_on ? (float)(0.6 * sin(tph) / powf(10, set.mic_db / 20)) : 0;
                tph += 2 * M_PI * 1000 / AUDIO_RATE;
            }
        }

        int k = 0;
        bool bursting = mono_ms() < burst;
        if (ssb) {
            int nq = 0;
            for (int i = 0; i < TX_CHUNK; i++) {
                /* burst: 1750 Hz instead of the microphone, a tune tone (the
                 * leveler holds it at SSB_TX_LEVEL of the peak) */
                float v = a[i] * mic_g;
                if (bursting) {
                    v = 0.3f * sinf(ph_b);
                    ph_b += 2 * (float)M_PI * 1750 / AUDIO_RATE;
                    if (ph_b > (float)M_PI)
                        ph_b -= 2 * (float)M_PI;
                }
                nq += ssbtx_push(&sx, bq_run(&hp[1], bq_run(&hp[0], v)), &cq[nq]);
            }
            for (k = 0; k < nq; k++) {
                iq[2 * k] = full(crealf(cq[k]));
                iq[2 * k + 1] = full(cimagf(cq[k]));
            }
        }
        for (int i = 0; i < TX_CHUNK && !ssb; i++) {
            float v = bq_run(&hp[1], bq_run(&hp[0], a[i] * mic_g));
            if (use_pre)
                v = bq_run(&pre, v);
            /* the voice may use what the sub-audio leaves */
            float lim = 1 - sub_dev / dev;
            v = v > lim ? lim : v < -lim ? -lim : v;
            float y;
            dsp_rs_push(&flt, v, &y);
            if (bursting) {
                y = 0.6f * sinf(ph_b);
                ph_b += 2 * (float)M_PI * 1750 / AUDIO_RATE;
                if (ph_b > (float)M_PI)
                    ph_b -= 2 * (float)M_PI;
            }
            float hz = y * dev;
            if (tone.kind == T_CTCSS) {
                hz += sub_dev * sinf(ph_sub);
                ph_sub += 2 * (float)M_PI * tone.hz / AUDIO_RATE;
                if (ph_sub > (float)M_PI)
                    ph_sub -= 2 * (float)M_PI;
            } else if (tone.kind == T_DCS) {
                bool b = (tone.word >> dcs_bit) & 1;
                hz += (b != tone.inv ? sub_dev : -sub_dev);
                dcs_ph += (float)(DCS_BPS / AUDIO_RATE);
                if (dcs_ph >= 1) {
                    dcs_ph -= 1;
                    dcs_bit = (dcs_bit + 1) % 23;
                }
            }
            float o[4];
            int m = dsp_rs_push(&ip, hz, o);
            for (int j = 0; j < m; j++) {
                ph += 2 * M_PI * o[j] / RF_RATE;
                if (ph > M_PI)
                    ph -= 2 * M_PI;
                else if (ph < -M_PI)
                    ph += 2 * M_PI;
                /* the IQ correction (CAL 5), then the LO leakage */
                float complex c = 0.5f * rad.scale * cexpf(I * (float)ph); /* the power level */
                c = cal_iq(c, txiq) + txdc;
                iq[2 * k] = full(crealf(c));
                iq[2 * k + 1] = full(cimagf(c));
                k++;
            }
        }
        for (int done = 0; done < k && ok;) {
            snd_pcm_sframes_t w = snd_pcm_writei(p, &iq[2 * done], (snd_pcm_uframes_t)(k - done));
            if (w < 0) {
                under++;
                if (snd_pcm_recover(p, (int)w, 1) < 0)
                    ok = false;
                continue;
            }
            done += (int)w;
        }
    }
    /* what is still in the buffer goes out before the PA is off */
    for (int i = 0; ok && p && !quit && i < 60; i++) {
        snd_pcm_sframes_t left;

        if (snd_pcm_state(p) != SND_PCM_STATE_RUNNING || snd_pcm_delay(p, &left) < 0 || left < 300)
            break;
        usleep(3000);
    }
    rf_off();
    if (have_mic) {
        atomic_store(&mic_run, false);
        pthread_join(mt, NULL);
    }
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    nr_close(nr);
    dsp_rs_free(&ip);
    dsp_rs_free(&flt);
    if (ssb)
        ssbtx_free(&sx);
    ev("TX off, underruns %u%s", under, ok ? "" : " FAILED");
    atomic_store(&tx_run, false);
    return NULL;
}

/* ---- control -------------------------------------------------------------- */

static pthread_t rx_t, tx_t;
static bool rx_active, tx_active;

static void radio_rx_start(void)
{
    pthread_mutex_lock(&setl);
    uint32_t f = set.freq;
    int m = set.mode;
    set.gen++; /* the receiver starts afresh */
    set.retune = 0;
    pthread_mutex_unlock(&setl);
    sx_setup(f, rad.mix);
    sx1255_enable_rx(true);
    atomic_store(&rx_run, true);
    rx_active = pthread_create(&rx_t, NULL, radio_rx, NULL) == 0;
    ev("RX %s %u", mode_name[m], f);
}

static void radio_rx_stop(void)
{
    atomic_store(&rx_run, false);
    if (rx_active)
        pthread_join(rx_t, NULL);
    rx_active = false;
}

static void say_settings(void)
{
    pthread_mutex_lock(&setl);
    ev("SET mode %s freq %u shift %d bw %s sq %d pre %d de %d rxtone %s txtone %s lo %d hi %d "
       "mic %.0f", mode_name[set.mode], set.freq, set.shift, set.wide ? "25" : "12.5", set.sq,
       set.pre, set.de, set.rx_tone.name, set.tx_tone.name, set.lo, set.hi, set.mic_db);
    pthread_mutex_unlock(&setl);
}

static bool radio_command(char *line)
{
    float fv;
    unsigned v;
    int i;
    char s[16];
    struct tone t;

    if (sscanf(line, "ptt %u", &v) == 1) {
        if (v && set.mode == A_AM) {
            ev("ERR no TX in AM");
            return true;
        }
        if (v && pager) {
            ev("ERR no TX in %s", dm_name[dmode]);
            return true;
        }
        if (v && !tx_active) {
            pthread_mutex_lock(&setl);
            long f = (long)set.freq + (set.mode == A_FM ? set.shift : 0);
            pthread_mutex_unlock(&setl);
            if (f < F_MIN_TX || f > F_MAX_TX) {
                ev("ERR TX only %u-%u MHz", F_MIN_TX / 1000000, F_MAX_TX / 1000000);
                return true;
            }
            tx_freq = (uint32_t)f;
            radio_rx_stop();
            atomic_store(&tx_stop, false);
            atomic_store(&tx_run, true);
            tx_active = pthread_create(&tx_t, NULL, radio_tx, NULL) == 0;
            if (!tx_active) {
                atomic_store(&tx_run, false);
                radio_rx_start();
            }
        } else if (!v) {
            atomic_store(&tx_stop, true);
        }
    } else if (sscanf(line, "freq %u", &v) == 1) {
        /* retuned in place by the receiver, no gap (Doppler steps) */
        if (v < F_MIN || v > F_MAX || tx_active) {
            ev("ERR freq");
        } else {
            pthread_mutex_lock(&setl);
            set.freq = v;
            set.retune = v;
            pthread_mutex_unlock(&setl);
        }
    } else if (sscanf(line, "mode %15s", s) == 1) {
        int m = -1;
        for (int k = 0; k < 4; k++)
            if (!strcmp(s, mode_name[k]))
                m = k;
        if (m < 0 || tx_active || pager) {
            ev("ERR mode %s", s);
            return true;
        }
        pthread_mutex_lock(&setl);
        set.mode = m;
        set.gen++;
        pthread_mutex_unlock(&setl);
        say_settings();
    } else if (sscanf(line, "lo %d", &i) == 1 || sscanf(line, "hi %d", &i) == 1) {
        pthread_mutex_lock(&setl);
        if (line[0] == 'l' && i >= 50 && i <= set.hi - 100)
            set.lo = i;
        else if (line[0] == 'h' && i <= 3500 && i >= set.lo + 100)
            set.hi = i;
        set.fgen++;
        pthread_mutex_unlock(&setl);
    } else if (sscanf(line, "power %f", &fv) == 1) {
        /* a transmit power level (caltab.h tx_levels), from the next PTT */
        float m, sc;
        if (cal_txlev(&ctab, fv, &m, &sc)) {
            rad.txw = fv;
            rad.mix = m;
            rad.scale = sc;
            ev("SET power %.1f W mixer %.1f scale %.3f", (double)fv, (double)m, (double)sc);
        }
    } else if (sscanf(line, "shift %d", &i) == 1) {
        pthread_mutex_lock(&setl);
        set.shift = i;
        pthread_mutex_unlock(&setl);
        say_settings();
    } else if (sscanf(line, "bw %15s", s) == 1) {
        pthread_mutex_lock(&setl);
        set.wide = atof(s) > 20 || (pager && dmode <= DM_APRS); /* DAPNET: 25 kHz, POCSAG deviates 4.5 kHz, APRS too */
        set.gen++;
        pthread_mutex_unlock(&setl);
        say_settings();
    } else if (sscanf(line, "sq %d", &i) == 1 && i >= 0 && i <= 9) {
        pthread_mutex_lock(&setl);
        set.sq = i;
        set.gen++;
        pthread_mutex_unlock(&setl);
        say_settings();
    } else if (sscanf(line, "pre %u", &v) == 1) {
        pthread_mutex_lock(&setl);
        set.pre = v;
        pthread_mutex_unlock(&setl);
        say_settings();
    } else if (sscanf(line, "de %u", &v) == 1) {
        pthread_mutex_lock(&setl);
        set.de = v;
        set.gen++;
        pthread_mutex_unlock(&setl);
        say_settings();
    } else if (sscanf(line, "rxtone %15s", s) == 1 || sscanf(line, "txtone %15s", s) == 1) {
        if (!tone_parse(s, &t)) {
            ev("ERR tone %s", s);
            return true;
        }
        pthread_mutex_lock(&setl);
        if (line[0] == 'r') {
            set.rx_tone = t;
            set.gen++;
        } else {
            set.tx_tone = t;
        }
        pthread_mutex_unlock(&setl);
        say_settings();
    } else if (sscanf(line, "txpll %d", &i) == 1 && (i == 75 || i == 150 || i == 225 || i == 300)) {
        pthread_mutex_lock(&setl); /* from the next transmission on (a test) */
        set.txpll = i;
        pthread_mutex_unlock(&setl);
        ev("SET txpll %d", i);
    } else if (sscanf(line, "mic %d", &i) == 1 && i >= 0 && i <= 30) {
        pthread_mutex_lock(&setl); /* from the next transmission on */
        set.mic_db = (float)i;
        pthread_mutex_unlock(&setl);
        say_settings();
    } else if (sscanf(line, "nr %u", &v) == 1 && v <= 3) {
        pthread_mutex_lock(&setl); /* RX at once, TX from the next transmission on */
        set.nr = (int)v;
        pthread_mutex_unlock(&setl);
        ev("SET nr %u", v);
    } else if (sscanf(line, "burst %u", &v) == 1) {
        pthread_mutex_lock(&setl);
        set.burst_end = mono_ms() + (v > 3000 ? 3000 : (long)v);
        pthread_mutex_unlock(&setl);
    } else if (!strncmp(line, "quit", 4)) {
        return false;
    } else {
        ev("ERR %s", line);
    }
    return true;
}

static int radio(void)
{
    char buf[1024];
    size_t len = 0;
    bool go = true;
    pthread_t wt;

    if (sx1255_init(SPI_DEV, GPIO_CHIP, SX_RST_PIN) != 0) {
        ev("ERR SX1255");
        return 1;
    }
    sx_setup(set.freq, rad.mix);
    rf_off();
    if (linht_ctrl_atten_init() == 0) {
        linht_ctrl_atten_set(1, rad.att0);
        linht_ctrl_atten_set(2, rad.att1);
    }
    rx_agc_init(&agc, !rad.noagc, rad.lna, rad.pga, rad.att0, rad.att1);
    atomic_store(&beat_main, now_s());
    if (pthread_create(&wt, NULL, watchdog, NULL) != 0) {
        ev("ERR threads");
        rf_off();
        return 1;
    }
    say_settings();
    radio_rx_start();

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
                go = radio_command(buf);
                len -= (size_t)(nl + 1 - buf);
                memmove(buf, nl + 1, len + 1);
            }
            if (len == sizeof(buf) - 1)
                len = 0;
        }
        if (tx_active && atomic_load(&tx_on) && now_s() - atomic_load(&tx_since) >= TX_MAX_S &&
            !atomic_load(&tx_stop)) {
            ev("ERR TX limit %d s", TX_MAX_S);
            atomic_store(&tx_stop, true);
        }
        if (tx_active && !atomic_load(&tx_run)) {
            pthread_join(tx_t, NULL);
            tx_active = false;
            if (!quit)
                radio_rx_start();
        }
    }

    radio_rx_stop();
    if (tx_active) {
        atomic_store(&tx_stop, true);
        pthread_join(tx_t, NULL);
    }
    rf_off();
    sx1255_enable_rx(false);
    sx1255_cleanup();
    linht_ctrl_atten_cleanup();
    return 0;
}

static void *loop_capture(void *arg)
{
    FILE *f = arg;
    static int32_t raw[2 * 1024];
    snd_pcm_t *p = rf_pcm(RF_CAPTURE, SND_PCM_STREAM_CAPTURE, 1024, 16384, 1);

    if (p)
        snd_pcm_start(p);
    while (p && mono_ms() - loop_t0 < LOOP_S * 1000 + 300) {
        snd_pcm_sframes_t n = snd_pcm_readi(p, raw, 1024);
        if (n < 0) {
            if (snd_pcm_recover(p, (int)n, 1) < 0)
                break;
            snd_pcm_start(p);
            continue;
        }
        fwrite(raw, 8, (size_t)n, f);
    }
    if (p)
        snd_pcm_close(p);
    return NULL;
}

static int loop(const char *path)
{
    FILE *f = fopen(path, "wb");
    pthread_t c;

    if (!f || sx1255_init(SPI_DEV, GPIO_CHIP, SX_RST_PIN) != 0) {
        ev("ERR %s", f ? "SX1255" : path);
        return 1;
    }
    linht_ctrl_pa_enable_set(false); /* nothing to the antenna */
    linht_ctrl_tx_rx_switch_set(false);
    loop_test = true;
    tx_freq = set.freq;
    set.tx_tone.kind = T_NONE;
    loop_t0 = mono_ms();
    atomic_store(&tx_stop, false);
    atomic_store(&tx_run, true);
    if (pthread_create(&tx_t, NULL, radio_tx, NULL) != 0)
        return 1;
    usleep(300000); /* the transmitter up first */
    loop_t0 = mono_ms();
    pthread_create(&c, NULL, loop_capture, f);
    pthread_join(c, NULL);
    atomic_store(&tx_stop, true);
    pthread_join(tx_t, NULL);
    sx1255_enable_rf_loopback(false);
    sx1255_enable_rx(false);
    rf_off();
    sx1255_cleanup();
    fclose(f);
    ev("LOOP %s: %s, %d s at 125 kS/s, RX %+d Hz, silence 0-3 s, 1 kHz at 60 %% 3-6 s%s", path,
       mode_name[set.mode], LOOP_S, LOOP_OFS,
       set.mode == A_FM ? (set.wide ? ", dev 5 kHz" : ", dev 2.5 kHz") : "");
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
            "usage: %s [-m MODE] [-f HZ] [-w LO:HI] [-s SHIFT] [-b 12.5|25] [-q SQ] [-r TONE]\n"
            "          [-t TONE] [-e EMPH]\n"
            "          [-g MIC_DB] [-n NR] [-x PPM] [-l LNA] [-p PGA] [-A ATT0:ATT1] [-M MIX] [-d DAC]\n"
            "          [-o DC] [-a AUDIO] [-C TX_CAL] [-G]\n"
#ifdef LINHT_DATA
            "  -m  its own mode only (the default, the name of the program after linht-):\n"
            "      dapnet PAGE, aprs APRS, dmr DMR, ysf YSF, nxdn NXDN, dstar DSTAR or dpmr\n"
            "      DPMR lines, no voice, no speaker, no transmit\n"
#else
            "  -m  fm, am, usb or lsb, transmit in fm, usb and lsb\n"
#endif
            "  -L  loopback test of the transmitter (FM, USB or LSB) into the chip's\n"
            "      receiver, nothing to the antenna: the I/Q to FILE (silence 3 s, 1 kHz\n"
            "      at 60 %% 3 s)\n"
            "  -n  noise reduction: 1 the received sound, 2 the microphone, 3 both\n"
            "  -C  TX calibration for SSB (" TX_CAL ")\n"
            "  -f  receive frequency, Hz; -s transmit shift, Hz (TX = RX + shift)\n"
            "  -w  SSB audio band, Hz (300:3000)\n"
            "  -b  channel, 12.5 or 25 kHz (2.5 or 5 kHz deviation)\n"
            "  -q  squelch, 0 open, 1 to 9 tighter (3)\n"
            "  -r  receive tone, -t transmit tone: 0, a CTCSS tone (88.5), a DCS\n"
            "      code (D023N, D023I)\n"
            "  -e  emphasis: 0 none, 1 pre-emphasis (TX), 2 de-emphasis (RX), 3 both (3)\n"
            "  -g  microphone gain, dB (12)\n"
            "  -x  frequency correction, ppm; -l -p -A receive gains and attenuators;\n"
            "      -M -d mixer and DAC gain; -o transmitter DC correction (0.04+0.03j);\n"
            "      -P a power level in W (0.1 0.2 0.5 1 2 5, rf: tx_levels): mixer and FM\n"
            "      amplitude from it, -M ignored (stdin: power W)\n"
            "      -G no receive AGC; -a microphone and speaker (plughw:AUDIO)\n"
            "stdin: ptt 1|0, freq HZ, mode MODE, lo HZ, hi HZ, shift HZ, bw 12.5|25, sq N,\n"
            "       pre 0|1, de 0|1, rxtone TONE, txtone TONE, mic DB, burst MS (1750 Hz while\n"
            "       transmitting, in SSB a tune tone at 0.6 of the peak), quit\n"
            "stdout: RX MODE HZ, SET ..., STAT level DB noise N sq open|closed tone ok|no|-\n"
            "        audio DB,\n"
            "        LEV DB (the channel at the input, 10 a second),\n"
            "        SQ open|closed, TONE ok|no, TX on HZ, STAT tx N s, TX off, ERR ...\n",
            p);
}

int main(int argc, char **argv)
{
    int c, e;

    tone_parse("0", &set.rx_tone);
    tone_parse("0", &set.tx_tone);
    const char *loop_path = NULL;

    while ((c = getopt(argc, argv, "L:m:w:f:s:b:q:r:t:e:g:n:x:l:p:A:M:P:d:o:a:C:Gh")) != -1) {
        switch (c) {
        case 'L': loop_path = optarg; break;
        case 'm':
            set.mode = -1;
#ifndef LINHT_DATA
            for (int k = 0; k < 4; k++)
                if (!strcmp(optarg, mode_name[k]))
                    set.mode = k;
#endif
            for (int k = DM_FIRST; k <= DM_LAST; k++) /* this program's own */
                if (!strcmp(optarg, dm_name[k])) {
                    set.mode = A_FM;
                    pager = true;
                    dmode = k;
                }
            if (set.mode < 0) {
                fprintf(stderr, PROG ": bad mode %s\n", optarg);
                return 1;
            }
            break;
        case 'w':
            if (sscanf(optarg, "%d:%d", &set.lo, &set.hi) != 2 || set.lo < 50 || set.hi > 3500 ||
                set.hi < set.lo + 100) {
                fprintf(stderr, PROG ": bad band %s\n", optarg);
                return 1;
            }
            break;
        case 'f': set.freq = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 's': set.shift = atoi(optarg); break;
        case 'b': set.wide = atof(optarg) > 20; break;
        case 'q': set.sq = atoi(optarg) < 0 ? 0 : atoi(optarg) > 9 ? 9 : atoi(optarg); break;
        case 'r':
        case 't':
            if (!tone_parse(optarg, c == 'r' ? &set.rx_tone : &set.tx_tone)) {
                fprintf(stderr, PROG ": bad tone %s\n", optarg);
                return 1;
            }
            break;
        case 'e':
            e = atoi(optarg);
            set.pre = e & 1;
            set.de = (e & 2) != 0;
            break;
        case 'g': set.mic_db = (float)atof(optarg); break;
        case 'n': set.nr = atoi(optarg) & 3; break;
        case 'x': rad.ppm = (float)atof(optarg); break;
        case 'l': rad.lna = atoi(optarg); break;
        case 'p': rad.pga = atoi(optarg); break;
        case 'A': sscanf(optarg, "%f:%f", &rad.att0, &rad.att1); break;
        case 'M': rad.mix = (float)atof(optarg); break;
        case 'P': rad.txw = (float)atof(optarg); break;
        case 'd': rad.dac = atoi(optarg); break;
        case 'o': {
            float re = 0, im = 0;
            if (sscanf(optarg, "%f%fj", &re, &im) >= 1)
                rad.dc = re + im * I;
            break;
        }
        case 'a': rad.audio = optarg; break;
        case 'C': rad.cal = optarg; break;
        case 'G': rad.noagc = true; break;
        default: usage(argv[0]); return c == 'h' ? 0 : 1;
        }
    }
    if (set.freq < F_MIN || set.freq > F_MAX) {
        usage(argv[0]);
        return 1;
    }
#ifdef LINHT_DATA
    pager = true; /* receive only, no speaker: signalling */
    set.mode = A_FM;
#endif
    if (pager) {
        set.wide = dmode <= DM_APRS; /* the digital voice modes: 12.5 kHz (or 6.25) channels */
#if defined(LINHT_DAPNET)
        pocsag_init(&pg, IF_RATE, on_page, NULL);
#elif defined(LINHT_APRS)
        aprs_init(&ap, IF_RATE, on_aprs, NULL);
#elif defined(LINHT_DMR)
        dmr_init(&dm, IF_RATE, on_dmr, NULL);
#elif defined(LINHT_YSF)
        ysf_init(&ys, IF_RATE, on_ysf, NULL);
#elif defined(LINHT_NXDN)
        nxdn_init(&nx, IF_RATE, on_nxdn, NULL);
#elif defined(LINHT_DSTAR)
        dstar_init(&dsr, IF_RATE, on_dstar, NULL);
#elif defined(LINHT_DPMR)
        dpmr_init(&dp, IF_RATE, on_dpmr, NULL);
#endif
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    cal_tables_load(&ctab, NULL); /* none: no correction */
    if (rad.txw > 0 && !cal_txlev(&ctab, rad.txw, &rad.mix, &rad.scale))
        rad.txw = 0;
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);
    if (loop_path)
        return loop(loop_path);
    return radio();
}
