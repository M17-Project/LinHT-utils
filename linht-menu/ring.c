/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ring.c: see ring.h */
#include "ring.h"

#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#ifndef RING_TEST
#include <alsa/asoundlib.h>
#include <raylib.h> /* it decodes MP3, OGG and WAV, also without an audio device of its own */
#include <sys/stat.h>
#endif

#define SR 48000
#define SECONDS 12 /* of a melody, at most */
#define FILE_SECONDS 30 /* of a sound file, a longer one is faded out there */
#define FILE_MAX (5 << 20) /* bytes: the whole file is decoded, in memory */
#define LEVEL 0.4  /* of full scale */

/* old tunes, free for a long time, and Morse. With a path: a sound file of the
 * image (LinHT-share) */
static const struct {
    const char *name, *tune;
} own[] = {
    { "Beep", "Beep:d=16,o=7,b=140:e,32p,e" },
    { "Morse SMS", "/usr/share/linht/sounds/sms.wav" }, /* recorded by OE3ANC */
    { "Morse 73", "73:d=16,o=6,b=190:8a.,p,8a.,p,a,p,a,p,a,8p.,a,p,a,p,a,p,8a.,p,8a." },
    { "Fur Elise", "Elise:d=8,o=6,b=130:e,d#,e,d#,e,b5,d,c,4a5" },
    { "William Tell", "Tell:d=8,o=6,b=150:16c,16c,c,16c,16c,c,16c,16c,f,g,a,16c,16c,c,16c,16c,f,16a,16a,g,e,c" },
    { "Badinerie", "Badinerie:d=8,o=6,b=115:b.,16d7,16b,f#.,16b,16f#,d.,16f#,16d,4b5" },
};
#define OWN_N (int)(sizeof(own) / sizeof(own[0]))

/* ---- RTTTL to samples ---------------------------------------------------------- */

/* A square wave with steps at whole samples has tones that do not belong to
 * it: the steps are rounded over two samples (PolyBLEP) */
static double blep(double p, double d)
{
    if (p < d) {
        p /= d;
        return p + p - p * p - 1;
    }
    if (p > 1 - d) {
        p = (p - 1) / d;
        return p * p + p + p + 1;
    }
    return 0;
}

static int number(const char **s)
{
    int v = 0;

    while (isdigit((unsigned char)**s)) {
        if (v < 10000)
            v = 10 * v + (**s - '0');
        (*s)++;
    }
    return v;
}

static bool is_length(int d)
{
    return d == 1 || d == 2 || d == 4 || d == 8 || d == 16 || d == 32 || d == 64;
}

int ring_make(const char *s, short *out, int max)
{
    static const int semi[7] = { 9, 11, 0, 2, 4, 5, 7 }; /* a b c d e f g */
    int length = 4, octave = 6, bpm = 63, n = 0;

    if (!(s = strchr(s, ':')))
        return 0;
    for (s++; *s && *s != ':';) {
        const char c = (char)tolower((unsigned char)*s++);
        if (*s != '=' || !strchr("dob", c) || !c)
            continue;
        s++;
        const int v = number(&s);
        if (c == 'd' && is_length(v))
            length = v;
        else if (c == 'o' && v >= 3 && v <= 8)
            octave = v;
        else if (c == 'b' && v >= 20 && v <= 900)
            bpm = v;
    }
    if (*s != ':')
        return 0;
    s++;
    while (*s) {
        if (*s == ',' || isspace((unsigned char)*s)) {
            s++;
            continue;
        }
        int d = number(&s), o = octave, note = -1;
        bool dot = false;
        char c = (char)tolower((unsigned char)*s);

        if (!c)
            break;
        if (!d)
            d = length;
        s++;
        if (c == 'h') /* the German name of b */
            c = 'b';
        if (c >= 'a' && c <= 'g')
            note = semi[c - 'a'];
        else if (c != 'p')
            return 0;
        if (!is_length(d))
            return 0;
        if (*s == '#') {
            note += note >= 0;
            s++;
        }
        if (*s == '.')
            dot = true, s++;
        if (isdigit((unsigned char)*s))
            o = number(&s);
        if (*s == '.')
            dot = true, s++;
        if (o < 3 || o > 8 || (*s && *s != ',' && !isspace((unsigned char)*s)))
            return 0;

        const double sec = 240.0 / bpm / d * (dot ? 1.5 : 1);
        const int len = (int)(sec * SR), sound = len - len / 12; /* two equal notes are two */
        const double step = 440 * pow(2, (o - 4) + (note - 9) / 12.0) / SR;
        double ph = 0, lp = 0;
        for (int i = 0; i < len; i++, n++) {
            double v = 0;
            if (n >= max)
                return n;
            if (note >= 0 && i < sound) {
                const double t = (double)i / SR, left = (double)(sound - i) / SR;
                v = (ph < 0.5 ? 1 : -1) + blep(ph, step) - blep(ph + 0.5 - floor(ph + 0.5), step);
                v *= 0.35 + 0.65 * exp(-5 * t);
                v *= fmin(1, fmin(t / 0.002, left / 0.008)); /* no clicks */
                ph += step;
                ph -= floor(ph);
            }
            lp += 0.4 * (v - lp); /* a little softer than a bare square */
            out[n] = (short)lrint(lp * LEVEL * 32000);
        }
    }
    return n;
}

