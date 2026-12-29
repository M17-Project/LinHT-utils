/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-digital: the receive-only data and digital voice modes of the
 * LinHT, built once per program (Makefile) with LINHT_DAPNET, LINHT_APRS,
 * LINHT_DMR, LINHT_YSF, LINHT_NXDN, LINHT_DSTAR or LINHT_DPMR: linht-dapnet,
 * linht-aprs, linht-dmr, linht-ysf, linht-nxdn, linht-dstar and linht-dpmr.
 * Each is the FM receiver of linht-analog (../linht-analog/rx.c: the chip,
 * the AGC, CAL, the channel, the discriminator, the noise squelch) with that
 * mode's decoder on the discriminator. No speaker, no transmitter. Run by
 * linht-menu like linht-analog: it owns the SX1255 and hw:SX1255.
 * stdin: freq HZ, quit. The other commands of linht-analog (bw, sq, power,
 * nr, ...) are taken and do nothing, ptt 1 gives ERR.
 * stdout: RX fm HZ, SET ..., LEV DB (10 a second), SQ open|closed, STAT
 * level DB noise N sq open|closed tone - audio -150.0 (once a second, as
 * linht-analog's), ERR ..., and the lines of the mode:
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
 */
#include <alsa/asoundlib.h>
#include <complex.h>
#include <errno.h>
#include <getopt.h>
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
#include <sx1255.h>
#include <unistd.h>

#include "../linht-analog/rx.h"
#include "../rxagc/rx_meter.h"

#if defined(LINHT_DAPNET)
#define PROG "linht-dapnet"
#define MODE "dapnet"
#define WIDE true /* POCSAG deviates 4.5 kHz: a 25 kHz channel */
#include "pocsag.h"
#elif defined(LINHT_APRS)
#define PROG "linht-aprs"
#define MODE "aprs"
#define WIDE true /* APRS is often set up that way too */
#include "aprs.h"
#elif defined(LINHT_DMR)
#define PROG "linht-dmr"
#define MODE "dmr"
#define WIDE false /* the digital voice modes: 12.5 kHz (or 6.25) channels */
#include "dmr.h"
#elif defined(LINHT_YSF)
#define PROG "linht-ysf"
#define MODE "ysf"
#define WIDE false
#include "ysf.h"
#elif defined(LINHT_NXDN)
#define PROG "linht-nxdn"
#define MODE "nxdn"
#define WIDE false
#include "nxdn.h"
#elif defined(LINHT_DSTAR)
#define PROG "linht-dstar"
#define MODE "dstar"
#define WIDE false
#include "dstar.h"
#elif defined(LINHT_DPMR)
#define PROG "linht-dpmr"
#define MODE "dpmr"
#define WIDE false
#include "dpmr.h"
#else
#error "build with one of LINHT_DAPNET, LINHT_APRS, LINHT_DMR, LINHT_YSF, LINHT_NXDN, LINHT_DSTAR, LINHT_DPMR"
#endif

#define ev rx_ev
#define IF_RATE RX_IF_RATE

/* the decoder of the mode */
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

/* a discriminator sample to the decoder */
static void decode(float f)
{
#if defined(LINHT_DAPNET)
    pocsag_push(&pg, f);
#elif defined(LINHT_APRS)
    aprs_push(&ap, f);
#elif defined(LINHT_DMR)
    dmr_push(&dm, f);
#elif defined(LINHT_YSF)
    ysf_push(&ys, f);
#elif defined(LINHT_NXDN)
    nxdn_push(&nx, f);
#elif defined(LINHT_DSTAR)
    dstar_push(&dsr, f);
#else
    dpmr_push(&dp, f);
#endif
}

static void decoder_init(void)
{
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
#else
    dpmr_init(&dp, IF_RATE, on_dpmr, NULL);
#endif
}

/* ---- the receiver ------------------------------------------------------- */

static struct rx_radio rr = { .lna = 48, .pga = 24 };
static struct cal_tables ctab; /* Setup > Calibration (caltab.h) */
static struct rx_agc agc;
static struct {
    uint32_t freq, retune; /* retune: a new frequency for the receiver, 0 none */
    int sq;                /* the noise squelch, 0 open, 1..9 tighter */
} set = { .freq = 433500000, .sq = 3 };
static pthread_mutex_t setl = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t quit;
static atomic_bool rx_run;
static atomic_long beat_main;

static long now_s(void)
{
    return (long)(rx_mono_ns() / 1000000000LL);
}

static void *radio_rx(void *arg)
{
    static float complex z[RX_BLOCK];
    static struct rx_front fr;
    struct dsp_cdec chan = { 0 };
    struct rx_meter meter;
    struct rx_sq sq;
    float complex prev = 0;
    const float dev = WIDE ? 5000 : 2500; /* the peak deviation of the channel */
    long last = now_s();

    (void)arg;
    rx_agc_reapply(&agc);
    if (rx_front_open(&fr) < 0)
        return NULL;
    rx_fm_channel(&chan, WIDE);
    rx_sq_init(&sq);
    rx_meter_init(&meter, IF_RATE, 0); /* behind the channel filter */
    while (atomic_load(&rx_run)) {
        pthread_mutex_lock(&setl);
        uint32_t rt = set.retune, lf = set.freq;
        int level = set.sq;
        set.retune = 0;
        pthread_mutex_unlock(&setl);
        if (rt) { /* here: this thread alone touches the chip while receiving */
            rx_tune(&rr, rt);
            ev("RX fm %u", rt);
        }
        int n = rx_front_read(&fr, &agc, &ctab, rr.pga, lf, PROG, z);
        if (n < 0)
            break;
        for (int i = 0; i < n; i++) {
            float complex y;
            if (!dsp_cdec_push(&chan, z[i], &y))
                continue;
            if (rx_meter_push(&meter, y))
                ev("LEV %.1f", meter.db + rx_agc_reduction(&agc));
            float f = rx_disc(y, &prev, dev);
            decode(f);
            if (rx_sq_push(&sq, f, y, dev, level))
                ev("SQ %s", sq.open ? "open" : "closed");
        }
        if (now_s() != last) {
            last = now_s();
            ev("STAT level %.1f noise %.2f sq %s tone - audio -150.0", rx_front_level(&fr), sq.noise,
               sq.open ? "open" : "closed");
        }
    }
    dsp_cdec_free(&chan);
    rx_front_close(&fr);
    return NULL;
}

/* ---- control ------------------------------------------------------------ */

/* the commands of linht-analog this one takes without doing anything */
static const char *const ignored[] = { "mode ", "lo ", "hi ", "power ", "shift ", "bw ", "pre ", "de ",
                                       "rxtone ", "txtone ", "txpll ", "mic ", "nr ", "burst " };

static bool command(char *line)
{
    unsigned v;
    int i;

    if (sscanf(line, "ptt %u", &v) == 1) {
        if (v)
            ev("ERR no TX in " MODE);
    } else if (sscanf(line, "freq %u", &v) == 1) {
        /* retuned in place by the receiver, no gap (Doppler steps) */
        if (v < RX_F_MIN || v > RX_F_MAX) {
            ev("ERR freq");
        } else {
            pthread_mutex_lock(&setl);
            set.freq = v;
            set.retune = v;
            pthread_mutex_unlock(&setl);
        }
    } else if (sscanf(line, "sq %d", &i) == 1 && i >= 0 && i <= 9) {
        pthread_mutex_lock(&setl);
        set.sq = i;
        pthread_mutex_unlock(&setl);
    } else if (!strncmp(line, "quit", 4)) {
        return false;
    } else {
        for (size_t k = 0; k < sizeof(ignored) / sizeof(ignored[0]); k++)
            if (!strncmp(line, ignored[k], strlen(ignored[k])))
                return true;
        ev("ERR %s", line);
    }
    return true;
}

/* the receiver ends with the program: a main loop that stops is a fault */
static void *watchdog(void *arg)
{
    (void)arg;
    for (;;) {
        usleep(500000);
        if (now_s() - atomic_load(&beat_main) > 8) {
            fprintf(stderr, PROG ": watchdog\n");
            _exit(3);
        }
    }
    return NULL;
}

static int radio(void)
{
    char buf[1024];
    size_t len = 0;
    bool go = true;
    pthread_t wt, rt;

    if (rx_chip_open(&rr, set.freq, &agc) != 0) {
        ev("ERR SX1255");
        return 1;
    }
    atomic_store(&beat_main, now_s());
    if (pthread_create(&wt, NULL, watchdog, NULL) != 0) {
        ev("ERR threads");
        rx_chip_close();
        return 1;
    }
    ev("SET mode %s freq %u bw %s sq %d", MODE, set.freq, WIDE ? "25" : "12.5", set.sq);
    sx1255_enable_rx(true);
    atomic_store(&rx_run, true);
    bool rx_active = pthread_create(&rt, NULL, radio_rx, NULL) == 0;
    ev("RX fm %u", set.freq);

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
    }
    atomic_store(&rx_run, false);
    if (rx_active)
        pthread_join(rt, NULL);
    rx_chip_close();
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
            "usage: %s [-f HZ] [-q SQ] [-x PPM] [-l LNA] [-p PGA] [-A ATT0:ATT1] [-G]\n"
            "  " MODE " only: the lines of the mode on stdout, no voice, no speaker, no transmit\n"
            "  -f  receive frequency, Hz; -q the noise squelch, 0 open, 1 to 9 tighter (3)\n"
            "  -x  frequency correction, ppm; -l -p -A receive gains and attenuators, the\n"
            "      most sensitive of the AGC; -G no receive AGC\n"
            "  The other options of linht-analog (-m " MODE ", -P, -M, -d, -o, -w, -b, -s, -e,\n"
            "  -g, -n, -r, -t, -a, -C) are taken and do nothing: linht-menu starts both alike.\n"
            "stdin: freq HZ, sq N, quit\n",
            p);
}

