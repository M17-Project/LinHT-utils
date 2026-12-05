/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-m17: M17 for the LinHT in C, in place of the GNU Radio flowgraph
 * som_m17_ptt.py and its launcher linht-m17-fg. The same options and the
 * same ZMQ messages, so gui_test runs it as it ran the flowgraph:
 *
 *   ipc:///tmp/bsb_rx            I/Q from zmq_proxy, int32, 125 kS/s
 *   ipc:///tmp/bsb_tx            I/Q to zmq_proxy, 1024 frames a message
 *   ipc:///tmp/fg_aux_data_in    "SOT", "EOT" and ("SMS" . text) from gui_test
 *   ipc:///tmp/fg_aux_data_out   the decoder's fields (src dst type meta sms)
 *
 * The log on stderr has gr-m17's lines, gui_test follows the calls in it.
 *
 * Before each transmission CAN, destination and META come from
 * settings.yaml (channels.vfo_0.extra): META NONE, TEXT (the text in
 * /var/lib/linht/m17-meta-text, up to 4 blocks taking turns) or GNSS (the
 * position from linht-gnssd, the last known one without a fix). A GNSS
 * META is renewed during the transmission, once a second, from the next
 * superframe on.
 *
 *   linht-m17 [-o DC] [-S SRC] [-D DST] [-C CAN] [-a AUDIO] [-v]
 *   linht-m17 -r IQ.raw [-w AUDIO.s16]      decode a recording, no radio
 */
#include <alsa/asoundlib.h>
#include <errno.h>
#include <getopt.h>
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

#include "codec2_mod.h" /* Codec2-mod, split-no-doubles: 3200 only, no malloc */
#include "dsp.h"
#include "rx.h"
#include "tx.h"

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
};

/* the LSF and META of the next transmission, from the settings */
static void setup(struct tx_setup *s, bool stream)
{
    char v[64], dst[10], src[10];
    int can = cfg.can, kind = META_NONE;
    uint16_t type;

    snprintf(dst, sizeof(dst), "%s", cfg.dst);
    snprintf(src, sizeof(src), "%s", cfg.src);
    if (yaml_get("channels.vfo_0.extra.dst", v, sizeof(v)) && *v)
        snprintf(dst, sizeof(dst), "%.9s", v);
    if (yaml_get("channels.vfo_0.extra.src", v, sizeof(v)) && *v)
        snprintf(src, sizeof(src), "%.9s", v);
    if (yaml_get("channels.vfo_0.extra.can", v, sizeof(v)))
        can = atoi(v) & 15;
    if (yaml_get("channels.vfo_0.extra.meta", v, sizeof(v))) {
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
        char t[64] = "";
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
    if (stream && kind == META_GNSS)
        type |= M17_TYPE_META_POSITION;
    s->lsf.type[0] = type >> 8;
    s->lsf.type[1] = type & 0xFF;
    say("M17_ENC", "%s: %s -> %s, CAN %d, META %s%s", stream ? "TX start" : "SMS", src, dst, can,
        kind == META_TEXT_KIND ? "TEXT" : kind == META_GNSS ? "GNSS" : "NONE",
        kind != META_NONE && !s->meta_n ? " (nothing yet)" : "");
}

/* ---- speaker ------------------------------------------------------------- */

#define SPK_N 16
static struct {
    uint8_t c2[SPK_N][16];
    bool good[SPK_N];
    unsigned head, n;
    pthread_mutex_t lock;
} spk = { .lock = PTHREAD_MUTEX_INITIALIZER };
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
    spk.n++;
    pthread_mutex_unlock(&spk.lock);
}

