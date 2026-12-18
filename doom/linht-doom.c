/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * linht-doom: Doom on the LinHT (EXTRA > GAMES of linht-menu), doomgeneric
 * (a submodule, unchanged) with the display, the keypad and the sound effects
 * of the radio. No music. The game data is Freedoom, or a doom.wad of the
 * user in DIR. linht-doom.service stops the menu and starts it again.
 *
 * Keys: the arrows walk and turn, PTT fires, the button below it opens doors,
 * * and # step aside, 1 to 7 the weapons, 8 the map, 0 walking or running,
 * ESC the menu, ENT selects. ESC held for 2 s leaves.
 */
#include "port.h"

#include "doomgeneric.h"
#include "doomkeys.h"
#include "doomtype.h"
#include "i_sound.h"
#include "i_system.h"
#include "m_misc.h"
#include "w_wad.h"
#include "z_zone.h"

#include <alsa/asoundlib.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DIR "/var/lib/linht/doom"
#define OWN_WAD DIR "/doom.wad"
#define FREE_WAD "/usr/share/games/doom/freedoom1.wad"
#define SHOT "/tmp/linht-doom.png"
#define LEAVE_MS 2000
#define IDLE_MS (5 * 60 * 1000) /* no key that long: back to the menu */

extern boolean menuactive;
extern int messageToPrint;

static volatile sig_atomic_t quit, shot;

/* ---- what doomgeneric asks for ------------------------------------------- */

uint32_t DG_GetTicksMs(void)
{
    static time_t s0;
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    if (!s0)
        s0 = t.tv_sec;
    return (uint32_t)(t.tv_sec - s0) * 1000 + (uint32_t)(t.tv_nsec / 1000000);
}

void DG_SleepMs(uint32_t ms)
{
    usleep(ms * 1000);
}

void DG_SetWindowTitle(const char *t)
{
    (void)t;
}

void DG_Init(void)
{
    if (!video_open()) {
        fprintf(stderr, "linht-doom: no display\n");
        exit(1);
    }
    if (!keypad_open())
        fprintf(stderr, "linht-doom: no keypad\n");
}

void DG_DrawFrame(void)
{
    video_frame(DG_ScreenBuffer);
    if (shot) {
        shot = 0;
        video_shot(SHOT);
    }
}

static uint32_t esc_at, key_at;

static int doom_key(enum pad p, bool down)
{
    static bool walk;

    switch ((int)p) {
    case P_UP: return KEY_UPARROW;
    case P_DOWN: return KEY_DOWNARROW;
    case P_LEFT: return KEY_LEFTARROW;
    case P_RIGHT: return KEY_RIGHTARROW;
    case P_PTT: return KEY_FIRE;
    case P_SIDE: return KEY_USE;
    case P_STAR: return KEY_STRAFE_L;
    case P_HASH: return KEY_STRAFE_R;
    case P_ENT: return messageToPrint ? 'y' : KEY_ENTER;
    case P_ESC:
        esc_at = down ? DG_GetTicksMs() | 1 : 0;
        return messageToPrint ? 'n' : KEY_ESCAPE;
    case P_0: /* the run key is held or not */
        if (down) {
            walk = !walk;
            return walk ? -KEY_RSHIFT : KEY_RSHIFT;
        }
        return 0;
    case P_0 + 8: return KEY_TAB;
    default:
        return p > P_0 && p <= P_0 + 7 ? '0' + (p - P_0) : 0;
    }
}

int DG_GetKey(int *pressed, unsigned char *key)
{
    static bool running;
    static unsigned char was[P_0 + 10]; /* a release is that of the press */
    bool down;
    enum pad p;

    if (!running) { /* it runs from the start */
        running = true;
        *pressed = 1;
        *key = KEY_RSHIFT;
        return 1;
    }
    while ((p = keypad_read(&down)) != P_NONE) {
        key_at = DG_GetTicksMs();
        int k = doom_key(p, down);
        if (p == P_0) {
            if (!k)
                continue;
            *pressed = k > 0;
            *key = (unsigned char)(k > 0 ? k : -k);
            return 1;
        }
        if (down)
            was[p] = (unsigned char)k;
        else
            k = was[p];
        if (!k)
            continue;
        *pressed = down;
        *key = (unsigned char)k;
        return 1;
    }
    return 0;
}

