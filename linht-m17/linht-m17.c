/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-m17: M17 for the LinHT in C, in place of the GNU Radio flowgraph
 * som_m17_ptt.py and its launcher linht-m17-fg. The same options and the
 * same ZMQ messages, for a program that ran the flowgraph before:
 *
 *   ipc:///tmp/bsb_rx            I/Q from zmq_proxy, int32, 125 kS/s
 *   ipc:///tmp/bsb_tx            I/Q to zmq_proxy, 1024 frames a message
 *   ipc:///tmp/fg_aux_data_in    "SOT", "EOT" and ("SMS" . text) from it
 *   ipc:///tmp/fg_aux_data_out   the decoder's fields (src dst type meta sms)
 *
 * The log on stderr has gr-m17's lines, to follow the calls in it.
 *
 * Before each transmission CAN, destination and META come from
 * settings.yaml (channels.vfo_0.extra): META NONE, TEXT (the text in
 * /var/lib/linht/m17-meta-text, up to 4 blocks taking turns) or GNSS (the
 * position from linht-gnssd, the last known one without a fix). A GNSS
 * META is renewed during the transmission, once a second, from the next
 * superframe on.
 *
 * Encryption (M17 spec, Encryption Types): channels.vfo_0.extra.encr_key names
 * a key of /var/lib/linht/m17-cipher-keys (m17_keys.h), AES or the scrambler, for
 * the voice streams sent and received. Then there is no META TEXT or GNSS
 * (the META holds the AES nonce), and SMS stay clear: M17 has no packet
 * encryption. A named key that is not there: nothing is transmitted.
 * Encrypted transmissions may be illegal where you are, for example on the
 * amateur radio bands of many countries: the user is responsible for
 * checking the local rules.
 *
 *   linht-m17 [-o DC] [-S SRC] [-D DST] [-C CAN] [-a AUDIO] [-v]
 *   linht-m17 -r IQ.raw [-w AUDIO.s16]      decode a recording, no radio
 */
#include <alsa/asoundlib.h>
#include <errno.h>
#include <liblinht-ctrl.h>
#include <poll.h>
#include <sx1255.h>
#include <getopt.h>
#include <sys/stat.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>
#include <zmq.h>

#include "vagc.h"
#include "codec2_mod.h" /* Codec2-mod, split-no-doubles: 3200 only, no malloc */
#include "c2fargan.h"  /* Codec2-mod-neural: FARGAN in place of the Codec2 synthesis */
#include "dsp.h"
#include "../linht-cal/caltab.h"
#include "../nr/nr.h"
#include "rx.h"
#include "sign.h"
#include "m17_keys.h"
#include <sys/random.h>
#include "tx.h"
#include "../rxagc/rx_agc.h"
#include "../rxagc/rx_meter.h"

#define SETTINGS "/usr/share/linht/settings.yaml"
#define META_TEXT "/var/lib/linht/m17-meta-text"
#define IPC_RX "ipc:///tmp/bsb_rx"
#define IPC_TX "ipc:///tmp/bsb_tx"
#define IPC_IN "ipc:///tmp/fg_aux_data_in"
#define IPC_OUT "ipc:///tmp/fg_aux_data_out"
#define TX_MSG 1024 /* I/Q frames, zmq_proxy writes only whole ones */
#define AUDIO_RATE 48000
#define C2_SAMPLES 160 /* Codec2 3200: 20 ms at 8 kHz in 8 bytes */
#define FRAME_NS 40000000L

static struct {
    float complex dc;
    char src[10], dst[10];
    int can;
    int meta;   /* -T: META_NONE, META_TEXT_KIND, META_GNSS */
    bool fixed; /* -O: -D, -C and -T, not channels.vfo_0.extra (a memory channel of linht-menu) */
    const char *audio;
} cfg = { .src = "L1NHT", .dst = "@ALL", .audio = "plughw:AUDIO" };

static volatile sig_atomic_t quit;
static void *zctx;

/* ---- small things ------------------------------------------------------- */

static long long mono_ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void sleep_until(long long ns)
{
    struct timespec t = { ns / 1000000000LL, ns % 1000000000LL };

    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL) == EINTR && !quit)
        ;
}

static snd_pcm_t *pcm_open(snd_pcm_stream_t dir, unsigned period)
{
    snd_pcm_t *p;
    int e = snd_pcm_open(&p, cfg.audio, dir, 0);

    if (e < 0) {
        say("M17", "%s: %s", cfg.audio, snd_strerror(e));
        return NULL;
    }
    e = snd_pcm_set_params(p, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1,
                           AUDIO_RATE, 1, period * 1000000ULL * 4 / AUDIO_RATE);
    if (e < 0) {
        say("M17", "%s: %s", cfg.audio, snd_strerror(e));
        snd_pcm_close(p);
        return NULL;
    }
    return p;
}