int main(int argc, char **argv)
{
    int c;

    while ((c = getopt(argc, argv, "L:m:w:f:s:b:q:r:t:e:g:n:x:l:p:A:M:P:d:o:a:C:Gh")) != -1) {
        switch (c) {
        case 'm':
            if (strcmp(optarg, MODE)) {
                fprintf(stderr, PROG ": bad mode %s, only " MODE "\n", optarg);
                return 1;
            }
            break;
        case 'f': set.freq = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'q': set.sq = atoi(optarg) < 0 ? 0 : atoi(optarg) > 9 ? 9 : atoi(optarg); break;
        case 'x': rr.ppm = (float)atof(optarg); break;
        case 'l': rr.lna = atoi(optarg); break;
        case 'p': rr.pga = atoi(optarg); break;
        case 'A': sscanf(optarg, "%f:%f", &rr.att0, &rr.att1); break;
        case 'G': rr.noagc = true; break;
        case 'L': case 'w': case 's': case 'b': case 'r': case 't': case 'e': case 'g': case 'n':
        case 'M': case 'P': case 'd': case 'o': case 'a': case 'C':
            break; /* linht-analog's, for FM, AM, SSB and the transmitter */
        default: usage(argv[0]); return c == 'h' ? 0 : 1;
        }
    }
    if (set.freq < RX_F_MIN || set.freq > RX_F_MAX) {
        usage(argv[0]);
        return 1;
    }
    decoder_init();
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);
    cal_tables_load(&ctab, NULL); /* none: no correction */
    return radio();
}