/* ---- names ------------------------------------------------------------------------ */

/* what a file is by its extension, 0: nothing for us */
enum { F_NONE, F_TUNE, F_SOUND };

static int file_kind(const char *f)
{
    static const char *const sound[] = { ".mp3", ".ogg", ".wav" };
    const char *dot = strrchr(f, '.');

    if (f[0] == '.' || !dot)
        return F_NONE;
    if (!strcasecmp(dot, ".rtttl") || !strcasecmp(dot, ".txt"))
        return F_TUNE;
    for (unsigned i = 0; i < sizeof(sound) / sizeof(sound[0]); i++)
        if (!strcasecmp(dot, sound[i]))
            return F_SOUND;
    return F_NONE;
}

/* "My tune.rtttl" to "My tune", cut to what fits, no character in half */
static bool file_name(const char *f, char *name)
{
    const char *dot = strrchr(f, '.');
    size_t n = dot ? (size_t)(dot - f) : 0;

    if (file_kind(f) == F_NONE)
        return false;
    if (n > RING_NAME - 1)
        n = RING_NAME - 1;
    while (n && ((unsigned char)f[n] & 0xc0) == 0x80)
        n--;
    memcpy(name, f, n);
    name[n] = '\0';
    return n && !strpbrk(name, "\"\\");
}

static int by_name(const void *a, const void *b)
{
    return strcasecmp(a, b);
}

int ring_list(char (*name)[RING_NAME], int max)
{
    DIR *d = opendir(RING_DIR);
    struct dirent *e;
    int n = 0, first;

    for (int i = 0; i < OWN_N && n < max; i++)
        if (own[i].tune[0] != '/' || access(own[i].tune, R_OK) == 0)
            snprintf(name[n++], RING_NAME, "%s", own[i].name);
    first = n;
    while (d && n < max && (e = readdir(d)))
        if (file_name(e->d_name, name[n]))
            n++;
    if (d)
        closedir(d);
    if (n > first)
        qsort(name[first], (size_t)(n - first), RING_NAME, by_name);
    return n;
}

/* the melody of that name to tune, or of a sound file its path */
static int find(const char *name, char *tune, size_t size)
{
    char f[RING_NAME], path[512];
    struct dirent *e;
    int kind = F_NONE;

    for (int i = 0; i < OWN_N; i++)
        if (!strcmp(own[i].name, name)) {
            snprintf(tune, size, "%s", own[i].tune);
            return tune[0] == '/' ? F_SOUND : F_TUNE;
        }
    DIR *d = opendir(RING_DIR);
    while (d && !kind && (e = readdir(d))) {
        if (!file_name(e->d_name, f) || strcmp(f, name))
            continue;
        snprintf(path, sizeof(path), "%s/%s", RING_DIR, e->d_name);
        if (file_kind(e->d_name) == F_SOUND) {
            snprintf(tune, size, "%s", path);
            kind = F_SOUND;
            continue;
        }
        FILE *p = fopen(path, "r");
        if (!p)
            continue;
        tune[fread(tune, 1, size - 1, p)] = '\0';
        fclose(p);
        kind = F_TUNE;
    }
    if (d)
        closedir(d);
    return kind;
}

/* ---- the player ---------------------------------------------------------------------- */

#ifndef RING_TEST
/*
 * Each melody has a thread of its own. ring_stop() does not wait for it: to
 * decode a long file takes a second, and the menu has to go on. What has
 * ended is cleared away by the next call.
 */
struct job {
    pthread_t thr;
    char path[512]; /* a sound file, or "": buf is ready */
    short *buf;
    int len;
    atomic_bool run, done;
    struct job *next;
};
static struct job *cur, *old;
static atomic_bool failed;