static struct m17_tx tx; /* the transmitter, defined below */
static void ev(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ---- settings.yaml ------------------------------------------------------ */

/* the value at a path of block mappings, as "channels.vfo_0.extra.dst" */
static bool yaml_get(const char *path, char *out, size_t size)
{
    char keys[8][32], line[512];
    int ind[8], depth = 0, want = 0;
    char want_k[8][32];
    FILE *f;
    bool found = false;

    for (const char *p = path; *p && want < 8; want++) {
        size_t n = strcspn(p, ".");
        snprintf(want_k[want], sizeof(want_k[0]), "%.*s", (int)n, p);
        p += n + (p[n] == '.');
    }
    f = fopen(SETTINGS, "r");
    if (!f)
        return false;
    while (!found && fgets(line, sizeof(line), f)) {
        char *k = line, *c, *v;
        int i = 0;

        while (*k == ' ')
            k++, i++;
        if (!*k || *k == '#' || *k == '\n' || *k == '-')
            continue;
        c = strchr(k, ':');
        if (!c)
            continue;
        *c = 0;
        v = c + 1;
        while (depth > 0 && ind[depth - 1] >= i)
            depth--;
        /* the value, without a comment outside quotes and the quotes */
        while (*v == ' ')
            v++;
        char q = (*v == '"' || *v == '\'') ? *v : 0;
        char *e = v + (q != 0);
        while (*e && *e != '\n' && (q ? *e != q : *e != '#'))
            e++;
        if (q)
            v++;
        else
            while (e > v && (e[-1] == ' ' || e[-1] == '\t'))
                e--;
        *e = 0;
        if (!*v && !q) { /* a mapping */
            if (depth < 8) {
                snprintf(keys[depth], sizeof(keys[0]), "%.31s", k);
                ind[depth++] = i;
            }
            continue;
        }
        if (depth != want - 1 || strcmp(k, want_k[want - 1]))
            continue;
        found = true;
        for (int d = 0; d < depth; d++)
            found &= !strcmp(keys[d], want_k[d]);
        if (found)
            snprintf(out, size, "%s", v);
    }
    fclose(f);
    return found;
}

/* ---- META ---------------------------------------------------------------- */

static sd_bus *bus;
static struct {
    bool have;
    double lat, lon, alt, speed, course;
} pos;

#define GNSS_NAME "org.m17project.linht.Gnss1"
#define GNSS_PATH "/org/m17project/linht/Gnss1"

static double gnss_d(const char *name)
{
    double v = NAN;

    if (sd_bus_get_property_trivial(bus, GNSS_NAME, GNSS_PATH, GNSS_NAME, name, NULL, 'd', &v) < 0)
        return NAN;
    return v;
}

/* the position from linht-gnssd, the last good one is kept */
static void gnss_read(void)
{
    char *fix = NULL;

    if (!bus && sd_bus_open_system(&bus) < 0) {
        bus = NULL;
        return;
    }
    if (sd_bus_get_property_string(bus, GNSS_NAME, GNSS_PATH, GNSS_NAME, "Fix", NULL, &fix) < 0) {
        sd_bus_flush_close_unref(bus); /* opened again next time */
        bus = NULL;
        return;
    }
    double lat = gnss_d("Latitude"), lon = gnss_d("Longitude");
    if (strcmp(fix, "none") && !isnan(lat) && !isnan(lon)) {
        pos.have = true;
        pos.lat = lat;
        pos.lon = lon;
        pos.alt = gnss_d("Altitude");
        pos.speed = gnss_d("Speed");
        pos.course = gnss_d("Course");
    }
    free(fix);
}

static float clampf(double v, float lo, float hi)
{
    return v < lo ? lo : v > hi ? hi : (float)v;
}

/* position META, as libm17's set_LSF_meta_position() and gr-m17's meta_position() */
static void meta_position(uint8_t m[14])
{
    uint8_t valid = M17_GNSS_LAT_LON_VALID;
    uint16_t bearing = 0;

    memset(m, 0, 14);
    if (!isnan(pos.alt))
        valid |= M17_GNSS_ALT_VALID;
    if (!isnan(pos.speed) && !isnan(pos.course)) {
        valid |= M17_GNSS_SPD_BEARING_VALID;
        bearing = (uint16_t)(((long)lround(pos.course) % 360 + 360) % 360);
    }
    m[0] = (15 << 4) | M17_GNSS_STATION_HANDHELD; /* source: other */
    m[1] = (uint8_t)(valid << 4) | ((bearing >> 8) & 1); /* radius 1 m */
    m[2] = bearing & 0xFF;
    int32_t lat = (int32_t)(clampf(pos.lat, -90, 90) / 90.0f * 8388607.0f);
    int32_t lon = (int32_t)(clampf(pos.lon, -180, 180) / 180.0f * 8388607.0f);
    m[3] = (lat >> 16) & 0xFF, m[4] = (lat >> 8) & 0xFF, m[5] = lat & 0xFF;
    m[6] = (lon >> 16) & 0xFF, m[7] = (lon >> 8) & 0xFF, m[8] = lon & 0xFF;
    uint16_t alt = (uint16_t)lroundf((500.0f + clampf(isnan(pos.alt) ? 0 : pos.alt, -500, 32267.5f)) * 2);
    m[9] = alt >> 8, m[10] = alt & 0xFF;
    uint16_t spd = (uint16_t)lroundf(clampf(isnan(pos.speed) ? 0 : pos.speed * 3.6, 0, 2047.5f) * 2);
    m[11] = (spd >> 4) & 0xFF, m[12] = (spd << 4) & 0xF0;
}

enum { META_NONE, META_TEXT_KIND, META_GNSS };

struct tx_setup {
    lsf_t lsf;
    uint8_t meta[META_BLOCKS][14];
    int meta_n, kind;
    bool refuse; /* encryption asked for, but no key (or no random nonce) */
    char why[48];
};

/* the key of channels.vfo_0.extra.encr_key: 1 found, 0 no key named (also
 * null or ~), -1 named but not in the key file */
static int vfo_key(struct m17_key *k)
{
    char v[MK_NAME + 8];

    if (!yaml_get("channels.vfo_0.extra.encr_key", v, sizeof(v)) || !v[0] ||
        !strcmp(v, "null") || !strcmp(v, "~"))
        return 0;
    return mk_find(M17_KEYS_FILE, v, k) ? 1 : -1;
}

/* the station's callsign: settings: callsign, else the M17 source older
 * settings files have, else -S */
static void own_call(char src[10])
{
    char v[64];

    snprintf(src, 10, "%.9s", cfg.src);
    if ((yaml_get("settings.callsign", v, sizeof(v)) && *v) ||
        (yaml_get("channels.vfo_0.extra.src", v, sizeof(v)) && *v))
        snprintf(src, 10, "%.9s", v);
}

/* the LSF and META of the next transmission, from the settings */
static void setup(struct tx_setup *s, bool stream)
{
    char v[64], dst[10], src[10];
    int can = cfg.can, kind = cfg.fixed ? cfg.meta : META_NONE;
    uint16_t type;

    snprintf(dst, sizeof(dst), "%s", cfg.dst);
    own_call(src);
    if (!cfg.fixed && yaml_get("channels.vfo_0.extra.dst", v, sizeof(v)) && *v)
        snprintf(dst, sizeof(dst), "%.9s", v);
    if (!cfg.fixed && yaml_get("channels.vfo_0.extra.can", v, sizeof(v)))
        can = atoi(v) & 15;
    if (!cfg.fixed && yaml_get("channels.vfo_0.extra.meta", v, sizeof(v))) {
        if (!strcasecmp(v, "TEXT"))
            kind = META_TEXT_KIND;
        else if (!strcasecmp(v, "GNSS"))
            kind = META_GNSS;
    }

    memset(s, 0, sizeof(*s));
    if (encode_callsign_bytes(s->lsf.dst, dst))
        encode_callsign_bytes(s->lsf.dst, "@ALL");
    if (encode_callsign_bytes(s->lsf.src, src))
        encode_callsign_bytes(s->lsf.src, "N0CALL");
    s->kind = kind;

    if (kind == META_TEXT_KIND) {
        char t[64] = "LinHT"; /* until the menu saves one */
        FILE *f = fopen(META_TEXT, "r");
        size_t n;

        if (f) {
            n = fread(t, 1, 52, f);
            t[n] = 0;
            fclose(f);
        }
        t[strcspn(t, "\r\n")] = 0;
        n = strlen(t);
        s->meta_n = (int)((n + 12) / 13);
        for (int i = 0; i < s->meta_n; i++) {
            memset(s->meta[i], ' ', 14);
            s->meta[i][0] = (uint8_t)((((1 << s->meta_n) - 1) << 4) | (1 << i));
            memcpy(&s->meta[i][1], &t[i * 13], n - i * 13 < 13 ? n - i * 13 : 13);
        }
    } else if (kind == META_GNSS) {
        gnss_read();
        if (pos.have) {
            meta_position(s->meta[0]);
            s->meta_n = 1;
        }
    }
    type = stream ? M17_TYPE_STREAM | M17_TYPE_VOICE : M17_TYPE_PACKET;
    type |= M17_TYPE_CAN(can);
    /* encrypted voice: the META is the nonce (AES) or empty (scrambler) */
    m17_tx_crypt(&tx, NULL);
    if (stream) {
        struct m17_key k;
        int r = vfo_key(&k);

        if (r < 0) {
            s->refuse = true;
            snprintf(s->why, sizeof(s->why), "no such key in " M17_KEYS_FILE);
        } else if (r > 0) {
            m17_tx_crypt(&tx, &k);
            if (!tx.enc.on) {
                s->refuse = true;
                snprintf(s->why, sizeof(s->why), "a wrong key");
            }
            kind = s->kind = META_NONE;
            s->meta_n = 0;
            memset(s->meta, 0, sizeof(s->meta));
            if (tx.enc.on && k.aes) {
                uint8_t rnd[10];
                lsf_t n;

                /* 32-bit time since 2020, 80 random bits, new each stream */
                if (getrandom(rnd, sizeof(rnd), 0) != (ssize_t)sizeof(rnd)) {
                    s->refuse = true;
                    snprintf(s->why, sizeof(s->why), "no random numbers for the nonce");
                } else {
                    memset(&n, 0, sizeof(n));
                    set_LSF_meta_nonce(&n, time(NULL), rnd);
                    memcpy(s->meta[0], n.meta, 14);
                    s->meta_n = 1;
                }
                memset(rnd, 0, sizeof(rnd));
            }
            type |= m17_crypt_type(&tx.enc);
        }
        memset(&k, 0, sizeof(k));
        if (s->refuse) {
            m17_tx_crypt(&tx, NULL);
            return; /* the caller sends nothing, and no "TX start" in the log */
        }
    }
    if (stream && kind == META_GNSS)
        type |= M17_TYPE_META_POSITION;
    /* signed (channels.vfo_0.extra.signed: true) with the key of SIGN_KEY,
     * the source callsign as the signer; without a key unsigned */
    if (stream) {
        uint8_t key[32];
        bool want = yaml_get("channels.vfo_0.extra.signed", v, sizeof(v)) && !strcmp(v, "true");

        if (want && sign_key_load(key) == 0 && m17_tx_key(&tx, key, src) == 0) {
            type |= M17_TYPE_SIGNED;
        } else {
            if (want)
                ev("ERR signing: no key in " SIGN_KEY ", unsigned");
            m17_tx_key(&tx, NULL, NULL);
        }
        memset(key, 0, sizeof(key));
    }
    s->lsf.type[0] = type >> 8;
    s->lsf.type[1] = type & 0xFF;
    say("M17_ENC", "%s: %s -> %s, CAN %d, META %s%s%s%s", stream ? "TX start" : "SMS", src, dst,
        can, kind == META_TEXT_KIND ? "TEXT" : kind == META_GNSS ? "GNSS" : "NONE",
        kind != META_NONE && !s->meta_n ? " (nothing yet)" : "",
        type & M17_TYPE_SIGNED ? ", signed" : "",
        tx.enc.on ? (tx.enc.aes ? ", AES" : ", scrambled") : "");
}

/* ---- speaker ------------------------------------------------------------- */

#define SPK_N 16
static struct {
    uint8_t c2[SPK_N][16];
    bool good[SPK_N];
    bool first[SPK_N]; /* of a call */
    bool start;        /* the next one is */
    unsigned head, n;
    pthread_mutex_t lock;
} spk = { .lock = PTHREAD_MUTEX_INITIALIZER };
static char spk_who[12]; /* who talks, for the level control (spk.lock) */
static atomic_bool tx_on;

static void on_voice(void *user, const uint8_t c2[16], bool good)
{
    (void)user;
    pthread_mutex_lock(&spk.lock);
    if (spk.n == SPK_N) { /* the sound card is slower: drop the oldest */
        spk.head = (spk.head + 1) % SPK_N;
        spk.n--;
    }
    memcpy(spk.c2[(spk.head + spk.n) % SPK_N], c2, 16);
    spk.good[(spk.head + spk.n) % SPK_N] = good;
    spk.first[(spk.head + spk.n) % SPK_N] = spk.start;
    spk.start = false;
    spk.n++;
    pthread_mutex_unlock(&spk.lock);
}

/* who is heard from now on */
static void spk_talker(const char *who)
{
    pthread_mutex_lock(&spk.lock);
    snprintf(spk_who, sizeof(spk_who), "%s", who);
    pthread_mutex_unlock(&spk.lock);
}

/* settings: m17: fargan, read again when the file has changed: the menu
 * switches it while a call is heard. -E 0|1 sets it for the run instead (a
 * memory channel) */
static int fargan_fixed = -1;

static bool fargan_on(void)
{
    static struct timespec seen;
    static bool on;
    struct stat st;
    char v[16];

    if (fargan_fixed >= 0)
        return fargan_fixed;
    if (stat(SETTINGS, &st) == 0 &&
        (st.st_mtim.tv_sec != seen.tv_sec || st.st_mtim.tv_nsec != seen.tv_nsec)) {
        seen = st.st_mtim;
        on = yaml_get("settings.m17.fargan", v, sizeof(v)) && !strcmp(v, "true");
    }
    return on;
}

static void *speaker(void *arg)
{
    static codec2_decoder_t c2;
    static struct vagc agc;
    char who[12] = "", v[16];
    static float lp[6 * 34], lp16[3 * 34];
    struct dsp_rs up, up16;
    c2f_decoder *nn = NULL; /* made when it is used first */
    bool neural = false;
    snd_pcm_t *p = NULL;
    int16_t pcm[2 * C2_SAMPLES * 6];
    int idle = 0;

    (void)arg;
    /* settings: m17: audio_agc: false leaves the level as it was sent */
    const bool level = !yaml_get("settings.m17.audio_agc", v, sizeof(v)) || strcmp(v, "false");

    vagc_init(&agc);
    codec2_decoder_init(&c2);
    dsp_lowpass(lp, 6 * 34, 3600.0f / AUDIO_RATE, 6);
    dsp_rs_init(&up, 6, 1, lp, 6 * 34);
    dsp_lowpass(lp16, 3 * 34, 7200.0f / AUDIO_RATE, 3); /* FARGAN: 16 kHz */
    dsp_rs_init(&up16, 3, 1, lp16, 3 * 34);
    while (!quit) {
        uint8_t f[16];
        bool good = false, first = false, have;
        unsigned n;

        pthread_mutex_lock(&spk.lock);
        n = spk.n;
        pthread_mutex_unlock(&spk.lock);
        if (!p && (n < 2 || atomic_load(&tx_on))) { /* 80 ms to start with */
            usleep(10000);
            continue;
        }
        if (!p) {
            p = pcm_open(SND_PCM_STREAM_PLAYBACK, 1920);
            idle = 0;
            if (!p) { /* a ringtone of the menu ends when a call begins */
                usleep(200000);
                continue;
            }
        }
        pthread_mutex_lock(&spk.lock);
        have = spk.n > 0;
        if (have) {
            memcpy(f, spk.c2[spk.head], 16);
            good = spk.good[spk.head];
            first = spk.first[spk.head];
            spk.head = (spk.head + 1) % SPK_N;
            spk.n--;
        }
        memcpy(who, spk_who, sizeof(who));
        pthread_mutex_unlock(&spk.lock);
        if (have)
            idle = 0;
        if (++idle > 25 || atomic_load(&tx_on)) { /* 1 s without a frame */
            snd_pcm_drop(p);
            snd_pcm_close(p);
            p = NULL;
            if (level)
                say("M17_DEC", "speech of %s: %.0f dBFS, gain %+.0f dB", who[0] ? who : "?",
                    agc.loud, 20 * log10f(agc.gain));
            continue;
        }
        if (neural != fargan_on()) {
            neural = !neural;
            if (neural && !nn && !(nn = c2f_create())) {
                say("M17_DEC", "FARGAN: no memory");
                neural = false;
            } else
                say("M17_DEC", "speech from %s", neural ? "FARGAN" : "Codec2");
            first = true;
        }
        /* FARGAN goes on from its own output: it starts anew with a call */
        if (neural && first)
            c2f_reset(nn);
        const int bl = neural ? C2F_SAMPLES_PER_FRAME : C2_SAMPLES; /* 20 ms */
        int16_t s[2 * C2F_SAMPLES_PER_FRAME];
        if (have && good) {
            for (int i = 0; i < 2; i++)
                if (neural)
                    c2f_decode(nn, s + i * bl, f + 8 * i);
                else
                    codec2_decode(&c2, s + i * bl, f + 8 * i);
            if (level) {
                vagc_talker(&agc, who);
                vagc_run(&agc, s, bl);
                vagc_run(&agc, s + bl, bl);
            }
        } else
            memset(s, 0, sizeof(s));
        for (int i = 0, o = 0; i < 2 * bl; i++) {
            float y[6];
            int m = dsp_rs_push(neural ? &up16 : &up, s[i], y);
            for (int j = 0; j < m; j++)
                pcm[o++] = (int16_t)(y[j] > 32767 ? 32767 : y[j] < -32768 ? -32768 : y[j]);
        }
        snd_pcm_sframes_t w = snd_pcm_writei(p, pcm, 2 * C2_SAMPLES * 6);
        if (w < 0 && snd_pcm_recover(p, (int)w, 1) < 0) {
            snd_pcm_close(p);
            p = NULL;
        }
    }
    if (p)
        snd_pcm_close(p);
    dsp_rs_free(&up);
    dsp_rs_free(&up16);
    if (nn)
        c2f_destroy(nn);
    return NULL;
}

/* ---- receiver ------------------------------------------------------------ */

static void *zout; /* fields to fg_aux_data_out, used by the receive thread only */
static void radio_sms(const lsf_t *l, const char *sms);

static size_t pmt_sym(uint8_t *b, const char *s)
{
    size_t n = strlen(s);

    b[0] = 0x02; /* symbol */
    b[1] = (uint8_t)(n >> 8);
    b[2] = (uint8_t)n;
    memcpy(&b[3], s, n);
    return 3 + n;
}

static size_t pmt_u8v(uint8_t *b, const uint8_t *v, uint32_t n)
{
    b[0] = 0x0A; /* uniform vector */
    b[1] = 0x00; /* of u8 */
    b[2] = (uint8_t)(n >> 24), b[3] = (uint8_t)(n >> 16), b[4] = (uint8_t)(n >> 8), b[5] = (uint8_t)n;
    b[6] = 0; /* no padding */
    memcpy(&b[7], v, n);
    return 7 + n;
}

/* the dict of gr-m17's 'fields' port, serialized as GNU Radio does */
static void on_fields(void *user, const lsf_t *l, const char *sms)
{
    static uint8_t b[2048];
    char src[10] = "", dst[10] = "";
    size_t n = 0;

    (void)user;
    if (!zout) {
        if (sms)
            radio_sms(l, sms);
        return;
    }
    decode_callsign_bytes(dst, l->dst);
    decode_callsign_bytes(src, l->src);
    b[n++] = 0x09, b[n++] = 0x07, n += pmt_sym(&b[n], "src"), n += pmt_sym(&b[n], src);
    b[n++] = 0x09, b[n++] = 0x07, n += pmt_sym(&b[n], "dst"), n += pmt_sym(&b[n], dst);
    b[n++] = 0x09, b[n++] = 0x07, n += pmt_sym(&b[n], "type"), n += pmt_u8v(&b[n], l->type, 2);
    b[n++] = 0x09, b[n++] = 0x07, n += pmt_sym(&b[n], "meta"), n += pmt_u8v(&b[n], l->meta, 14);
    if (sms && strlen(sms) < sizeof(b) - n - 16)
        b[n++] = 0x09, b[n++] = 0x07, n += pmt_sym(&b[n], "sms"), n += pmt_sym(&b[n], sms);
    b[n++] = 0x06; /* end */
    zmq_send(zout, b, n, ZMQ_DONTWAIT);
}

static struct m17_rx rx;

static void *receiver(void *arg)
{
    void *z = zmq_socket(zctx, ZMQ_SUB);
    static int32_t iq[2 * 4096];
    int t = 200;

    (void)arg;
    zmq_setsockopt(z, ZMQ_SUBSCRIBE, "", 0);
    zmq_setsockopt(z, ZMQ_RCVTIMEO, &t, sizeof(t));
    zmq_connect(z, IPC_RX);
    while (!quit) {
        int n = zmq_recv(z, iq, sizeof(iq), 0);

        if (n < 0)
            continue;
        if (n > (int)sizeof(iq))
            n = sizeof(iq);
        m17_rx_iq(&rx, iq, (unsigned)n / 8);
    }
    zmq_close(z);
    return NULL;
}

/* ---- transmitter --------------------------------------------------------- */

static pthread_mutex_t txl = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t txc = PTHREAD_COND_INITIALIZER;
static bool sot, eot, gnss_new;
static char sms_text[832];
static bool sms;
static uint8_t gnss_meta[14];

/* microphone: 40 ms Codec2 frames, at most 3 waiting */
#define MIC_N 4
static struct {
    uint8_t c2[MIC_N][16];
    unsigned head, n, dropped;
    pthread_mutex_t lock;
} mic = { .lock = PTHREAD_MUTEX_INITIALIZER };
static atomic_bool mic_run;
static atomic_int nr_mode; /* noise reduction, NR_TX: the microphone, from the next PTT */

static void *mic_thread(void *arg)
{
    static codec2_encoder_t c2;
    static float lp[6 * 34];
    struct dsp_rs down;
    int16_t pcm[2 * C2_SAMPLES * 6], s8[2 * C2_SAMPLES];
    float hp_x = 0, hp_y = 0;
    struct nr *nr = atomic_load(&nr_mode) & NR_TX ? nr_open(AUDIO_RATE) : NULL;
    snd_pcm_t *p;

    (void)arg;
    codec2_encoder_init(&c2);
    dsp_lowpass(lp, 6 * 34, 3600.0f / AUDIO_RATE, 1);
    dsp_rs_init(&down, 1, 6, lp, 6 * 34);
    p = pcm_open(SND_PCM_STREAM_CAPTURE, 960);
    while (p && atomic_load(&mic_run)) {
        snd_pcm_sframes_t got = 0;

        while (got < (snd_pcm_sframes_t)(sizeof(pcm) / 2) && atomic_load(&mic_run)) {
            snd_pcm_sframes_t r = snd_pcm_readi(p, pcm + got, sizeof(pcm) / 2 - got);
            if (r < 0) {
                if (snd_pcm_recover(p, (int)r, 1) < 0)
                    goto out;
                continue;
            }
            got += r;
        }
        int o = 0;
        if (nr)
            nr_run16(nr, pcm, (int)got);
        for (int i = 0; i < got; i++) {
            float y[2];
            /* high pass at about 100 Hz, against hum */
            hp_y = 0.987f * (hp_y + pcm[i] - hp_x);
            hp_x = pcm[i];
            if (dsp_rs_push(&down, hp_y, y) && o < 2 * C2_SAMPLES)
                s8[o++] = (int16_t)(y[0] > 32767 ? 32767 : y[0] < -32768 ? -32768 : y[0]);
        }
        if (o < 2 * C2_SAMPLES)
            continue;
        uint8_t f[16];
        codec2_encode(&c2, f, s8);
        codec2_encode(&c2, f + 8, s8 + C2_SAMPLES);
        pthread_mutex_lock(&mic.lock);
        if (mic.n == MIC_N - 1) { /* the clocks drift: keep the delay short */
            mic.head = (mic.head + 1) % MIC_N;
            mic.n--;
            mic.dropped++;
        }
        memcpy(mic.c2[(mic.head + mic.n++) % MIC_N], f, 16);
        pthread_mutex_unlock(&mic.lock);
    }
out:
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    nr_close(nr);
    dsp_rs_free(&down);
    return NULL;
}

/* Codec2 3200 silence, 2 x 20 ms */
static const uint8_t c2_silence[16] = { 0x01, 0x00, 0x09, 0x43, 0x9C, 0xE4, 0x21, 0x08,
                                        0x01, 0x00, 0x09, 0x43, 0x9C, 0xE4, 0x21, 0x08 };

static struct m17_tx tx;
static void *ztx;
static int32_t txbuf[2 * TX_MSG];
static int txfill;

static void send_iq(const int32_t *iq, int n)
{
    while (n > 0) {
        int k = TX_MSG - txfill < n ? TX_MSG - txfill : n;
        memcpy(&txbuf[2 * txfill], iq, 8 * (size_t)k);
        txfill += k;
        iq += 2 * k;
        n -= k;
        if (txfill == TX_MSG) {
            zmq_send(ztx, txbuf, sizeof(txbuf), 0);
            txfill = 0;
        }
    }
}

static void send_sym(const float *sym, int n)
{
    static int32_t iq[2 * TX_IQ_MAX(TX_SMS_SYMBOLS)];

    send_iq(iq, m17_tx_iq(&tx, sym, n, iq));
}

/* the rest of the last message, with the unmodulated carrier */
static void send_flush(void)
{
    int32_t r[2];

    m17_tx_rest(&tx, r);
    while (txfill) {
        txbuf[2 * txfill] = r[0];
        txbuf[2 * txfill + 1] = r[1];
        if (++txfill == TX_MSG) {
            zmq_send(ztx, txbuf, sizeof(txbuf), 0);
            txfill = 0;
        }
    }
}

static void stream(void)
{
    static float sym[TX_FRAME_SYMBOLS];
    struct tx_setup s;
    pthread_t mt;
    long long t;
    int frames = 0;

    setup(&s, true);
    if (s.refuse) {
        say("M17_ENC", "TX refused: encryption, %s", s.why);
        return;
    }
    mic.n = mic.head = mic.dropped = 0;
    atomic_store(&mic_run, true);
    pthread_create(&mt, NULL, mic_thread, NULL);

    /* preamble and LSF (80 ms) right away, then a frame every 40 ms,
     * 30 to 70 ms ahead of what zmq_proxy plays: the EOT fits in tx_sust */
    t = mono_ns();
    send_sym(sym, m17_tx_stream(&tx, &s.lsf, s.meta, s.meta_n, sym));
    t += 55000000L;
    for (;;) {
        uint8_t f[16];
        bool last, have;

        sleep_until(t);
        t += FRAME_NS;
        pthread_mutex_lock(&txl);
        last = eot || quit || m17_tx_full(&tx);
        eot = false;
        if (gnss_new && s.kind == META_GNSS) {
            m17_tx_meta(&tx, gnss_meta);
            gnss_new = false;
        }
        pthread_mutex_unlock(&txl);
        pthread_mutex_lock(&mic.lock);
        have = mic.n > 0;
        if (have) {
            memcpy(f, mic.c2[mic.head], 16);
            mic.head = (mic.head + 1) % MIC_N;
            mic.n--;
        }
        pthread_mutex_unlock(&mic.lock);
        send_sym(sym, m17_tx_frame(&tx, have ? f : c2_silence, last, sym));
        frames++;
        if (last)
            break;
    }
    send_flush();
    atomic_store(&mic_run, false);
    pthread_join(mt, NULL);
    say("M17_ENC", "TX end: %d frames, %.2f s%s", frames, 0.04 * (2 + frames + 1),
        mic.dropped ? ", microphone frames dropped" : "");
}

static void *transmitter(void *arg)
{
    static float sym[TX_SMS_SYMBOLS];

    (void)arg;
    ztx = zmq_socket(zctx, ZMQ_PUB);
    zmq_connect(ztx, IPC_TX);
    for (;;) {
        bool do_sot, do_sms;
        char text[sizeof(sms_text)];

        pthread_mutex_lock(&txl);
        while (!sot && !sms && !quit)
            pthread_cond_wait(&txc, &txl);
        do_sot = sot;
        do_sms = sms;
        sot = sms = false; /* eot stays: it may have come already */
        memcpy(text, sms_text, sizeof(text));
        pthread_mutex_unlock(&txl);
        if (quit)
            break;
        atomic_store(&tx_on, true);
        if (do_sms) {
            struct tx_setup s;

            setup(&s, false);
            say("M17_ENC", "TX start: SMS, %zu bytes: %s", strlen(text), text);
            send_sym(sym, m17_tx_sms(&tx, &s.lsf, text, sym));
            send_flush();
        } else if (do_sot)
            stream();
        atomic_store(&tx_on, false);
    }
    zmq_close(ztx);
    return NULL;
}

/* ---- control over ZMQ ---------------------------------------------------- */

static void control(const uint8_t *b, int n)
{
    pthread_mutex_lock(&txl);
    if (n == 6 && b[0] == 0x02 && !memcmp(&b[3], "SOT", 3)) {
        if (atomic_load(&tx_on))
            say("M17_ENC", "SOT ignored (transmitting)");
        else {
            sot = true;
            eot = false;
        }
    } else if (n == 6 && b[0] == 0x02 && !memcmp(&b[3], "EOT", 3)) {
        eot = true;
    } else if (n >= 10 && b[0] == 0x07 && b[1] == 0x02 && !memcmp(&b[2], "\x00\x03SMS", 5) &&
               b[7] == 0x02) {
        size_t len = (size_t)(b[8] << 8 | b[9]);
        if (len > (size_t)n - 10)
            len = (size_t)n - 10;
        if (len > sizeof(sms_text) - 1)
            len = sizeof(sms_text) - 1;
        if (atomic_load(&tx_on))
            say("M17_ENC", "SMS ignored (transmitting)");
        else if (len) {
            memcpy(sms_text, &b[10], len);
            sms_text[len] = 0;
            sms = true;
        }
    } else
        say("M17_ENC", "Unknown control message ignored");
    pthread_cond_signal(&txc);
    pthread_mutex_unlock(&txl);
}

/* ---- radio mode: linht-m17 runs the SX1255 itself, for linht-menu ------- */
/*
 * As linht-tetra: the chip, hw:SX1255 and the transmit chain belong to this
 * program, the menu talks to it over stdin and stdout, one line each.
 *
 *   commands  ptt 1 | ptt 0 | sms DST TEXT | freq HZ | quit
 *   events    RX m17 HZ | LEV DBFS (the channel, 10 a second) | STAT level DBFS | CALL SRC > DST CAN N TYPE HEX
 *             META none | META text TEXT | META ecd CF1 CF2 | META enc
 *             META pos LAT LON FLAGS ALT SPEED COURSE STATION | META raw HEX
 *             END FRAMES
 *             TEXT SRC > DST TEXT | TX on | TX off ... | SENT ok|FAILED | ERR ...
 * A callsign can have spaces ("SP5WWP  H", a module): they go out as "_",
 * which the M17 alphabet does not have. META comes after CALL and when it
 * changes.
 */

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

static struct {
    bool on;
    uint32_t freq;
    float ppm, mix, att0, att1;
    int lna, pga, dac;
    bool noagc;
} rad = { .freq = 433475000, .mix = -13.5f, .lna = 48, .pga = 24 };
static float txw; /* -P / "power": watts, 0 = -M as given */

static struct rx_agc agc;
static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool rx_run, tx_run, tx_stop;
static atomic_long beat_main, beat_tx, tx_since;
static struct {
    bool stream;
    char dst[10], text[sizeof(sms_text)];
} job;

static long now_s(void)
{
    return (long)(mono_ns() / 1000000000LL);
}

/* one event line for the menu */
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

/* a callsign as one word of an event */
static char *word(char *call)
{
    for (char *c = call; *c; c++)
        if (*c == ' ')
            *c = '_';
    return call;
}

/* an encrypted call: the key of the channel */
static bool on_key(void *user, struct m17_key *k)
{
    (void)user;
    return vfo_key(k) > 0;
}

static void on_call(void *user, const lsf_t *l, int frames)
{
    char src[10] = "", dst[10] = "", talker[10] = "";

    (void)user;
    if (l) {
        pthread_mutex_lock(&spk.lock);
        spk.start = true;
        pthread_mutex_unlock(&spk.lock);
    }
    if (!rad.on)
        return;
    if (!l) {
        ev("END %d", frames);
        return;
    }
    decode_callsign_bytes(dst, l->dst);
    decode_callsign_bytes(src, l->src);
    /* behind a gateway the talker is in the META */
    if (((l->type[1] >> 3) & 15) == 2 << 2)
        decode_callsign_bytes(talker, l->meta);
    spk_talker(talker[0] ? talker : src);
    /* DEC: 1 decrypted, -1 encrypted without a fitting key, 0 clear */
    ev("CALL %s > %s CAN %d TYPE %02X%02X DEC %d", word(src), word(dst),
       (l->type[0] << 8 | l->type[1]) >> 7 & 15, l->type[0], l->type[1], rx.crypt);
}

/* what the META says, as one event, when it is new. The blocks of a longer
 * text (13 bytes each, the first byte says which of which) take turns: the
 * missing ones are "..." until they come. */
static void on_meta(void *user, const lsf_t *l)
{
    static struct {
        uint8_t id[14]; /* DST SRC TYPE of the call */
        uint8_t used, have, t[4][13];
        char last[160];
    } m;
    uint16_t type = (uint16_t)(l->type[0] << 8 | l->type[1]);
    const uint8_t *d = l->meta;
    char s[160] = "none";
    bool any = false;

    (void)user;
    for (int i = 0; i < 14; i++)
        any |= d[i] != 0;
    if (memcmp(m.id, l, sizeof(m.id))) {
        memset(&m, 0, sizeof(m));
        memcpy(m.id, l, sizeof(m.id));
    }
    if ((type >> 3) & 3) {
        snprintf(s, sizeof(s), "enc"); /* a nonce */
    } else if (any && ((type >> 5) & 3) == 0) {
        uint8_t used = d[0] >> 4, now = d[0] & 15;
        int i = now == 1 ? 0 : now == 2 ? 1 : now == 4 ? 2 : now == 8 ? 3 : -1;

        if (i < 0 || !(used & now) || (used & (used + 1))) {
            goto raw;
        } else {
            char *p = s + sprintf(s, "text ");
            if (used != m.used) {
                m.used = used;
                m.have = 0;
            }
            memcpy(m.t[i], d + 1, 13);
            m.have |= now;
            for (i = 0; i < 4 && (used >> i & 1); i++) {
                if (m.have >> i & 1)
                    for (int k = 0; k < 13; k++)
                        *p++ = m.t[i][k] < 0x20 || m.t[i][k] == 0x7F ? ' ' : (char)m.t[i][k];
                else
                    p += sprintf(p, "...");
            }
            while (p > s + 5 && p[-1] == ' ')
                p--;
            *p = '\0';
            if (p == s + 5)
                snprintf(s, sizeof(s), "none");
        }
    } else if (any && ((type >> 5) & 3) == 2) {
        char a[10] = "", b[10] = "";

        decode_callsign_bytes(a, d);
        for (int i = 6; i < 12; i++)
            if (d[i]) { /* Callsign Field 2 is optional */
                decode_callsign_bytes(b, d + 6);
                break;
            }
        snprintf(s, sizeof(s), "ecd %s %s", a[0] ? word(a) : "-", b[0] ? word(b) : "-");
    } else if (any && ((type >> 5) & 3) == 1) {
        uint8_t src, sta, val;
        uint16_t course;
        float lat, lon, alt, speed, radius;

        if (get_LSF_meta_position(&src, &sta, &lat, &lon, &val, &alt, &course, &speed, &radius, l))
            return;
        snprintf(s, sizeof(s), "pos %.5f %.5f %u %.0f %.0f %u %u", (double)lat, (double)lon, val,
                 (double)alt, (double)speed, course, sta);
    } else if (any) {
        char *p;
    raw:
        p = s + sprintf(s, "raw ");
        for (int i = 0; i < 14; i++)
            p += sprintf(p, "%02X", d[i]);
    }
    if (!strcmp(s, m.last))
        return;
    snprintf(m.last, sizeof(m.last), "%s", s);
    say("M17_DEC", "META %s", s);
    if (rad.on)
        ev("META %s", s);
}

static void radio_sms(const lsf_t *l, const char *sms)
{
    char src[10] = "", dst[10] = "", t[840];

    if (!rad.on)
        return;
    decode_callsign_bytes(dst, l->dst);
    decode_callsign_bytes(src, l->src);
    snprintf(t, sizeof(t), "%s", sms);
    for (char *c = t; *c; c++) /* one line */
        if (*c == '\n' || *c == '\r')
            *c = ' ';
    ev("TEXT %s > %s %s", word(src), word(dst), t);
}

/*
 * The signature of a received stream (M17 spec 2.2.0): checked with the
 * public key of the Signer Callsign from SIGN_KEYS. The Timestamp is
 * checked against GNSS time only (a trusted source): 300 s at most, and a
 * hash seen in that window again is a replay. To the menu:
 *   SIG valid|invalid|unknown|missing|unverified SIGNER DST TIME CHECK WARN
 * TIME as YYYY-MM-DDTHH:MM:SSZ (- without), CHECK fresh|old|replay|untimed,
 * WARN signer (the signer is not the originator) or -.
 */
#define SIG_WINDOW 300
static struct {
    uint8_t hash[16][M17SIG_HASH_LEN];
    long t[16];
    int n;
} seen;

static bool gnss_time_valid(void)
{
    sd_bus *b = NULL;
    int v = 0;

    if (sd_bus_open_system(&b) < 0)
        return false;
    if (sd_bus_get_property_trivial(b, GNSS_NAME, GNSS_PATH, GNSS_NAME, "TimeValid", NULL, 'b',
                                    &v) < 0)
        v = 0;
    sd_bus_flush_close_unref(b);
    return v != 0;
}

static void on_sig(void *user, const struct m17_rx_sig *r)
{
    static const char *const st[] = { "valid", "invalid", "unknown", "missing", "unverified" };
    char signer[10] = "-", dst[10] = "-", orig[10] = "", when[24] = "-";
    const char *check = "untimed";
    uint8_t sgn[6], dsb[6], pub[64];
    uint32_t ts = 0;
    int res;

    (void)user;
    if (r->have_auth) {
        time_t t;
        struct tm tm;

        m17sig_auth_parse(r->auth, sgn, dsb, &ts);
        decode_callsign_bytes(signer, sgn);
        decode_callsign_bytes(dst, dsb);
        t = (time_t)ts + M17SIG_EPOCH;
        gmtime_r(&t, &tm);
        strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", &tm);
    }
    if (r->status == RXSIG_MISSING)
        res = 3;
    else if (r->status == RXSIG_UNVERIFIED)
        res = 4;
    else if (sign_pub_find(signer, pub))
        res = 2;
    else
        res = sign_verify(pub, r->hash, r->sig) ? 0 : 1;

    if (res == 0 && gnss_time_valid()) {
        long now = (long)time(NULL), age = now - ((long)ts + M17SIG_EPOCH);

        check = age > SIG_WINDOW || age < -SIG_WINDOW ? "old" : "fresh";
        for (int i = 0; i < seen.n && !strcmp(check, "fresh"); i++)
            if (now - seen.t[i] <= SIG_WINDOW && !memcmp(seen.hash[i], r->hash, M17SIG_HASH_LEN))
                check = "replay";
        if (!strcmp(check, "fresh")) {
            int i = seen.n < 16 ? seen.n++ : (int)(now % 16);
            memcpy(seen.hash[i], r->hash, M17SIG_HASH_LEN);
            seen.t[i] = now;
        }
    }
    /* the originator: Callsign Field 1 of Extended Callsign Data, else SRC */
    {
        uint16_t type = (uint16_t)(rx.lsf.type[0] << 8 | rx.lsf.type[1]);
        if (!((type >> 3) & 3) && ((type >> 5) & 3) == 2)
            decode_callsign_bytes(orig, rx.lsf.meta);
        else
            decode_callsign_bytes(orig, rx.lsf.src);
    }
    say("M17_DEC", "signature %s, signer %s, destination %s, %s, %s", st[res], signer, dst, when,
        check);
    if (rad.on) {
        const char *warn = r->have_auth && strcasecmp(signer, orig) ? "signer" : "-";
        ev("SIG %s %s %s %s %s %s", st[res], word(signer), word(dst), when, check, warn);
    }
}

static uint32_t rf_hz(uint32_t f)
{
    return (uint32_t)llround(f * (1.0 + rad.ppm * 1e-6));
}

/* the CAL tables of settings.yaml (caltab.h): the corrections of RX and TX
 * for f, into the receiver and the transmitter */
static struct cal_tables ctab;

static void cal_for(uint32_t f)
{
    rx.cal_dc = cal_tab_at(&ctab.rxdc, f);
    rx.cal_iq = cal_rx_iq(&ctab, f, rx_agc_pga(&agc, rad.pga));
    tx.iq = cal_tx_iq(&ctab, f, rad.mix);
    tx.dc = cal_tx_dc(&ctab, rad.mix, cfg.dc);
}

static void rf_tune(uint32_t f)
{
    sx1255_set_rx_freq(rf_hz(f));
    sx1255_set_tx_freq(rf_hz(f));
    cal_for(f);
}

static void sx_setup(void)
{
    sx1255_reset();
    sx1255_set_rate(SX1255_RATE_125K);
    rf_tune(rad.freq);
    sx1255_set_lna_gain((uint8_t)rad.lna);
    sx1255_set_pga_gain((uint8_t)rad.pga);
    sx1255_set_dac_gain((int8_t)rad.dac);
    sx1255_set_mixer_gain(rad.mix);
}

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

static int rf_on(void)
{
    sx1255_enable_rx(false);
    sx_setup(); /* without the reset all but the first transmission are noise */
    sx1255_enable_tx(true);
    if (sx1255_wait_pll_lock(true, false, 200000) != 0) {
        sx1255_enable_tx(false);
        return -1;
    }
    atomic_store(&tx_since, now_s());
    atomic_store(&tx_on, true);
    sx1255_enable_tx_pa(true);
    linht_ctrl_tx_rx_switch_set(true);
    linht_ctrl_pa_enable_set(true); /* board PA last */
    linht_ctrl_red_led_set(true);
    return 0;
}

/* a thread hangs or the transmission is too long: off, without its help */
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
            fprintf(stderr, "linht-m17: watchdog\n");
            _exit(3); /* linht-tx-off does the SX1255 */
        }
    }
    return NULL;
}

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