/* ---- sound effects -------------------------------------------------------- */

int use_libsamplerate = 0; /* i_sound.c saves them in the settings */
float libsamplerate_scale = 0.65f;

#define SR 48000
#define PERIOD 480
#define CHANNELS 16

static struct {
    const byte *s;      /* 8 bit, unsigned */
    unsigned len;
    double at, step;
    int vol;            /* 0 to 127 */
} ch[CHANNELS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static snd_pcm_t *pcm;
static pthread_t thr;
static atomic_bool run;
static boolean prefix;

static void *mixer(void *arg)
{
    (void)arg;
    while (atomic_load(&run)) {
        float m[PERIOD] = { 0 };
        int16_t out[2 * PERIOD];

        pthread_mutex_lock(&lock);
        for (int c = 0; c < CHANNELS; c++)
            for (int i = 0; i < PERIOD && ch[c].s; i++) {
                unsigned k = (unsigned)ch[c].at;
                if (k + 1 >= ch[c].len) {
                    ch[c].s = NULL;
                    break;
                }
                float f = (float)(ch[c].at - k);
                m[i] += ((1 - f) * ch[c].s[k] + f * ch[c].s[k + 1] - 128) * (float)ch[c].vol;
                ch[c].at += ch[c].step;
            }
        pthread_mutex_unlock(&lock);
        for (int i = 0; i < PERIOD; i++) {
            /* one sound at full volume: half of the range */
            float v = m[i];
            v = v > 32767 ? 32767 : v < -32767 ? -32767 : v;
            out[2 * i] = out[2 * i + 1] = (int16_t)v;
        }
        snd_pcm_sframes_t w = snd_pcm_writei(pcm, out, PERIOD);
        if (w < 0 && snd_pcm_recover(pcm, (int)w, 1) < 0)
            break;
    }
    return NULL;
}

static boolean snd_init(boolean use_sfx_prefix)
{
    static const char *const names[] = { "plug:dmix_48000", "plughw:AUDIO", "default" };

    prefix = use_sfx_prefix;
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]) && !pcm; i++) {
        if (snd_pcm_open(&pcm, names[i], SND_PCM_STREAM_PLAYBACK, 0) < 0) {
            pcm = NULL;
        } else if (snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, SR,
                                      1, 50000) < 0) {
            snd_pcm_close(pcm);
            pcm = NULL;
        }
    }
    if (!pcm)
        return false;
    atomic_store(&run, true);
    if (pthread_create(&thr, NULL, mixer, NULL) != 0) {
        snd_pcm_close(pcm);
        pcm = NULL;
        return false;
    }
    return true;
}

static void snd_shutdown(void)
{
    if (!pcm)
        return;
    atomic_store(&run, false);
    pthread_join(thr, NULL);
    snd_pcm_drop(pcm);
    snd_pcm_close(pcm);
    pcm = NULL;
}

static int snd_lump(sfxinfo_t *s)
{
    char name[16];

    while (s->link)
        s = s->link;
    snprintf(name, sizeof(name), "%s%.8s", prefix ? "ds" : "", s->name);
    return W_GetNumForName(name);
}

static void snd_params(int c, int vol, int sep)
{
    (void)sep; /* one loudspeaker */
    if (c < 0 || c >= CHANNELS)
        return;
    pthread_mutex_lock(&lock);
    ch[c].vol = vol;
    pthread_mutex_unlock(&lock);
}

