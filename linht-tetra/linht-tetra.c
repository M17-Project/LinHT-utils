/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-tetra: TETRA receiver and transmitter of the LinHT, TMO and DMO,
 * without GNU Radio. libtetra decodes and builds the bursts, OpenACELP is
 * the speech codec, the SX1255 runs at 125 kS/s over ALSA. zmq_proxy must
 * not run, it holds the same sound card.
 * Received speech: OpenACELP at 8 kHz, or FARGAN (OpenACELP-neural, 16 kHz,
 * about 45 % of a core) with tetra: fargan: true in settings.yaml, read
 * again when the file changes (TETRA SET switches it during a call), or
 * -E 1 for the run (a memory channel).
 *
 * Commands on stdin, one per line:
 *   ptt 1 | ptt 0     transmit, receive
 *   freq HZ           receive and transmit frequency
 *   mode tmo | dmo
 *   sds SSI TEXT      send a text message (SDS) to SSI, an ISSI or a group
 *   quit              also the end of the input
 * Lines on stdout: RX, TX, SYNC, CELL, LA, CALL, CHANNEL, TALK, TEXT, STAT, KEYS,
 * TXKEY, ERR, and in TMO "TUNE HZ WHY" when the receiver moves: call (to
 * the carrier of a call), main (back to the cell's main carrier), lost or
 * stronger (another cell of the network), cell (after a transmission, the
 * cell it roamed to).
 *
 * -k N encrypts DMO transmissions with SCK number N of the key file
 * (DM-2-A). Encryption on the air is not allowed in many countries and on
 * the amateur radio bands of many: the user is responsible for checking the
 * local rules before using it.
 *
 * The transmitter is switched off when the program ends, on SIGTERM, after
 * TX_MAX_S, when one of its threads hangs, and at a press of any key of the
 * LinHT after the transmission was started: the local stop also works when
 * nothing else reads the keypad.
 */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <sys/random.h>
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
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <liblinht-ctrl.h>
#include <oafargan.h>
#include <openacelp.h>
#include <sx1255.h>
#include <tetra/tetra.h>

#include "../linht-cal/caltab.h"
#include "../nr/nr.h"
#include "dem.h"
#include "mod.h"

/* the CAL tables of settings.yaml: RX DC and IQ, TX IQ (caltab.h) */
static struct cal_tables ctab;
#include "slots.h"
#include "tetra_keys.h"
#include "tetra_roam.h"
#include "../rxagc/rx_agc.h"
#include "../rxagc/rx_meter.h"

#define SPI_DEV "/dev/spidev0.0"
#define GPIO_CHIP "/dev/gpiochip0"
#define SX_RST_PIN 22
#define RF_CAPTURE "hw:SX1255"
#define RF_PLAYBACK "hw:SX1255,1"
#define AUDIO_DEV "plughw:AUDIO"
#define SETTINGS "/usr/share/linht/settings.yaml"
#define TX_MAX_S 180
#define F_MIN 356000000u    /* receive: the PLL of the SX1255 locks down to 356 MHz */
#define F_MIN_TX 420000000u /* transmit: 420 to 450 MHz only */
#define F_MAX_TX 450000000u
#define F_MAX 511999969u /* the top of the SX1255 frequency register */

static struct {
    struct slots_cfg s;
    float mix, amplitude, atten0, atten1, ppm;
    float txw;          /* -w / "power": watts (caltab.h tx_levels_lin), 0 = -M -A as given */
    int lna, pga;
    const char *cal;
    bool tone;
    bool nocal; /* no LO leakage calibration before TX */
    bool nogate; /* DMO: board PA on between bursts too */
    bool noagc;  /* the gains of -l -p -a, no receive AGC */
    const char *wav; /* speech from a file instead of the microphone */
    int tx_sck;      /* -k: DMO TX encryption with this SCK, 0 in clear */
    bool tx_nokey;   /* -k without such a key: nothing is transmitted */
    float roam_weak; /* -r: TMO, measure the neighbours below this level, NAN never */
} cfg = {
    /* MNI 260-1717, group 1000, speech in timeslot 2. The ISSI (by
     * convention the DMR ID) is not set: no transmitting until -u gives it.
     * Options -c, -u, -g and -t change them. */
    .s = { false, 260, 1717, 1, 0, 1000, 433475000, .tn = 2 },
    .mix = -19.5f, .amplitude = 0.8f, .lna = 48, .pga = 24,
    .cal = "/var/lib/linht/factory/tx_cal.yaml",
    .roam_weak = NAN,
};

static volatile sig_atomic_t quit_sig;
static atomic_bool rx_run, tx_run, tx_stop, tx_on;
static atomic_long beat_main, beat_tx, tx_since;
static atomic_llong tx_req_us; /* when the transmission was asked for */
static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;
static char sds_text[SDS_MAX + 1]; /* the message being sent */

static long now_s(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

static long long mono_us(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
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

static int rf_on(bool pa)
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
    if (pa) /* in DMO the gate thread switches it, burst by burst */
        linht_ctrl_pa_enable_set(true); /* board PA last */
    linht_ctrl_red_led_set(true);
    return 0;
}

static uint32_t rf_hz(uint32_t f)
{
    return (uint32_t)llround(f * (1.0 + cfg.ppm * 1e-6));
}

static void rf_tune(uint32_t f)
{
    sx1255_set_rx_freq(rf_hz(f));
    sx1255_set_tx_freq(rf_hz(f));
}

/*
 * TMO: where the receiver listens can differ from cfg.s.freq, the one the
 * transmitter uses: a call followed to another carrier of the cell
 * (libtetra's retune), another cell of the network (tetra_roam.h). Only the
 * receiver moves, a transmission stays on cfg.s.freq.
 */
static struct roam roam;
static uint32_t rx_hz;
static bool following; /* on the carrier of a call */

static void rx_tune(uint32_t f)
{
    rx_hz = f;
    sx1255_set_rx_freq(rf_hz(f));
    roam_tuned(&roam, f);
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

/*
 * The receiver hands the speech frames to the speaker thread, which decodes
 * them: FARGAN takes 13 ms a frame, too long for the receive thread.
 * OpenACELP conceals a bad frame itself. FARGAN has no input for one: the
 * last good frame again, two at most (60 ms), then silence, and FARGAN
 * starts anew at the next good frame, as at the start of a call.
 */
#define SPK_FRAMES 64
static struct {
    uint8_t bits[SPK_FRAMES][OA_FRAME_BITS];
    bool bfi[SPK_FRAMES], first[SPK_FRAMES];
    unsigned head, n;
    pthread_mutex_t lock;
} spk = { .lock = PTHREAD_MUTEX_INITIALIZER };
static atomic_bool spk_reset; /* the receiver started again: the decoders anew */

static void spk_push(const uint8_t *bits, bool bfi, bool first)
{
    pthread_mutex_lock(&spk.lock);
    if (spk.n < SPK_FRAMES) {
        unsigned i = (spk.head + spk.n++) % SPK_FRAMES;
        memcpy(spk.bits[i], bits, OA_FRAME_BITS);
        spk.bfi[i] = bfi;
        spk.first[i] = first;
    }
    pthread_mutex_unlock(&spk.lock);
}

static bool spk_pop(uint8_t *bits, bool *bfi, bool *first)
{
    bool ok;

    pthread_mutex_lock(&spk.lock);
    ok = spk.n > 0;
    if (ok) {
        memcpy(bits, spk.bits[spk.head], OA_FRAME_BITS);
        *bfi = spk.bfi[spk.head];
        *first = spk.first[spk.head];
        spk.head = (spk.head + 1) % SPK_FRAMES;
        spk.n--;
    }
    pthread_mutex_unlock(&spk.lock);
    return ok;
}

/* tetra: fargan: in settings.yaml, read again when the file has changed, or
 * -E 0|1 for the run */
static int fargan_fixed = -1;

static bool fargan_on(void)
{
    static struct timespec seen;
    static bool on;
    struct stat st;

    if (fargan_fixed >= 0)
        return fargan_fixed;
    if (stat(SETTINGS, &st) == 0 &&
        (st.st_mtim.tv_sec != seen.tv_sec || st.st_mtim.tv_nsec != seen.tv_nsec)) {
        FILE *f = fopen(SETTINGS, "r");
        char l[256];
        bool in = false;

        seen = st.st_mtim;
        on = false;
        while (f && fgets(l, sizeof(l), f)) {
            if (l[0] != ' ' && l[0] != '#' && l[0] != '\n')
                in = !strncmp(l, "tetra:", 6); /* the top-level block */
            else if (in && !strncmp(l, "  fargan:", 9)) {
                const char *v = l + 9;
                while (*v == ' ')
                    v++;
                on = !strncmp(v, "true", 4);
            }
        }
        if (f)
            fclose(f);
    }
    return on;
}

/* plays what comes, with a buffer for the gap of frame 18 (113 ms) */
static void *speaker(void *arg)
{
    static oa_dec_t std;
    oaf_decoder *nn = NULL; /* made when it is used first */
    uint8_t last[OA_FRAME_BYTES]; /* FARGAN: the last good frame */
    bool neural = false, fresh = true, have_last = false;
    int bad_run = 0;
    unsigned rate = 0;
    snd_pcm_t *p = NULL;
    int16_t pcm[OAF_SAMPLES_PER_FRAME];
    int idle = 0;

    (void)arg;
    oa_dec_init(&std, &oa_tables_tetra);
    for (;;) {
        unsigned n;

        if (atomic_exchange(&spk_reset, false)) {
            oa_dec_init(&std, &oa_tables_tetra);
            fresh = true;
            have_last = false;
        }
        pthread_mutex_lock(&spk.lock);
        n = spk.n;
        pthread_mutex_unlock(&spk.lock);
        if (!p && (n < 6 || atomic_load(&tx_run))) {
            usleep(10000);
            continue;
        }
        bool want = fargan_on();
        if (want != neural) {
            if (want && !nn && !(nn = oaf_create())) {
                fprintf(stderr, "linht-tetra: FARGAN: no memory\n");
                want = false;
            } else {
                fprintf(stderr, "linht-tetra: speech from %s\n", want ? "FARGAN" : "OpenACELP");
            }
            neural = want;
            fresh = true;
            have_last = false;
        }
        const unsigned r = neural ? OAF_SAMPLE_RATE : 8000, ns = r / 1000 * 30; /* 30 ms */
        if (p && rate != r) { /* switched during a call: the other rate */
            snd_pcm_drop(p);
            snd_pcm_close(p);
            p = NULL;
        }
        if (!p) {
            p = pcm_open(AUDIO_DEV, SND_PCM_STREAM_PLAYBACK, SND_PCM_FORMAT_S16_LE, 1, r, ns, 8 * ns, 2 * ns);
            rate = r;
            idle = 0;
            if (!p) { /* a ringtone of the menu ends when a call begins */
                usleep(200000);
                continue;
            }
        }
        uint8_t bits[OA_FRAME_BITS];
        bool bfi, first;
        if (spk_pop(bits, &bfi, &first)) {
            idle = 0;
            if (!neural) {
                oa_dec_frame(&std, bits, bfi, pcm);
            } else {
                uint8_t packed[OA_FRAME_BYTES];
                bool play = true;
                if (first) {
                    fresh = true;
                    have_last = false;
                }
                if (!bfi) {
                    oa_bits_to_bytes(bits, packed);
                    memcpy(last, packed, sizeof(last));
                    have_last = true;
                    bad_run = 0;
                } else if (have_last && bad_run < 2) {
                    bad_run++;
                    memcpy(packed, last, sizeof(packed));
                } else {
                    play = false;
                    fresh = true; /* anew at the next good frame */
                    have_last = false;
                }
                if (play && fresh) {
                    oaf_reset(nn);
                    fresh = false;
                }
                if (!play || oaf_decode(nn, pcm, packed) != OAF_SAMPLES_PER_FRAME)
                    memset(pcm, 0, sizeof(pcm));
            }
            for (unsigned i = 0; i < ns; i++) /* +6 dB */
                pcm[i] = (int16_t)(pcm[i] > 16383 ? 32767 : pcm[i] < -16384 ? -32768 : 2 * pcm[i]);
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
        snd_pcm_sframes_t w = snd_pcm_writei(p, pcm, ns);
        if (w < 0 && snd_pcm_recover(p, (int)w, 1) < 0) {
            snd_pcm_close(p);
            p = NULL;
        }
    }
    return NULL;
}

/* ---- receiver --------------------------------------------------------- */

static struct rx_agc agc; /* used by the receive thread only */
static struct tetra_tmo_rx tmo;
static struct tetra_dmo_rx dmo;

/* the air interface keys of TETRA SET (tetra_keys.h), read at the start */
static struct tetra_key keys[TK_MAX];
static int nkeys;

#if TETRA_ENABLE_CRYPTO
static enum tetra_tea_algorithm tea_alg(int a)
{
    return a == 1 ? TETRA_TEA1 : a == 2 ? TETRA_TEA2 : TETRA_TEA3;
}

/* the CCK of the cell's network: its CCK identifier, or one for any */
static const struct tetra_key *cck_for(const struct tetra_cell *c)
{
    const struct tetra_key *any = NULL;
    for (int i = 0; i < nkeys; i++) {
        const struct tetra_key *k = &keys[i];
        if (k->type != TK_CCK || k->mcc != c->mcc || k->mnc != c->mnc)
            continue;
        if (k->cck_id >= 0 && c->have_cck_id && k->cck_id == c->cck_id)
            return k;
        if (k->cck_id < 0 && !any)
            any = k;
    }
    return any;
}

/* TMO signalling, SDS and speech: the network's CCK (class 3), else the SCK
 * with the lowest number (class 2: TMO does not tell its number here) */
static bool tmo_key(void *user, const struct tetra_tmo_key_request *r, enum tetra_tea_algorithm *alg,
                    uint8_t ck[TETRA_TEA_KEY_BYTES])
{
    const struct tetra_key *k = cck_for(r->cell);
    (void)user;
    if (!k)
        for (int i = 0; i < nkeys; i++)
            if (keys[i].type == TK_SCK && (!k || keys[i].num < k->num))
                k = &keys[i];
    if (!k)
        return false;
    *alg = tea_alg(k->alg);
    memcpy(ck, k->k, TETRA_TEA_KEY_BYTES);
    return true;
}

/* the encrypted identities of TMO (TA61) */
static bool tmo_cck(void *user, const struct tetra_cell *c, uint8_t cck[TETRA_TEA_KEY_BYTES])
{
    const struct tetra_key *k = cck_for(c);
    (void)user;
    if (!k)
        return false;
    memcpy(cck, k->k, TETRA_TEA_KEY_BYTES);
    return true;
}

/* DMO (DM-2-A, DM-2-B): the SCK of the number sent on the air. The air also
 * names the algorithm: a key stored for another one is the second choice */
static bool dmo_key(void *user, unsigned sck_no, enum tetra_tea_algorithm alg,
                    uint8_t ck[TETRA_TEA_KEY_BYTES])
{
    const struct tetra_key *k = NULL;
    (void)user;
    for (int i = 0; i < nkeys; i++)
        if (keys[i].type == TK_SCK && keys[i].num == (int)sck_no &&
            (!k || tea_alg(keys[i].alg) == alg))
            k = &keys[i];
    if (!k)
        return false;
    memcpy(ck, k->k, TETRA_TEA_KEY_BYTES);
    return true;
}

/* the carrier number of a frequency, which enters the DMO key (TB6):
 * f = band * 100 MHz + CN * 25 kHz + offset, |offset| <= 12.5 kHz */
static uint16_t dmo_cn(uint32_t hz)
{
    return (uint16_t)(((hz % 100000000u) + 12500u) / 25000u % 4000u);
}
#endif
static struct tetra_speech_ws speech_ws;
static unsigned rx_frames, rx_bad;
static uint32_t talker;
static int64_t voice_at; /* the last good speech frame, ms, 0: no speech */

static int64_t mono_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static const char *const call_name[] = {
    "setup", "connect", "granted", "ceased", "late entry", "info", "release",
    "alert", "proceeding", "wait", "interrupt", "continue", "restore", "demand",
};
static const char *const chan_name[] = { "free", "occupied", "reserved",
                                         "sds" };

#ifndef SDS_DUP_MS
#define SDS_DUP_MS 30000
#endif

/* a text message seen for the first time: the same sender, destination and
 * text within SDS_DUP_MS (30 s) is a copy (the LinHT sends each one SDS_COPIES times in
 * DMO, other radios repeat too) and goes to the menu only once */
static bool sds_new(uint32_t src, uint32_t dst, const char *txt)
{
    static struct {
        uint32_t src, dst, hash;
        int64_t at;
    } seen[8];
    static unsigned next;
    uint32_t h = 2166136261u; /* FNV-1a */
    const int64_t now = mono_ms();

    for (const char *p = txt; *p; p++)
        h = (h ^ (uint8_t)*p) * 16777619u;
    for (unsigned i = 0; i < 8; i++)
        if (seen[i].at && now - seen[i].at < SDS_DUP_MS && seen[i].src == src && seen[i].dst == dst &&
            seen[i].hash == h)
            return false;
    seen[next].src = src;
    seen[next].dst = dst;
    seen[next].hash = h;
    seen[next].at = now;
    next = (next + 1) % 8;
    return true;
}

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
        if (e->u.cell->have_sysinfo) /* the location area, for the LOG */
            say("LA %u", e->u.cell->location_area);
        if (!cfg.s.dmo)
            roam_cell(&roam, e->u.cell->mcc, e->u.cell->mnc, e->u.cell->dl_freq_hz);
        break;
    case TETRA_EV_NETWORK: {
        const struct tetra_network *nw = e->u.network;
        uint32_t hz[TETRA_MAX_NEIGHBOURS];
        int n = 0;

        /* the neighbours of this network, where their band is known */
        for (int i = 0; i < nw->nneighbours && i < TETRA_MAX_NEIGHBOURS; i++) {
            const struct tetra_neighbour *b = &nw->neighbour[i];
            if ((b->mcc == 0xffff || b->mcc == roam.mcc) && (b->mnc == 0xffff || b->mnc == roam.mnc))
                hz[n++] = b->dl_freq_hz;
        }
        if (!cfg.s.dmo && n != roam.nnb)
            fprintf(stderr, "linht-tetra: %d neighbour cells\n", n);
        if (!cfg.s.dmo)
            roam_neighbours(&roam, hz, n);
        break;
    }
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
            tetra_sds_text_utf8(&t, txt, sizeof(txt)) >= 0 &&
            sds_new(e->u.sds.src_ssi, e->u.sds.dst_ssi, txt))
            say("TEXT %u > %u %s", e->u.sds.src_ssi, e->u.sds.dst_ssi, txt);
        break;
    }
    case TETRA_EV_TRAFFIC: {
        struct tetra_speech sp;
        bool first = false; /* a new talker or speech after a pause: FARGAN anew */

        tetra_speech_decode(&speech_ws, &e->u.traffic, &sp);
        if (e->u.traffic.talker_ssi != talker) {
            talker = e->u.traffic.talker_ssi;
            say("TALK %u", talker);
            first = true;
        }
        if (!sp.bfi[0] || !sp.bfi[1]) {
            if (!voice_at) {
                say("VOICE 1");
                first = true;
            }
            voice_at = mono_ms();
        }
        for (int f = 0; f < 2; f++) {
            rx_frames++;
            rx_bad += sp.bfi[f] != 0;
            spk_push(sp.bits[f], sp.bfi[f], first && f == 0);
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

/* libtetra: a call on another carrier of the cell, or back to the main one */
static bool on_retune(void *user, const struct tetra_retune *r)
{
    (void)user;
    if (cfg.s.dmo || !r->freq_hz || r->freq_hz < F_MIN || r->freq_hz > F_MAX)
        return false;
    rx_tune(r->freq_hz);
    following = r->reason == TETRA_RETUNE_CALL;
    say("TUNE %u %s", r->freq_hz, following ? "call" : "main");
    return true;
}

static void tmo_setup(const struct tetra_rx_config *rc)
{
    tetra_tmo_init(&tmo, rc);
#if TETRA_ENABLE_CRYPTO
    if (nkeys) {
        tetra_tmo_set_key_provider(&tmo, tmo_key, NULL);
        tetra_tmo_set_cck_provider(&tmo, tmo_cck, NULL);
    }
#endif
}

/*
 * The level of another carrier for tetra_roam.h: a short visit, about 40 ms,
 * as the S-meter measures (rx_meter.h), back to rx_hz after it. The
 * demodulator gets silence of the same length, so that the slot timing of
 * the cell stays (a click in a call: roam_tick() measures outside calls).
 */
static float probe(snd_pcm_t *p, struct dem *d, int32_t *raw, float complex *x, uint32_t hz)
{
    static const float complex zero[1024];
    const float complex cdc = cal_tab_at(&ctab.rxdc, hz),
                        ciq = cal_rx_iq(&ctab, hz, rx_agc_pga(&agc, cfg.pga));
    struct rx_meter m;
    double sum = 0;
    long cnt = 0;

    rx_meter_init(&m, 125000, 25000);
    m.every = 1 << 30; /* the sum alone */
    sx1255_set_rx_freq(rf_hz(hz));
    for (int b = 0; b < 6; b++) { /* 1 to settle, 4 to measure, 1 back */
        snd_pcm_sframes_t n = snd_pcm_readi(p, raw, 1024);

        if (n < 0) {
            if (snd_pcm_recover(p, (int)n, 1) < 0)
                break;
            snd_pcm_start(p);
            continue;
        }
        if (b == 5)
            sx1255_set_rx_freq(rf_hz(rx_hz));
        if (b >= 1 && b <= 4) {
            for (snd_pcm_sframes_t i = 0; i < n; i++) {
                float complex v = (raw[2 * i] + I * (float)raw[2 * i + 1]) / 2147483648.f;
                x[i] = cal_iq(v - cdc, ciq);
                rx_meter_push(&m, x[i]);
            }
            if (b >= 2) { /* the filter settled */
                sum += m.sum;
                cnt += m.n;
            }
            m.sum = 0;
            m.n = 0;
        }
        dem_push(d, zero, (unsigned)n);
    }
    return cnt ? (float)(10 * log10(sum / cnt + 1e-15) + rx_agc_reduction(&agc)) : -150.f;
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
    uint32_t crc_seen = 0;
    struct dem *d = dem_new(MOD_RATE, on_soft, NULL);
    snd_pcm_t *p = pcm_open(RF_CAPTURE, SND_PCM_STREAM_CAPTURE,
                            SND_PCM_FORMAT_S32_LE, 2, 96000, 1024, 16384, 1);

    (void)arg;
    memset(&rc, 0, sizeof(rc));
    rc.cb = on_event;
    rc.promiscuous = true;
    rc.retune = on_retune;
    tmo_setup(&rc);
    tetra_dmo_init(&dmo, &rc);
    /* TMO: where it listened before (a transmission tunes cfg.s.freq) */
    following = false;
    rx_tune(cfg.s.dmo ? cfg.s.freq : roam.rx_hz);
#if TETRA_ENABLE_CRYPTO
    if (nkeys) {
        tetra_dmo_set_key_provider(&dmo, dmo_key, NULL);
        tetra_dmo_set_carrier(&dmo, dmo_cn(cfg.s.freq));
    }
#endif
    atomic_store(&spk_reset, true); /* the speaker's decoders */
    rx_frames = rx_bad = 0;
    talker = 0;
    /* a transmission resets the chip: the AGC's gains again */
    rx_agc_reapply(&agc);
    if (p)
        snd_pcm_start(p);
    struct rx_meter meter;
    rx_meter_init(&meter, 125000, 25000);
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
        rx_level_feed("linht-tetra", raw, (unsigned)n);
        rx_agc_poll(&agc); /* this thread alone touches the gains while receiving */
        /* the CAL corrections for where it listens: its DC, its IQ imbalance
         * (with the PGA gain the AGC set) */
        const float complex cdc = cal_tab_at(&ctab.rxdc, rx_hz),
                            ciq = cal_rx_iq(&ctab, rx_hz, rx_agc_pga(&agc, cfg.pga));
        for (snd_pcm_sframes_t i = 0; i < n; i++) {
            float complex v = (raw[2 * i] + I * (float)raw[2 * i + 1]) / 2147483648.f;

            v = cal_iq(v - cdc, ciq);
            dc += 2e-5f * (v - dc); /* what is left of the SX1255's DC offset */
            x[i] = v - dc;
            pw += crealf(x[i]) * crealf(x[i]) + cimagf(x[i]) * cimagf(x[i]);
            if (rx_meter_push(&meter, x[i])) {
                say("LEV %.1f", (double)(meter.db + rx_agc_reduction(&agc)));
                roam_level(&roam, meter.db + rx_agc_reduction(&agc), mono_ms());
            }
        }
        dem_push(d, x, (unsigned)n);
        if (!cfg.s.dmo) {
            uint32_t ok = tetra_tmo_crc_ok(&tmo);
            struct roam_step st = roam_tick(&roam, mono_ms(), tetra_tmo_locked(&tmo), ok != crc_seen,
                                            following || voice_at != 0);

            crc_seen = ok;
            if (st.what == ROAM_PROBE) {
                roam_probed(&roam, st.hz, probe(p, d, raw, x, st.hz));
            } else if (st.what == ROAM_TUNE) {
                rx_tune(st.hz);
                if (strcmp(st.why, "main") != 0) { /* another cell: its own timing */
                    tmo_setup(&rc);
                    crc_seen = 0;
                    dem_reacquire(d);
                }
                following = false;
                say("TUNE %u %s", st.hz, st.why);
            }
        }
        if (voice_at && mono_ms() - voice_at > 400) { /* 7 TDMA frames */
            voice_at = 0;
            say("VOICE 0");
        }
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

/*
 * High-pass for the microphone, 2nd order Butterworth at 200 Hz (8 kHz): the
 * LinHT microphone has a DC offset and a strong wander below 20 Hz, which
 * the ACELP encoder turns into rumble.
 */
struct hpf {
    double x1, x2, y1, y2;
};

static int16_t hpf_run(struct hpf *h, int16_t in)
{
    static const double b0 = 0.89485861, b1 = -1.78971721, b2 = 0.89485861;
    static const double a1 = -1.77863178, a2 = 0.80080265;
    double y = b0 * in + b1 * h->x1 + b2 * h->x2 - a1 * h->y1 - a2 * h->y2;

    h->x2 = h->x1;
    h->x1 = in;
    h->y2 = h->y1;
    h->y1 = y;
    return (int16_t)fmax(-32768.0, fmin(32767.0, y));
}

static atomic_int nr_mode; /* noise reduction, NR_TX: the microphone, from the next PTT */

static void *mic_thread(void *arg)
{
    static oa_enc_t enc;
    int16_t pcm[OA_FRAME_SAMPLES];
    uint8_t bits[SPEECH_BITS];
    unsigned long t = 0;
    struct hpf hp = { 0 };
    struct nr *nr = NULL;
    snd_pcm_t *p;

    (void)arg;
    oa_enc_init(&enc, &oa_tables_tetra);
    if (cfg.wav) {
        /* raw 16-bit 8 kHz mono, looped, one frame every 30 ms */
        FILE *f = fopen(cfg.wav, "rb");
        struct timespec next;

        clock_gettime(CLOCK_MONOTONIC, &next);
        while (f && atomic_load(&tx_run)) {
            if (fread(pcm, sizeof(pcm[0]), OA_FRAME_SAMPLES, f) != OA_FRAME_SAMPLES) {
                rewind(f);
                continue;
            }
            for (int i = 0; i < OA_FRAME_SAMPLES; i++)
                pcm[i] = hpf_run(&hp, pcm[i]);
            oa_enc_frame(&enc, pcm, bits);
            pthread_mutex_lock(&mic.lock);
            if (mic.n >= 10) {
                mic.head = (mic.head + 1) % MIC_FRAMES;
                mic.n--;
                mic.dropped++;
            }
            memcpy(mic.bits[(mic.head + mic.n++) % MIC_FRAMES], bits, SPEECH_BITS);
            pthread_mutex_unlock(&mic.lock);
            next.tv_nsec += 30000000;
            if (next.tv_nsec >= 1000000000) {
                next.tv_nsec -= 1000000000;
                next.tv_sec++;
            }
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        }
        if (f)
            fclose(f);
        return NULL;
    }
    if (atomic_load(&nr_mode) & NR_TX)
        nr = nr_open(8000);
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
        if (nr)
            nr_run16(nr, pcm, OA_FRAME_SAMPLES);
        for (int i = 0; i < OA_FRAME_SAMPLES; i++)
            pcm[i] = hpf_run(&hp, pcm[i]);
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
    nr_close(nr);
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

/*
 * DMO: the board PA is on only around the bursts. Between them the SX1255
 * still puts out its LO leakage and its noise, more than 40 dB above what
 * is left with the PA off. The bursts are found in the samples as they are
 * written, and snd_pcm_delay() tells when a sample is played; a thread
 * switches the PA at those times. The PA switches in about 0.1 ms, the GPIO
 * call takes 0.1 to 0.35 ms.
 */
#define GATE_GUARD 375   /* samples (3 ms) of PA before and after a burst */
#define GATE_BRIDGE 500  /* gaps shorter than this (4 ms) keep the PA on */
#define GATE_Q 64

static struct {
    pthread_mutex_t lock;
    long long ev[GATE_Q]; /* sample numbers, in order */
    bool on[GATE_Q];
    unsigned head, n;
    long long written, apos; /* sample apos plays at time at */
    double at;
    bool use, burst, anchored, run;
    pthread_t t;
} gate = { .lock = PTHREAD_MUTEX_INITIALIZER };

static double mono(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

/* with gate.lock held */
static void gate_push(long long pos, bool on)
{
    if (on && gate.n) {
        unsigned last = (gate.head + gate.n - 1) % GATE_Q;

        if (!gate.on[last] && pos - gate.ev[last] < GATE_BRIDGE) {
            gate.n--; /* bridge the short gap: drop its "off" */
            return;
        }
    }
    if (gate.n == GATE_Q)
        return; /* cannot happen with 8192 samples of buffer */
    gate.ev[(gate.head + gate.n) % GATE_Q] = pos;
    gate.on[(gate.head + gate.n) % GATE_Q] = on;
    gate.n++;
}

static void *gate_thread(void *arg)
{
    struct sched_param sp = { .sched_priority = 50 };

    (void)arg;
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    pthread_mutex_lock(&gate.lock);
    while (gate.run) {
        double dt = 0.002;

        if (gate.n && gate.anchored) {
            dt = gate.at + (gate.ev[gate.head] - gate.apos) / (double)MOD_RATE - mono();
            if (dt <= 0.0001) {
                bool on = gate.on[gate.head];

                gate.head = (gate.head + 1) % GATE_Q;
                gate.n--;
                pthread_mutex_unlock(&gate.lock);
                linht_ctrl_pa_enable_set(on);
                pthread_mutex_lock(&gate.lock);
                continue;
            }
        }
        pthread_mutex_unlock(&gate.lock);
        usleep((useconds_t)(fmin(dt, 0.002) * 1e6)); /* the anchor moves: look again */
        pthread_mutex_lock(&gate.lock);
    }
    pthread_mutex_unlock(&gate.lock);
    return NULL;
}

static void gate_begin(bool use)
{
    pthread_mutex_lock(&gate.lock);
    gate.head = gate.n = 0;
    gate.written = 0;
    gate.use = use;
    gate.burst = gate.anchored = false;
    gate.run = use;
    pthread_mutex_unlock(&gate.lock);
    if (use && pthread_create(&gate.t, NULL, gate_thread, NULL) != 0) {
        gate.use = gate.run = false;
        say("ERR PA gate");
    }
}

/* before rf_off(): afterwards nothing may switch the PA on again */
static void gate_end(void)
{
    if (!gate.use)
        return;
    pthread_mutex_lock(&gate.lock);
    gate.run = false;
    pthread_mutex_unlock(&gate.lock);
    pthread_join(gate.t, NULL);
    linht_ctrl_pa_enable_set(false);
    gate.use = false;
}

/* the burst edges in what is about to be written; dc is the idle level */
static void gate_scan(const float complex *x, unsigned n, float complex dc)
{
    if (!gate.use)
        return;
    pthread_mutex_lock(&gate.lock);
    for (unsigned i = 0; i < n; i++) {
        bool b = cabsf(x[i] - dc) > 1e-4f;

        if (b != gate.burst) {
            gate.burst = b;
            gate_push(gate.written + i + (b ? -GATE_GUARD : GATE_GUARD), b);
        }
    }
    gate.written += n;
    pthread_mutex_unlock(&gate.lock);
}

static void gate_anchor(snd_pcm_t *p)
{
    snd_pcm_sframes_t d;

    if (!gate.use || snd_pcm_delay(p, &d) < 0)
        return;
    pthread_mutex_lock(&gate.lock);
    gate.apos = gate.written - d;
    gate.at = mono();
    gate.anchored = snd_pcm_state(p) == SND_PCM_STATE_RUNNING;
    pthread_mutex_unlock(&gate.lock);
}

static bool tx_write(snd_pcm_t *p, const float complex *x, unsigned n,
                     unsigned *under, float complex dc)
{
    static int32_t raw[2 * MOD_MAX];
    unsigned done = 0;

    gate_scan(x, n, dc);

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
    gate_anchor(p);
    return true;
}

/*
 * LO leakage, measured before each transmission in the SX1255's own RF
 * loopback, with the board PA off and the switch on receive: nothing goes on
 * air. RX is tuned 20 kHz above TX, so the leakage lands at -20 kHz in the
 * RX baseband. Its power over the DC correction (di, dq) is a paraboloid: six
 * points fix it and its vertex is the new correction. About 0.35 s. On the
 * bench this took the carrier between DMO bursts from -37 to -51 dBc.
 */
#define CAL_OFS 20000.0
#define CAL_N 512
#define CAL_STEP 0.01f

static snd_pcm_t *cal_pl, *cal_cp;

/* power of the leakage while the DAC sends v, < 0 on error */
static double cal_level(float complex v)
{
    static int32_t ob[2 * CAL_N], ib[2 * CAL_N];
    double complex acc = 0;
    int k = 0;

    for (int i = 0; i < CAL_N; i++) {
        ob[2 * i] = (int32_t)(fminf(0.99f, fmaxf(-0.99f, crealf(v))) * 2147483647.f);
        ob[2 * i + 1] = (int32_t)(fminf(0.99f, fmaxf(-0.99f, cimagf(v))) * 2147483647.f);
    }
    /* 8 blocks (33 ms) settle through the 16 ms buffer, 4 are measured */
    for (int b = 0; b < 12; b++) {
        for (int done = 0, tries = 0; done < CAL_N; tries++) {
            snd_pcm_sframes_t w = snd_pcm_writei(cal_pl, ob + 2 * done, CAL_N - done);

            if (tries > 4)
                return -1;
            if (w < 0 && snd_pcm_recover(cal_pl, (int)w, 1) < 0)
                return -1;
            done += w > 0 ? (int)w : 0;
        }
        for (int done = 0, tries = 0; done < CAL_N; tries++) {
            snd_pcm_sframes_t r = snd_pcm_readi(cal_cp, ib + 2 * done, CAL_N - done);

            if (tries > 4)
                return -1;
            if (r < 0) {
                if (snd_pcm_recover(cal_cp, (int)r, 1) < 0)
                    return -1;
                snd_pcm_start(cal_cp);
                continue;
            }
            done += (int)r;
        }
        if (b < 8)
            continue;
        for (int i = 0; i < CAL_N; i++, k++) {
            double complex x = (ib[2 * i] + I * (double)ib[2 * i + 1]) / 2147483648.0;

            acc += x * cexp(I * 2 * M_PI * CAL_OFS * k / MOD_RATE);
        }
    }
    return pow(cabs(acc) / k, 2);
}

/* vertex of p = A x^2 + B y^2 + C xy + D x + E y + F through six points */
static bool cal_vertex(const double p[6], double *x, double *y)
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

/* one round around *dc with the given step: the leakage there (p0) and,
 * if the vertex is better, after; *dc moves only then. false on errors. */
static bool cal_round(float complex *dc, float step, double *p0, double *after)
{
    static const int px[6] = { 0, 1, -1, 0, 0, 1 }, py[6] = { 0, 0, 0, 1, -1, 1 };
    double p[6], x, y;

    *after = -1;
    for (int k = 0; k < 6; k++) {
        p[k] = cal_level(*dc + step * (px[k] + I * py[k]));
        if (p[k] < 0)
            return false;
    }
    *p0 = p[0];
    if (cal_vertex(p, &x, &y)) {
        float complex c = *dc + step * (float)x + I * step * (float)y;

        *after = cal_level(c);
        if (*after >= 0 && *after < p[0])
            *dc = c;
    }
    return true;
}

/* The first time from the calibration file. Without one the correction is
 * about 0.1 away from 0: a coarse round first. */
static void lo_cal(struct mod *m, bool from_file)
{
    static float complex dc;
    static bool have, coarse;
    double p0 = 0, after = -1, first = 0;
    bool ok;

    if (!have) {
        dc = m->dc;
        coarse = !from_file;
        have = true;
    }
    linht_ctrl_pa_enable_set(false);
    linht_ctrl_tx_rx_switch_set(false);
    sx_setup();
    sx1255_set_rx_freq(rf_hz(cfg.s.freq) + (uint32_t)CAL_OFS);
    sx1255_enable_rx(true);
    sx1255_enable_tx(true);
    if (sx1255_wait_pll_lock(true, true, 200000) != 0) {
        say("CAL no PLL lock");
        goto out;
    }
    sx1255_enable_tx_pa(true); /* the chip's driver only */
    sx1255_enable_rf_loopback(true);
    cal_pl = pcm_open(RF_PLAYBACK, SND_PCM_STREAM_PLAYBACK, SND_PCM_FORMAT_S32_LE, 2,
                      96000, CAL_N, 4 * CAL_N, CAL_N);
    cal_cp = pcm_open(RF_CAPTURE, SND_PCM_STREAM_CAPTURE, SND_PCM_FORMAT_S32_LE, 2,
                      96000, CAL_N, 16 * CAL_N, 1);
    if (!cal_pl || !cal_cp)
        goto out;
    snd_pcm_start(cal_cp);
    ok = true;
    if (coarse) {
        ok = cal_round(&dc, 4 * CAL_STEP, &first, &after);
        coarse = !(ok && after >= 0 && after < first); /* again next time */
    }
    if (ok && cal_round(&dc, CAL_STEP, &p0, &after)) {
        if (first <= 0)
            first = p0;
        if (after > 0)
            say("CAL lo %.4f %.4f, %+.1f dB", crealf(dc), cimagf(dc),
                10 * log10(fmin(after, p0) / first));
        else
            say("CAL lo %.4f %.4f, unchanged", crealf(dc), cimagf(dc));
    }
out:
    if (cal_pl)
        snd_pcm_close(cal_pl);
    if (cal_cp)
        snd_pcm_close(cal_cp);
    cal_pl = cal_cp = NULL;
    sx1255_enable_rf_loopback(false);
    sx1255_enable_tx_pa(false);
    sx1255_enable_tx(false);
    sx1255_enable_rx(false);
    m->dc = dc;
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
    /* the default file (TX_CAL_DEFAULT): DPD only, the LO from the start */
    if (have_cal && !cal.has_dc)
        have_cal = false;
    m.iq = cal_tx_iq(&ctab, cfg.s.freq, cfg.mix); /* CAL 5 at this mixer gain */
    /* CAL 1 at this mixer gain: the start of the LO calibration below */
    if (ctab.txdc_mix.n) {
        m.dc = cal_tx_dc(&ctab, cfg.mix, m.dc);
        have_cal = true; /* close: no coarse round */
    }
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
    if (getrandom(&cfg.s.tvp0, sizeof(cfg.s.tvp0), 0) != sizeof(cfg.s.tvp0))
        cfg.s.tvp0 = (uint32_t)mono_us(); /* the first TVP */
    slots_init(&s, &cfg.s, next_speech, NULL);
    if (!cfg.nocal)
        lo_cal(&m, have_cal);

    p = pcm_open(RF_PLAYBACK, SND_PCM_STREAM_PLAYBACK, SND_PCM_FORMAT_S32_LE, 2,
                 96000, 1024, 8192, 4096);
    /* a text message has no speech */
    have_mic = !cfg.s.sds && pthread_create(&mt, NULL, mic_thread, NULL) == 0;
    gate_begin(cfg.s.dmo && !cfg.nogate);
    if (!p || rf_on(!gate.use) != 0) {
        say("ERR transmitter");
        ok = false;
    }
    if (ok)
        say("TX on");
    /* the first speech arrives while two silent slots are sent */
    for (int i = 0; ok && i < 2; i++) {
        n = mod_slot(&m, NULL, false, cfg.s.dmo, x);
        ok = tx_write(p, x, n, &under, m.dc);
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
        ok = tx_write(p, x, n, &under, m.dc);
        slots++;
    }
    /* what is still in the buffer (up to 8192 samples, 66 ms) */
    for (int i = 0; ok && !quit_sig && i < 2; i++) {
        n = mod_slot(&m, NULL, false, cfg.s.dmo, x);
        ok = tx_write(p, x, n, &under, m.dc);
    }
    for (int i = 0; ok && !quit_sig && i < 40; i++) {
        snd_pcm_sframes_t left;

        if (snd_pcm_state(p) != SND_PCM_STATE_RUNNING ||
            snd_pcm_delay(p, &left) < 0 || left < 600)
            break;
        usleep(3000);
    }
    gate_end();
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
    /* TMO after a transmission: back on the cell it roamed to, not cfg.s.freq */
    if (!cfg.s.dmo && !roam_same(roam.rx_hz, cfg.s.freq))
        say("TUNE %u cell", roam.rx_hz);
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

/*
 * The local stop: a key pressed after the transmission was asked for ends
 * it. The press that started it (PTT in the menu) is older and does not
 * count. The keypad is shared, the menu still gets every key.
 */
#define KEYPAD "/dev/input/keypad"

static void *keypad_thread(void *arg)
{
    struct input_event ev;
    int clk = CLOCK_MONOTONIC;
    int fd = open(KEYPAD, O_RDONLY | O_CLOEXEC);

    (void)arg;
    if (fd < 0) {
        say("ERR %s: no local stop", KEYPAD);
        return NULL;
    }
    ioctl(fd, EVIOCSCLOCKID, &clk); /* the times of mono_us() */
    while (read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        long long t = (long long)ev.input_event_sec * 1000000 + ev.input_event_usec;

        if (ev.type != EV_KEY || ev.value != 1)
            continue; /* presses only, no releases or repeats */
        if (atomic_load(&tx_run) && !atomic_load(&tx_stop) &&
            t > atomic_load(&tx_req_us)) {
            atomic_store(&tx_stop, true);
            say("TX stopped by key %u", ev.code);
        }
    }
    close(fd);
    return NULL;
}

static bool command(char *line)
{
    unsigned v;
    char w[8];

    if (sscanf(line, "ptt %u", &v) == 1) {
        if (v && !tx_active && cfg.s.src == 0) {
            say("ERR no ISSI set");
        } else if (v && !tx_active && cfg.tx_nokey) {
            say("ERR no TX key: SCK %d", cfg.tx_sck); /* never in clear instead */
        } else if (v && !tx_active && cfg.tx_sck && !cfg.s.dmo) {
            say("ERR TX cipher: DMO only");
        } else if (v && !tx_active && (cfg.s.freq < F_MIN_TX || cfg.s.freq > F_MAX_TX)) {
            say("ERR TX only %u-%u MHz", F_MIN_TX / 1000000, F_MAX_TX / 1000000);
        } else if (v && !tx_active) {
            rx_stop();
            atomic_store(&tx_req_us, mono_us());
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
        } else if (cfg.s.src == 0) {
            say("ERR no ISSI set");
        } else if (cfg.tx_nokey) {
            say("ERR no TX key: SCK %d", cfg.tx_sck);
        } else if (cfg.tx_sck && !cfg.s.dmo) {
            say("ERR TX cipher: DMO only");
        } else if (cfg.s.freq < F_MIN_TX || cfg.s.freq > F_MAX_TX) {
            say("ERR TX only %u-%u MHz", F_MIN_TX / 1000000, F_MAX_TX / 1000000);
        } else {
            snprintf(sds_text, sizeof(sds_text), "%s", end + 1);
            cfg.s.sds = sds_text;
            cfg.s.sds_dst = (uint32_t)dst;
            rx_stop();
            atomic_store(&tx_req_us, mono_us());
            atomic_store(&tx_stop, false);
            atomic_store(&tx_run, true);
            tx_active = pthread_create(&tx_t, NULL, tx_thread, NULL) == 0;
            if (!tx_active) {
                atomic_store(&tx_run, false);
                cfg.s.sds = NULL;
                rx_start();
            }
        }
    } else if (!strncmp(line, "power ", 6)) {
        /* a transmit power level: mixer gain and amplitude of a tx_cal entry
         * with its DPD, from the next PTT */
        float w = (float)atof(line + 6), m, a;
        if (tx_active || !cal_txlev_lin(&ctab, w, &m, &a)) {
            say("ERR power");
        } else {
            cfg.txw = w;
            cfg.mix = m;
            cfg.amplitude = a;
            say("SET power %.1f W mixer %.1f amplitude %.2f", (double)w, (double)m, (double)a);
        }
    } else if (sscanf(line, "nr %u", &v) == 1) {
        atomic_store(&nr_mode, (int)v);
    } else if (sscanf(line, "freq %u", &v) == 1) {
        if (v < F_MIN || v > F_MAX || tx_active) {
            say("ERR freq");
        } else {
            rx_stop();
            cfg.s.freq = v;
            rf_tune(v);
            roam_init(&roam, v, cfg.roam_weak, mono_ms());
            rx_start();
        }
    } else if (sscanf(line, "mode %7s", w) == 1 && !tx_active) {
        rx_stop();
        cfg.s.dmo = !strcmp(w, "dmo");
        roam_init(&roam, cfg.s.freq, cfg.roam_weak, mono_ms());
        rx_start();
    } else if (!strncmp(line, "quit", 4)) {
        return false;
    }
    return true;
}

static void usage(const char *p)
{
    fprintf(stderr,
            "usage: %s [-m tmo|dmo] [-f hz] [-c mcc:mnc:cc] [-u ssi] [-g gssi] [-t 2..4]\n"
            "          [-M mixer_db] [-A amplitude] [-w watts] [-C tx_cal.yaml]\n"
            "          [-l lna] [-p pga] [-a att0:att1] [-x ppm] [-T] [-W file] [-K] [-P] [-G]\n"
            "          [-r level] [-E 0|1]\n"
            "  -u  own ISSI, without it nothing is transmitted\n"
            "  -k  DMO: encrypt the transmissions with SCK number N of the key file (DM-2-A).\n"
            "      Encryption may be illegal where you are (amateur bands in many countries):\n"
            "      you are responsible for checking the local rules\n"
            "  -t  TMO speech timeslot, 2 to 4\n"
            "  -T  1 kHz tone instead of the microphone\n"
            "  -K  no LO leakage calibration before each transmission\n"
            "  -P  DMO: keep the board PA on between bursts\n"
            "  -G  no receive AGC: the gains of -l, -p and -a stay\n"
            "  -r  TMO: below this level (dB as LEV) measure the neighbour cells every 3 s\n"
            "      and move to one 6 dB stronger. Without it only a lost cell is searched.\n"
            "      TMO always follows calls to other carriers of the cell (receive only)\n"
            "  -n  2: noise reduction for the microphone\n"
            "  -E  FARGAN off (0) or on (1) for this run, instead of tetra: fargan (-1)\n"
            "  -W  speech from a file (raw 16-bit 8 kHz mono, looped), for tests\n"
            "  -w  a power level in W (0.1 0.2 0.5 1 2 5, at most 1.2 W average): mixer and\n"
            "      amplitude from rf: tx_levels_lin, -M -A ignored (stdin: power W)\n",
            p);
    exit(2);
}

int main(int argc, char **argv)
{
    char buf[256];
    size_t len = 0;
    int opt, ret = 0;
    bool go = true;
    pthread_t wt, st, kt;

    while ((opt = getopt(argc, argv, "m:f:c:u:g:M:A:C:l:p:a:x:TW:KPGt:w:n:k:r:E:")) != -1) {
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
        case 't':
            cfg.s.tn = (uint8_t)atoi(optarg);
            if (cfg.s.tn < 2 || cfg.s.tn > 4)
                usage(argv[0]);
            break;
        case 'M': cfg.mix = (float)atof(optarg); break;
        case 'A': cfg.amplitude = (float)atof(optarg); break;
        case 'w': cfg.txw = (float)atof(optarg); break;
        case 'C': cfg.cal = optarg; break;
        case 'l': cfg.lna = atoi(optarg); break;
        case 'p': cfg.pga = atoi(optarg); break;
        case 'a': sscanf(optarg, "%f:%f", &cfg.atten0, &cfg.atten1); break;
        case 'n': atomic_store(&nr_mode, atoi(optarg)); break;
        case 'x': cfg.ppm = (float)atof(optarg); break;
        case 'r': cfg.roam_weak = (float)atof(optarg); break;
        case 'T': cfg.tone = true; break;
        case 'K': cfg.nocal = true; break;
        case 'P': cfg.nogate = true; break;
        case 'G': cfg.noagc = true; break;
        case 'E': fargan_fixed = atoi(optarg) < 0 ? -1 : atoi(optarg) != 0; break;
        case 'W': cfg.wav = optarg; break;
        case 'k':
            cfg.tx_sck = atoi(optarg);
            if (cfg.tx_sck < 0 || cfg.tx_sck > 30)
                usage(argv[0]);
            break;
        default: usage(argv[0]);
        }
    }
    if (cfg.s.freq < F_MIN || cfg.s.freq > F_MAX)
        usage(argv[0]);

    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGTERM, &sa, NULL);
    cal_tables_load(&ctab, NULL); /* none: no correction */
    if (cfg.txw > 0 && !cal_txlev_lin(&ctab, cfg.txw, &cfg.mix, &cfg.amplitude))
        cfg.txw = 0;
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
    /* -l, -p and -a are the most sensitive gains of the AGC */
    rx_agc_init(&agc, !cfg.noagc, cfg.lna, cfg.pga, cfg.atten0, cfg.atten1);
    atomic_store(&beat_main, now_s());
    if (pthread_create(&wt, NULL, watchdog, NULL) != 0 ||
        pthread_create(&st, NULL, speaker, NULL) != 0 ||
        pthread_create(&kt, NULL, keypad_thread, NULL) != 0) {
        say("ERR threads");
        rf_off();
        return 1;
    }
    nkeys = tk_load(TETRA_KEYS_FILE, keys, TK_MAX); /* TETRA SET, Cipher keys */
    if (nkeys)
        say("KEYS %d", nkeys);
    if (cfg.tx_sck) { /* DMO TX encryption: the SCK of that number */
        cfg.tx_nokey = true;
#if TETRA_ENABLE_CRYPTO
        for (int i = 0; i < nkeys; i++) {
            if (keys[i].type != TK_SCK || keys[i].num != cfg.tx_sck)
                continue;
            cfg.s.sck_no = (uint8_t)cfg.tx_sck;
            cfg.s.alg = (uint8_t)keys[i].alg;
            memcpy(cfg.s.sck, keys[i].k, sizeof(cfg.s.sck));
            cfg.tx_nokey = false;
            break;
        }
#endif
        if (cfg.tx_nokey)
            say("ERR no TX key: SCK %d", cfg.tx_sck);
        else
            say("TXKEY SCK %d TEA%d", cfg.tx_sck, cfg.s.alg);
    }
    roam_init(&roam, cfg.s.freq, cfg.roam_weak, mono_ms());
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