static void *radio_rx(void *arg)
{
    static int32_t raw[2 * 1024];
    snd_pcm_t *p = rf_pcm(RF_CAPTURE, SND_PCM_STREAM_CAPTURE, 1024, 16384, 1);
    long last = now_s();
    double pw = 0;
    long pn = 0;
    struct rx_meter meter;

    (void)arg;
    rx_meter_init(&meter, 125000, 9000);
    rx_agc_reapply(&agc); /* a transmission resets the chip */
    if (p)
        snd_pcm_start(p);
    while (p && atomic_load(&rx_run)) {
        int w = snd_pcm_wait(p, 200);
        snd_pcm_sframes_t n;

        if (w == 0)
            continue;
        n = w < 0 ? w : snd_pcm_readi(p, raw, 1024);
        if (n < 0) {
            if (snd_pcm_recover(p, (int)n, 1) < 0)
                break;
            snd_pcm_start(p);
            continue;
        }
        rx_level_feed("linht-m17", raw, (unsigned)n);
        /* this thread alone touches the gains while receiving: a new PGA
         * gain, a new IQ correction */
        if (rx_agc_poll(&agc))
            rx.cal_iq = cal_rx_iq(&ctab, rad.freq, rx_agc_pga(&agc, rad.pga));
        for (snd_pcm_sframes_t i = 0; i < n; i++) {
            double a = raw[2 * i] / 2147483648.0, b = raw[2 * i + 1] / 2147483648.0;
            pw += a * a + b * b;
            if (rx_meter_push(&meter, (float)a + I * (float)b - rx.cal_dc))
                ev("LEV %.1f", (double)(meter.db + rx_agc_reduction(&agc)));
        }
        pn += n;
        m17_rx_iq(&rx, raw, (unsigned)n);
        if (now_s() != last) {
            last = now_s();
            ev("STAT level %.1f", 10 * log10(pw / (pn ? pn : 1) + 1e-15));
            pw = 0;
            pn = 0;
        }
    }
    m17_rx_reset(&rx);
    if (p) {
        snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    return NULL;
}

static bool rf_write(snd_pcm_t *p, const float *sym, int n, unsigned *under)
{
    static int32_t iq[2 * TX_IQ_MAX(TX_SMS_SYMBOLS)];
    int k = m17_tx_iq(&tx, sym, n, iq), done = 0;

    while (done < k && !quit) {
        snd_pcm_sframes_t w = snd_pcm_writei(p, &iq[2 * done], (snd_pcm_uframes_t)(k - done));

        if (w < 0) {
            (*under)++;
            if (snd_pcm_recover(p, (int)w, 1) < 0)
                return false;
            continue;
        }
        done += (int)w;
    }
    return true;
}

static void *radio_tx(void *arg)
{
    static float sym[TX_SMS_SYMBOLS];
    struct tx_setup s;
    unsigned under = 0;
    int frames = 0;
    long last_stat = 0;
    bool ok = true;
    pthread_t mt;
    bool have_mic = false;
    snd_pcm_t *p;

    (void)arg;
    atomic_store(&beat_tx, now_s());
    setup(&s, job.stream);
    if (s.refuse) { /* never in clear instead */
        ev("ERR encryption: %s, nothing sent", s.why);
        ev("TX off, frames 0 underruns 0 microphone dropped 0 FAILED");
        atomic_store(&tx_run, false);
        return NULL;
    }
    if (!job.stream && job.dst[0] && encode_callsign_bytes(s.lsf.dst, job.dst))
        encode_callsign_bytes(s.lsf.dst, "@ALL");
    p = rf_pcm(RF_PLAYBACK, SND_PCM_STREAM_PLAYBACK, 1024, 8192, 4096);
    if (job.stream) {
        mic.n = mic.head = mic.dropped = 0;
        atomic_store(&mic_run, true);
        have_mic = pthread_create(&mt, NULL, mic_thread, NULL) == 0;
    }
    if (!p || rf_on() != 0) {
        ev("ERR transmitter");
        ok = false;
    }
    if (ok)
        ev("TX on");
    if (ok && !job.stream) {
        ok = rf_write(p, sym, m17_tx_sms(&tx, &s.lsf, job.text, sym), &under);
    } else if (ok) {
        /* the sound card's pace: a frame of the microphone, or silence */
        ok = rf_write(p, sym, m17_tx_stream(&tx, &s.lsf, s.meta, s.meta_n, sym), &under);
        while (ok) {
            uint8_t f[16];
            bool last = atomic_load(&tx_stop) || quit || m17_tx_full(&tx), have;

            atomic_store(&beat_tx, now_s());
            if (now_s() != last_stat) { /* the menu hears from us during TX too */
                last_stat = now_s();
                ev("STAT tx %ld s", last_stat - atomic_load(&tx_since));
            }
            pthread_mutex_lock(&txl);
            if (gnss_new && s.kind == META_GNSS)
                m17_tx_meta(&tx, gnss_meta);
            gnss_new = false;
            pthread_mutex_unlock(&txl);
            pthread_mutex_lock(&mic.lock);
            have = mic.n > 0;
            if (have) {
                memcpy(f, mic.c2[mic.head], 16);
                mic.head = (mic.head + 1) % MIC_N;
                mic.n--;
            }
            pthread_mutex_unlock(&mic.lock);
            ok = rf_write(p, sym, m17_tx_frame(&tx, have ? f : c2_silence, last, sym), &under);
            frames++;
            if (last)
                break;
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
    if (!job.stream)
        ev("SENT %s", ok ? "ok" : "FAILED");
    ev("TX off, frames %d underruns %u microphone dropped %u%s", frames, under, mic.dropped,
       ok ? "" : " FAILED");
    say("M17_ENC", "TX end: %d frames", frames);
    atomic_store(&tx_run, false);
    return NULL;
}

static pthread_t rx_t, tx_t;
static bool rx_active, tx_active;

static void radio_rx_start(void)
{
    sx1255_enable_rx(true);
    atomic_store(&rx_run, true);
    rx_active = pthread_create(&rx_t, NULL, radio_rx, NULL) == 0;
    ev("RX m17 %u", rad.freq);
}

static void radio_rx_stop(void)
{
    atomic_store(&rx_run, false);
    if (rx_active)
        pthread_join(rx_t, NULL);
    rx_active = false;
}

static void radio_tx_start(bool stream)
{
    job.stream = stream;
    radio_rx_stop();
    atomic_store(&tx_stop, false);
    atomic_store(&tx_run, true);
    tx_active = pthread_create(&tx_t, NULL, radio_tx, NULL) == 0;
    if (!tx_active) {
        atomic_store(&tx_run, false);
        radio_rx_start();
    }
}

static bool radio_command(char *line)
{
    unsigned v;
    bool tx_ok = rad.freq >= F_MIN_TX && rad.freq <= F_MAX_TX;

    if (sscanf(line, "ptt %u", &v) == 1) {
        if (v && !tx_active && !tx_ok)
            ev("ERR TX only %u-%u MHz", F_MIN_TX / 1000000, F_MAX_TX / 1000000);
        else if (v && !tx_active)
            radio_tx_start(true);
        else if (!v)
            atomic_store(&tx_stop, true);
    } else if (!strncmp(line, "sms ", 4)) {
        char dst[16];
        int n = 0;

        if (tx_active || sscanf(line + 4, "%15s %n", dst, &n) != 1 || !n || !line[4 + n])
            ev("ERR sms");
        else if (!tx_ok)
            ev("ERR TX only %u-%u MHz", F_MIN_TX / 1000000, F_MAX_TX / 1000000);
        else {
            snprintf(job.dst, sizeof(job.dst), "%.9s", dst);
            snprintf(job.text, sizeof(job.text), "%s", line + 4 + n);
            say("M17_ENC", "TX start: SMS to %s, %zu bytes", job.dst, strlen(job.text));
            radio_tx_start(false);
        }
    } else if (!strncmp(line, "power ", 6)) {
        /* a transmit power level (caltab.h tx_levels), from the next PTT */
        float w = (float)atof(line + 6), m, sc;
        if (tx_active || !cal_txlev(&ctab, w, &m, &sc)) {
            ev("ERR power");
        } else {
            txw = w;
            rad.mix = m;
            tx.scale = sc;
            cal_for(rad.freq); /* the IQ and LO corrections at this mixer gain */
            ev("SET power %.1f W mixer %.1f scale %.3f", (double)w, (double)m, (double)sc);
        }
    } else if (sscanf(line, "nr %u", &v) == 1) {
        atomic_store(&nr_mode, (int)v);
    } else if (sscanf(line, "freq %u", &v) == 1) {
        if (v < F_MIN || v > F_MAX || tx_active) {
            ev("ERR freq");
        } else {
            radio_rx_stop();
            rad.freq = v;
            rf_tune(v);
            radio_rx_start();
        }
    } else if (!strncmp(line, "quit", 4)) {
        return false;
    }
    return true;
}

static int radio(void)
{
    char buf[1024];
    size_t len = 0;
    bool go = true;
    pthread_t wt, st;
    long long next_gnss = 0;

    if (sx1255_init(SPI_DEV, GPIO_CHIP, SX_RST_PIN) != 0) {
        ev("ERR SX1255");
        return 1;
    }
    sx_setup();
    rf_off();
    if (linht_ctrl_atten_init() == 0) {
        linht_ctrl_atten_set(1, rad.att0);
        linht_ctrl_atten_set(2, rad.att1);
    }
    /* -l, -p and -A are the most sensitive gains of the AGC */
    rx_agc_init(&agc, !rad.noagc, rad.lna, rad.pga, rad.att0, rad.att1);
    atomic_store(&beat_main, now_s());
    if (pthread_create(&wt, NULL, watchdog, NULL) != 0 ||
        pthread_create(&st, NULL, speaker, NULL) != 0) {
        ev("ERR threads");
        rf_off();
        return 1;
    }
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
        /* a GNSS META during the transmission: a new position once a second */
        if (tx_active && job.stream && mono_ns() >= next_gnss) {
            char v[16];
            next_gnss = mono_ns() + 1000000000LL;
            if (yaml_get("channels.vfo_0.extra.meta", v, sizeof(v)) && !strcasecmp(v, "GNSS")) {
                gnss_read();
                if (pos.have) {
                    pthread_mutex_lock(&txl);
                    meta_position(gnss_meta);
                    gnss_new = true;
                    pthread_mutex_unlock(&txl);
                }
            }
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
    quit = 1; /* the speaker thread */
    pthread_join(st, NULL);
    return 0;
}

/* ---- the LO leakage of the transmitter, through the chip's loopback ----- */
/*
 * As linht-tetra does before each transmission: the SX1255 loops its TX
 * back into its RX inside the chip, the board PA is off and the TX/RX
 * switch at RX, so nothing goes out. The receiver is tuned 20 kHz away,
 * the leakage (the carrier the DC makes) is measured there, and a fit of
 * a bowl through six points finds the DC correction with the least of it.
 * Rounds of 0.04, 0.01 and 0.0025 from -o on. The result goes to stdout:
 * "CAL lo I Q DB", DB the leakage after against before, or "ERR ...".
 */

#define CAL_OFS 20000.0
#define CAL_N 512
static snd_pcm_t *cal_pl, *cal_cp;

static double cal_level(float complex v)
{
    static int32_t ob[2 * CAL_N], ib[2 * CAL_N];
    double complex acc = 0;
    int k = 0;

    for (int i = 0; i < CAL_N; i++) {
        ob[2 * i] = (int32_t)(fminf(0.99f, fmaxf(-0.99f, crealf(v))) * 2147483647.f);
        ob[2 * i + 1] = (int32_t)(fminf(0.99f, fmaxf(-0.99f, cimagf(v))) * 2147483647.f);
    }
    /* 8 blocks (33 ms) settle through the buffers, 4 are measured */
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

            acc += x * cexp(I * 2 * M_PI * CAL_OFS * k / TX_RATE);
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

/* one round around *dc: the leakage there (p0), and after if it improved */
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

static int lo_cal(void)
{
    static const float steps[3] = { 0.04f, 0.01f, 0.0025f };
    float complex dc = cfg.dc;
    double first = -1, last = -1, p0, after;
    int ret = 1;

    if (sx1255_init(SPI_DEV, GPIO_CHIP, SX_RST_PIN) != 0) {
        ev("ERR SX1255");
        return 1;
    }
    linht_ctrl_pa_enable_set(false); /* nothing to the antenna */
    linht_ctrl_tx_rx_switch_set(false);
    sx_setup();
    sx1255_set_rx_freq(rf_hz(rad.freq) + (uint32_t)CAL_OFS);
    sx1255_enable_rx(true);
    sx1255_enable_tx(true);
    if (sx1255_wait_pll_lock(true, true, 200000) != 0) {
        ev("ERR no PLL lock");
        goto out;
    }
    sx1255_enable_tx_pa(true); /* the chip's driver only */
    sx1255_enable_rf_loopback(true);
    cal_pl = rf_pcm(RF_PLAYBACK, SND_PCM_STREAM_PLAYBACK, CAL_N, 4 * CAL_N, CAL_N);
    cal_cp = rf_pcm(RF_CAPTURE, SND_PCM_STREAM_CAPTURE, CAL_N, 16 * CAL_N, 1);
    if (!cal_pl || !cal_cp)
        goto out;
    snd_pcm_start(cal_cp);
    for (int r = 0; r < 3; r++) {
        if (!cal_round(&dc, steps[r], &p0, &after)) {
            ev("ERR sound card");
            goto out;
        }
        if (first < 0)
            first = p0;
        last = after >= 0 && after < p0 ? after : p0;
        say("M17", "LO round %d: %.4f %+.4fj, %.1f dB", r + 1, crealf(dc), cimagf(dc),
            10 * log10(last / first));
    }
    ev("CAL lo %.4f %.4f %.1f", crealf(dc), cimagf(dc), 10 * log10(last / first));
    ret = 0;
out:
    if (cal_pl)
        snd_pcm_close(cal_pl);
    if (cal_cp)
        snd_pcm_close(cal_cp);
    sx1255_enable_rf_loopback(false);
    sx1255_enable_tx_pa(false);
    sx1255_enable_tx(false);
    sx1255_enable_rx(false);
    rf_off();
    sx1255_cleanup();
    return ret;
}

/* ---- main ---------------------------------------------------------------- */

static void on_signal(int s)
{
    (void)s;
    quit = 1;
}

/* fargan: OUT is 16 kHz, else 8 kHz */
static int offline(const char *in, const char *out, bool fargan)
{
    FILE *f = fopen(in, "rb"), *w = out ? fopen(out, "wb") : NULL;
    static int32_t iq[2 * 4096];
    static codec2_decoder_t c2;
    c2f_decoder *nn = fargan ? c2f_create() : NULL;
    const int bl = nn ? C2F_SAMPLES_PER_FRAME : C2_SAMPLES;
    size_t n;

    codec2_decoder_init(&c2);

    if (!f || (out && !w)) {
        perror(f ? out : in);
        return 1;
    }
    while ((n = fread(iq, 8, 4096, f)) > 0) {
        m17_rx_iq(&rx, iq, (unsigned)n);
        pthread_mutex_lock(&spk.lock);
        while (spk.n) {
            int16_t s[2 * C2F_SAMPLES_PER_FRAME] = { 0 };
            if (nn && spk.first[spk.head])
                c2f_reset(nn);
            for (int i = 0; i < 2 && spk.good[spk.head]; i++)
                if (nn)
                    c2f_decode(nn, s + i * bl, spk.c2[spk.head] + 8 * i);
                else
                    codec2_decode(&c2, s + i * bl, spk.c2[spk.head] + 8 * i);
            if (w)
                fwrite(s, 2, 2 * (size_t)bl, w);
            spk.head = (spk.head + 1) % SPK_N;
            spk.n--;
        }
        pthread_mutex_unlock(&spk.lock);
    }
    m17_rx_reset(&rx);
    if (nn)
        c2f_destroy(nn);
    fclose(f);
    if (w)
        fclose(w);
    return 0;
}

static void usage(const char *p)
{
    fprintf(stderr,
            "usage: %s [-o DC] [-S SRC] [-D DST] [-C CAN] [-T META] [-O] [-a AUDIO] [-v]\n"
            "       %s -R [-f HZ] [-x PPM] [-l LNA] [-p PGA] [-A ATT0:ATT1] [-M MIX] [-d DAC] [-G]\n"
            "             [-o DC] [-S SRC] [-a AUDIO] [-v]\n"
            "       %s -L [-f HZ] [-x PPM] [-M MIX] [-d DAC] [-o DC]\n"
            "       %s -r IQ.raw [-w AUDIO.s16 [-F]] [-v]\n"
            "  -o  DC correction of the transmitter, as 0.0430+0.0310j\n"
            "  -E  FARGAN off (0) or on (1) for this run, instead of settings: m17: fargan\n"
            "  -O  -D, -C and -T (META: none, text, gnss) instead of channels.vfo_0.extra\n"
            "      of settings.yaml (a memory channel)\n"
            "  -S  source callsign, -D destination, -C CAN, used when settings.yaml\n"
            "      does not have them\n"
            "  -a  ALSA device for the microphone and the speaker (plughw:AUDIO)\n"
            "  -r  decode a recording (int32 I/Q at 125 kS/s), -w its audio\n"
            "      (16-bit 8 kHz mono, with -F 16 kHz from FARGAN)\n"
            "  -L  measure the LO leakage of the transmitter through the chip's\n"
            "      loopback (nothing goes out) from -o on, with -f -x -M -d: prints\n"
            "      CAL lo I Q DB, the DC correction for -o and settings rf i_dc q_dc\n"
            "  -R  radio: the SX1255 and hw:SX1255 here, commands on stdin and\n"
            "      events on stdout (linht-menu), -f frequency, -x correction (ppm),\n"
            "      -l -p -A receive gains and attenuators, -M -d mixer and DAC gain\n"
            "      -P a power level in W (0.1 0.2 0.5 1 2 5, rf: tx_levels), -M ignored\n"
            "      (stdin: power W)\n"
            "      (dB), -G no receive AGC\n"
            "  -K  a new signing key pair for the source callsign: the private key\n"
            "      into " SIGN_KEY " (root only), the public one into\n"
            "      " SIGN_KEYS "; prints CALLSIGN X||Y. -k prints it again,\n"
            "      -U after a change of the callsign: the own key under the new one\n"
            "  -v  more in the log\n",
            p, p, p, p);
}

int main(int argc, char **argv)
{
    struct m17_rx_cb cb = { on_fields, on_voice, on_call, on_sig, on_meta, on_key };
    const char *rec = NULL, *wav = NULL;
    bool fargan = false;
    pthread_t rt, st, tt;
    int c;

    bool cal = false;
    char keyop = 0; /* -K a new signing key, -k its public key, -U a new callsign */

    while ((c = getopt(argc, argv, "o:S:D:C:T:OE:a:r:w:FvhRLf:x:l:p:A:M:P:d:GKkUn:")) != -1) {
        switch (c) {
        case 'o': {
            float re = 0, im = 0;
            if (sscanf(optarg, "%f%fj", &re, &im) >= 1)
                cfg.dc = re + im * I;
            break;
        }
        case 'S': snprintf(cfg.src, sizeof(cfg.src), "%s", optarg); break;
        case 'D': snprintf(cfg.dst, sizeof(cfg.dst), "%s", optarg); break;
        case 'C': cfg.can = atoi(optarg) & 15; break;
        case 'T':
            cfg.meta = !strcasecmp(optarg, "text") ? META_TEXT_KIND : !strcasecmp(optarg, "gnss") ? META_GNSS : META_NONE;
            break;
        case 'O': cfg.fixed = true; break;
        case 'E': fargan_fixed = atoi(optarg) != 0; break;
        case 'a': cfg.audio = optarg; break;
        case 'r': rec = optarg; break;
        case 'w': wav = optarg; break;
        case 'F': fargan = true; break;
        case 'v': verbose = 1; break;
        case 'R': rad.on = true; break;
        case 'L': cal = true; break;
        case 'f': rad.freq = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'n': atomic_store(&nr_mode, atoi(optarg)); break; /* 2: noise reduction, microphone */
        case 'x': rad.ppm = (float)atof(optarg); break;
        case 'l': rad.lna = atoi(optarg); break;
        case 'p': rad.pga = atoi(optarg); break;
        case 'A': sscanf(optarg, "%f:%f", &rad.att0, &rad.att1); break;
        case 'M': rad.mix = (float)atof(optarg); break;
        case 'P': txw = (float)atof(optarg); break;
        case 'd': rad.dac = atoi(optarg); break;
        case 'G': rad.noagc = true; break;
        case 'K': keyop = 'K'; break;
        case 'k': keyop = 'k'; break;
        case 'U': keyop = 'U'; break;
        default: usage(argv[0]); return c == 'h' ? 0 : 1;
        }
    }
    if (keyop) {
        /* the signing key: a new pair for the own callsign, or the public
         * key of the one there is, with -U put under the own callsign */
        char pub[129], src[10];

        own_call(src);
        if (keyop == 'K' ? sign_keygen(src, pub) : sign_pub_own(pub)) {
            fprintf(stderr, "linht-m17: %s\n", keyop == 'K' ? "could not write the key files" :
                                                             "no key in " SIGN_KEY);
            return 1;
        }
        if (keyop == 'U' && sign_pub_put(src, pub)) {
            fprintf(stderr, "linht-m17: could not write " SIGN_KEYS "\n");
            return 1;
        }
        printf("%s %s\n", src, pub);
        return 0;
    }
    if (m17_rx_init(&rx, &cb, NULL) || m17_tx_init(&tx, cfg.dc)) {
        say("M17", "out of memory");
        return 1;
    }
    cal_tables_load(&ctab, NULL); /* none: no correction */
    if (txw > 0 && !cal_txlev(&ctab, txw, &rad.mix, &tx.scale))
        txw = 0;
    cal_for(rad.freq);
    if (rec)
        return offline(rec, wav, fargan);
    if (cal) {
        if (rad.freq < F_MIN || rad.freq > F_MAX) {
            usage(argv[0]);
            return 1;
        }
        return lo_cal();
    }
    if (rad.on) {
        if (rad.freq < F_MIN || rad.freq > F_MAX) {
            usage(argv[0]);
            return 1;
        }
        signal(SIGINT, on_signal);
        signal(SIGTERM, on_signal);
        signal(SIGHUP, on_signal);
        signal(SIGPIPE, SIG_IGN);
        say("M17", "radio: %u Hz, %s", rad.freq, rad.noagc ? "no AGC" : "AGC");
        return radio();
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    zctx = zmq_ctx_new();
    void *zin = zmq_socket(zctx, ZMQ_SUB);
    zout = zmq_socket(zctx, ZMQ_PUB);
    zmq_setsockopt(zin, ZMQ_SUBSCRIBE, "", 0);
    if (zmq_bind(zin, IPC_IN) || zmq_bind(zout, IPC_OUT)) {
        say("M17", "ZMQ: %s", zmq_strerror(zmq_errno()));
        return 1;
    }
    pthread_create(&rt, NULL, receiver, NULL);
    pthread_create(&st, NULL, speaker, NULL);
    pthread_create(&tt, NULL, transmitter, NULL);
    say("M17_DEC", "Ready: C decoder, Viterbi threshold %.1f", rx.vt);
    say("M17_ENC", "Ready: %s, DC %+.4f%+.4fj", cfg.src, crealf(cfg.dc), cimagf(cfg.dc));

    long long next_gnss = 0;
    while (!quit) {
        zmq_pollitem_t it = { zin, 0, ZMQ_POLLIN, 0 };
        static uint8_t b[1024];

        if (zmq_poll(&it, 1, 200) > 0) {
            int n = zmq_recv(zin, b, sizeof(b), 0);
            if (n > (int)sizeof(b))
                n = sizeof(b);
            if (n > 0)
                control(b, n);
        }
        /* a GNSS META during the transmission: a new position once a second */
        if (atomic_load(&tx_on) && mono_ns() >= next_gnss) {
            char v[16];
            next_gnss = mono_ns() + 1000000000LL;
            if (yaml_get("channels.vfo_0.extra.meta", v, sizeof(v)) && !strcasecmp(v, "GNSS")) {
                gnss_read();
                if (pos.have) {
                    pthread_mutex_lock(&txl);
                    meta_position(gnss_meta);
                    gnss_new = true;
                    pthread_mutex_unlock(&txl);
                }
            }
        }
    }

    pthread_mutex_lock(&txl);
    pthread_cond_signal(&txc);
    pthread_mutex_unlock(&txl);
    pthread_join(tt, NULL);
    pthread_join(rt, NULL);
    pthread_join(st, NULL);
    m17_rx_reset(&rx);
    zmq_close(zin);
    zmq_close(zout);
    zmq_ctx_term(zctx);
    if (bus)
        sd_bus_flush_close_unref(bus);
    return 0;
}