static int snd_start(sfxinfo_t *s, int c, int vol, int sep)
{
    (void)sep;
    if (!pcm || c < 0 || c >= CHANNELS || s->lumpnum < 0)
        return -1;
    const unsigned size = (unsigned)W_LumpLength((unsigned)s->lumpnum);
    const byte *d = W_CacheLumpNum(s->lumpnum, PU_STATIC); /* it stays in memory */
    if (size < 8 || d[0] != 3 || d[1] != 0)
        return -1;
    const unsigned rate = d[2] | (unsigned)d[3] << 8;
    const unsigned len = d[4] | (unsigned)d[5] << 8 | (unsigned)d[6] << 16 | (unsigned)d[7] << 24;
    /* the first and the last 16 samples are not played, as by the original */
    if (len > size - 8 || len <= 48 || rate < 4000)
        return -1;
    pthread_mutex_lock(&lock);
    ch[c].s = d + 8 + 16;
    ch[c].len = len - 32;
    ch[c].at = 0;
    ch[c].step = (double)rate / SR;
    ch[c].vol = vol;
    pthread_mutex_unlock(&lock);
    return c;
}

static void snd_stop(int c)
{
    if (c < 0 || c >= CHANNELS)
        return;
    pthread_mutex_lock(&lock);
    ch[c].s = NULL;
    pthread_mutex_unlock(&lock);
}

static boolean snd_playing(int c)
{
    if (c < 0 || c >= CHANNELS)
        return false;
    pthread_mutex_lock(&lock);
    boolean p = ch[c].s != NULL;
    pthread_mutex_unlock(&lock);
    return p;
}

static void snd_update(void) { }
static void snd_cache(sfxinfo_t *s, int n) { (void)s; (void)n; }
static snddevice_t snd_devices[] = { SNDDEVICE_SB, SNDDEVICE_PAS, SNDDEVICE_GUS, SNDDEVICE_WAVEBLASTER,
                                     SNDDEVICE_SOUNDCANVAS, SNDDEVICE_AWE32 };
sound_module_t DG_sound_module = {
    snd_devices, sizeof(snd_devices) / sizeof(snd_devices[0]), snd_init, snd_shutdown, snd_lump, snd_update,
    snd_params, snd_start, snd_stop, snd_playing, snd_cache,
};

/* no music */
static boolean mus_init(void) { return false; }
static void mus_nothing(void) { }
static void mus_volume(int v) { (void)v; }
static void *mus_register(void *d, int n) { (void)d; (void)n; return NULL; }
static void mus_handle(void *h) { (void)h; }
static void mus_play(void *h, boolean l) { (void)h; (void)l; }
static boolean mus_playing(void) { return false; }
music_module_t DG_music_module = {
    snd_devices, 0, mus_init, mus_nothing, mus_volume, mus_nothing, mus_nothing, mus_register, mus_handle,
    mus_play, mus_nothing, mus_playing, mus_nothing,
};
void I_InitTimidityConfig(void) { }

/* ---- start and end --------------------------------------------------------- */

static void on_signal(int s)
{
    if (s == SIGUSR1)
        shot = 1;
    else
        quit = 1;
}

static void on_quit(void) /* "Quit" of Doom's menu: I_Quit() does not end it here */
{
    quit = 1;
}

int main(void)
{
    const char *wad = access(OWN_WAD, R_OK) == 0 ? OWN_WAD : FREE_WAD;
    char *argv[] = { "linht-doom", "-iwad", (char *)wad, NULL };

    if (access(wad, R_OK) != 0) {
        fprintf(stderr, "linht-doom: no %s\n", wad);
        return 1;
    }
    mkdir("/var/lib/linht", 0755);
    mkdir(DIR, 0755);
    if (chdir(DIR) != 0) /* the settings and the saved games */
        perror(DIR);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGUSR1, on_signal);
    I_AtExit(on_quit, false);
    doomgeneric_Create(3, argv);
    key_at = DG_GetTicksMs();
    while (!quit) {
        doomgeneric_Tick();
        uint32_t t = DG_GetTicksMs();
        if ((esc_at && t - esc_at > LEAVE_MS) || t - key_at > IDLE_MS)
            break;
    }
    if (!quit)
        I_Quit(); /* saves the settings, ends the sound */
    snd_shutdown();
    video_close();
    fflush(stdout);
    _exit(0);
}