static void *speaker(void *arg)
{
    static codec2_decoder_t c2;
    static float lp[6 * 34];
    struct dsp_rs up;
    snd_pcm_t *p = NULL;
    int16_t pcm[2 * C2_SAMPLES * 6];
    int idle = 0;

    (void)arg;
    codec2_decoder_init(&c2);
    dsp_lowpass(lp, 6 * 34, 3600.0f / AUDIO_RATE, 6);
    dsp_rs_init(&up, 6, 1, lp, 6 * 34);
    while (!quit) {
        uint8_t f[16];
        bool good = false, have;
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
            if (!p) {
                sleep(1);
                continue;
            }
        }
        pthread_mutex_lock(&spk.lock);
        have = spk.n > 0;
        if (have) {
            memcpy(f, spk.c2[spk.head], 16);
            good = spk.good[spk.head];
            spk.head = (spk.head + 1) % SPK_N;
            spk.n--;
        }
        pthread_mutex_unlock(&spk.lock);
        if (have)
            idle = 0;
        if (++idle > 25 || atomic_load(&tx_on)) { /* 1 s without a frame */
            snd_pcm_drop(p);
            snd_pcm_close(p);
            p = NULL;
            continue;
        }
        int16_t s8[2 * C2_SAMPLES];
        if (have && good) {
            codec2_decode(&c2, s8, f);
            codec2_decode(&c2, s8 + C2_SAMPLES, f + 8);
        } else
            memset(s8, 0, sizeof(s8));
        for (int i = 0, o = 0; i < 2 * C2_SAMPLES; i++) {
            float y[6];
            int m = dsp_rs_push(&up, s8[i], y);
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
    return NULL;
}

/* ---- receiver ------------------------------------------------------------ */

static void *zout; /* fields to gui_test, used by the receive thread only */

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
    if (!zout)
        return;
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

static void *mic_thread(void *arg)
{
    static codec2_encoder_t c2;
    static float lp[6 * 34];
    struct dsp_rs down;
    int16_t pcm[2 * C2_SAMPLES * 6], s8[2 * C2_SAMPLES];
    float hp_x = 0, hp_y = 0;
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
    static float sym[3 * SYM_PER_FRA];
    struct tx_setup s;
    pthread_t mt;
    long long t;
    int frames = 0;

    setup(&s, true);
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
        last = eot || quit;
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

/* ---- control from gui_test ----------------------------------------------- */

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

/* ---- main ---------------------------------------------------------------- */

static void on_signal(int s)
{
    (void)s;
    quit = 1;
}

static int offline(const char *in, const char *out)
{
    FILE *f = fopen(in, "rb"), *w = out ? fopen(out, "wb") : NULL;
    static int32_t iq[2 * 4096];
    static codec2_decoder_t c2;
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
            int16_t s8[2 * C2_SAMPLES] = { 0 };
            if (spk.good[spk.head]) {
                codec2_decode(&c2, s8, spk.c2[spk.head]);
                codec2_decode(&c2, s8 + C2_SAMPLES, spk.c2[spk.head] + 8);
            }
            if (w)
                fwrite(s8, 2, 2 * C2_SAMPLES, w);
            spk.head = (spk.head + 1) % SPK_N;
            spk.n--;
        }
        pthread_mutex_unlock(&spk.lock);
    }
    m17_rx_reset(&rx);
    fclose(f);
    if (w)
        fclose(w);
    return 0;
}

static void usage(const char *p)
{
    fprintf(stderr,
            "usage: %s [-o DC] [-S SRC] [-D DST] [-C CAN] [-a AUDIO] [-v]\n"
            "       %s -r IQ.raw [-w AUDIO.s16] [-v]\n"
            "  -o  DC correction of the transmitter, as 0.0430+0.0310j\n"
            "  -S  source callsign, -D destination, -C CAN, used when settings.yaml\n"
            "      does not have them\n"
            "  -a  ALSA device for the microphone and the speaker (plughw:AUDIO)\n"
            "  -r  decode a recording (int32 I/Q at 125 kS/s), -w its audio\n"
            "      (16-bit 8 kHz mono)\n"
            "  -v  more in the log\n",
            p, p);
}

int main(int argc, char **argv)
{
    struct m17_rx_cb cb = { on_fields, on_voice };
    const char *rec = NULL, *wav = NULL;
    pthread_t rt, st, tt;
    int c;

    while ((c = getopt(argc, argv, "o:S:D:C:a:r:w:vh")) != -1) {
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
        case 'a': cfg.audio = optarg; break;
        case 'r': rec = optarg; break;
        case 'w': wav = optarg; break;
        case 'v': verbose = 1; break;
        default: usage(argv[0]); return c == 'h' ? 0 : 1;
        }
    }
    if (m17_rx_init(&rx, &cb, NULL) || m17_tx_init(&tx, cfg.dc)) {
        say("M17", "out of memory");
        return 1;
    }
    if (rec)
        return offline(rec, wav);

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