/* a sound file to 48 kHz mono, its first FILE_SECONDS */
static void load(struct job *j)
{
    struct stat st;

    if (stat(j->path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > FILE_MAX)
        return;
    Wave w = LoadWave(j->path);
    if (w.data && w.frameCount && w.sampleRate && w.channels) {
        const bool cut = w.frameCount > FILE_SECONDS * w.sampleRate;
        if (cut) /* the rest need not be converted */
            w.frameCount = FILE_SECONDS * w.sampleRate;
        const double fade = cut ? 0.5 : 0.003; /* cut: it ends softly, else only no click */
        WaveFormat(&w, SR, 16, 1);
        j->buf = w.data ? malloc(w.frameCount * sizeof(short)) : NULL;
        if (j->buf) {
            const short *in = w.data;
            int peak = 1;
            j->len = (int)w.frameCount;
            for (int i = 0; i < j->len; i++)
                peak = abs(in[i]) > peak ? abs(in[i]) : peak;
            /* a quiet recording as loud as the melodies, by 18 dB at most */
            const double gain = fmin(fmax(0.6, LEVEL * 32000 / peak), 0.6 * 8);
            for (int i = 0; i < j->len; i++) {
                const double end = (double)(j->len - i) / SR;
                j->buf[i] = (short)(in[i] * gain * (end < fade ? end / fade : 1));
            }
        }
    }
    UnloadWave(w);
}

static void *play(void *arg)
{
    static const char *const names[] = { "plug:dmix_48000", "plughw:AUDIO", "default" };
    struct job *j = arg;
    snd_pcm_t *p = NULL;
    short b[2 * 480];

    if (j->path[0])
        load(j);
    if (!j->len)
        atomic_store(&failed, true);
    for (int t = 0; j->len && !p && t < 30 && atomic_load(&j->run); t++) {
        for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]) && !p; i++) {
            if (snd_pcm_open(&p, names[i], SND_PCM_STREAM_PLAYBACK, 0) < 0) {
                p = NULL;
            } else if (snd_pcm_set_params(p, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2,
                                          SR, 1, 60000) < 0) {
                snd_pcm_close(p);
                p = NULL;
            }
        }
        if (!p)
            usleep(100000);
    }
    for (int n = 0; p && n < j->len && atomic_load(&j->run); n += 480) {
        for (int i = 0; i < 480; i++)
            b[2 * i] = b[2 * i + 1] = n + i < j->len ? j->buf[n + i] : 0;
        snd_pcm_sframes_t w = snd_pcm_writei(p, b, 480);
        if (w < 0 && snd_pcm_recover(p, (int)w, 1) < 0)
            break;
    }
    if (p) {
        if (atomic_load(&j->run))
            snd_pcm_drain(p);
        else
            snd_pcm_drop(p);
        snd_pcm_close(p);
    }
    atomic_store(&j->done, true);
    return NULL;
}

static void clear_old(void)
{
    for (struct job **q = &old; *q;) {
        struct job *j = *q;
        if (!atomic_load(&j->done)) {
            q = &j->next;
            continue;
        }
        *q = j->next;
        pthread_join(j->thr, NULL);
        free(j->buf);
        free(j);
    }
}

void ring_stop(void)
{
    if (cur) {
        atomic_store(&cur->run, false);
        cur->next = old;
        old = cur;
        cur = NULL;
    }
    clear_old();
}

bool ring_on(void)
{
    return cur && !atomic_load(&cur->done);
}

bool ring_failed(void)
{
    return atomic_exchange(&failed, false);
}

bool ring_play(const char *name)
{
    char tune[4096];
    struct job *j;
    int kind;

    ring_stop();
    if (!(kind = find(name, tune, sizeof(tune))) || !(j = calloc(1, sizeof(*j))))
        return false;
    if (kind == F_SOUND) {
        snprintf(j->path, sizeof(j->path), "%.511s", tune);
    } else if (!(j->buf = malloc(SECONDS * SR * sizeof(short))) ||
               !(j->len = ring_make(tune, j->buf, SECONDS * SR))) {
        free(j->buf);
        free(j);
        return false;
    }
    atomic_store(&j->run, true);
    atomic_store(&failed, false);
    if (pthread_create(&j->thr, NULL, play, j) != 0) {
        free(j->buf);
        free(j);
        return false;
    }
    cur = j;
    return true;
}
#else
/* ring_test: each melody as NAME.raw, then the lines of stdin as RTTTL */
int main(void)
{
    static short o[SECONDS * SR];
    char n[RING_MAX][RING_NAME], t[4096];
    int k = ring_list(n, RING_MAX);

    for (int i = 0; i < k; i++)
        if (find(n[i], t, sizeof(t)) == F_TUNE) {
            const int l = ring_make(t, o, SECONDS * SR);
            printf("%-14s %d\n", n[i], l);
            snprintf(t, sizeof(t), "ring-%d.raw", i);
            FILE *f = fopen(t, "wb");
            if (f) {
                fwrite(o, 2, (size_t)l, f);
                fclose(f);
            }
        }
    while (fgets(t, sizeof(t), stdin))
        printf("stdin %d\n", ring_make(t, o, SECONDS * SR));
}
#endif
