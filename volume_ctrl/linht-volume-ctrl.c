/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-volume-ctrl: the panel knob on the TLV320AIC3100 speaker path. It
 * replaced scripts/volume_ctrl.sh, which started cat and awk five times a
 * second (about 1.3 % CPU), with the same curve: this reads the knob every
 * 100 ms through the ALSA mixer API, at no measurable CPU.
 *
 *   knob wiper -> imx93-adc in_voltage0, 12 bit, audio (log) taper pot:
 *   the reading is turned back into the angle through a measured table.
 *   0-3 % of the rotation: the class-D 'Speaker Driver' off (the rest of the
 *   path stays powered for the microphone's bias), then -45 dB, -24 dB at
 *   15 %, +24 dB at the top, evenly in between.
 *   Net output = 'Speaker Analog' (0..127, 0.5 dB a step, 127 = 0 dB) plus
 *   'Speaker Driver' (0..3 = +6 / +12 / +18 / +24 dB), the driver as low as
 *   the level allows (it amplifies the output stage's own noise).
 *
 * Measured on hardware:
 *   Taper (2026-12-05, an even turn): ADC counts at 0, 10, ... 100 % of the
 *   rotation 8 106 195 283 356 429 586 1166 1710 2295 2915.
 *   Levels: -13 dB (analog 89, driver 0) a comfortable default, +24 dB
 *   (analog 127, driver 3) clean with speech peaking at 0 dBFS (Codec2
 *   sample ve9qrp, on USB power, full battery; to check on a nearly empty
 *   one). Below -24 dB speech is hardly heard, hence the knee.
 *   The bottom: powering the whole output path down costs about 10 dB on
 *   the microphone noise floor (DAPM drops the codec's bias: ADC speech band
 *   -56 dBFS powered, -47 dBFS not, 2026-11-14). Switching off only the
 *   driver does not (-57.9 dBFS either way, 2026-12-05), and it ends the
 *   faint hiss of the class-D stage at the bottom.
 */
#include <alsa/asoundlib.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CARD "hw:AUDIO"
#define KNOB "/sys/bus/iio/devices/iio:device0/in_voltage0_raw"
#define POLL_US 100000
#define JITTER 4          /* ADC counts ignored, against flicker */
#define SILENT_FRAC 0.03
#define DB_MIN -45.0      /* just above the silent bottom */
#define DB_KNEE -24.0     /* at KNEE_FRAC of the rotation */
#define KNEE_FRAC 0.15
#define DB_MAX 24.0       /* the top of the hardware, clean with speech */

/* ADC counts at 0, 10, ... 100 % of the rotation, the top lowered from 2915
 * to 2880 so that it stays reachable on any unit */
static const int taper[] = { 8, 106, 195, 283, 356, 429, 586, 1166, 1710, 2295, 2880 };
#define TAPER_N (int)(sizeof(taper) / sizeof(taper[0]))

static volatile sig_atomic_t quit;

static void on_signal(int s)
{
    (void)s;
    quit = 1;
}

static double angle(int raw)
{
    if (raw <= taper[0])
        return 0;
    if (raw >= taper[TAPER_N - 1])
        return 1;
    for (int i = 0; i < TAPER_N - 1; i++)
        if (raw < taper[i + 1])
            return (i + (double)(raw - taper[i]) / (taper[i + 1] - taper[i])) / (TAPER_N - 1);
    return 1;
}

/* the driver step, the analog value, false at the silent bottom */
static bool level(int raw, int *drv, int *analog)
{
    double p = angle(raw), db;

    *drv = 0;
    *analog = 0;
    if (p < SILENT_FRAC)
        return false;
    if (p < KNEE_FRAC)
        db = DB_MIN + (p - SILENT_FRAC) / (KNEE_FRAC - SILENT_FRAC) * (DB_KNEE - DB_MIN);
    else
        db = DB_KNEE + (p - KNEE_FRAC) / (1 - KNEE_FRAC) * (DB_MAX - DB_KNEE);
    *drv = db <= 6 ? 0 : db <= 12 ? 1 : db <= 18 ? 2 : 3;
    int a = (int)lround(127 + (db - (6 + 6 * *drv)) * 2);
    *analog = a < 0 ? 0 : a > 127 ? 127 : a;
    return true;
}

static snd_mixer_elem_t *find(snd_mixer_t *m, const char *name)
{
    snd_mixer_selem_id_t *id;

    snd_mixer_selem_id_alloca(&id);
    snd_mixer_selem_id_set_name(id, name);
    return snd_mixer_find_selem(m, id);
}

static snd_mixer_t *mixer_open(snd_mixer_elem_t **analog, snd_mixer_elem_t **driver)
{
    snd_mixer_t *m;

    if (snd_mixer_open(&m, 0) < 0)
        return NULL;
    if (snd_mixer_attach(m, CARD) < 0 || snd_mixer_selem_register(m, NULL, NULL) < 0 ||
        snd_mixer_load(m) < 0 || !(*analog = find(m, "Speaker Analog")) ||
        !(*driver = find(m, "Speaker Driver"))) {
        snd_mixer_close(m);
        return NULL;
    }
    return m;
}

static int read_knob(int fd)
{
    char b[16];
    ssize_t n = pread(fd, b, sizeof(b) - 1, 0);

    if (n <= 0)
        return -1;
    b[n] = '\0';
    return atoi(b);
}

int main(void)
{
    snd_mixer_elem_t *ea, *ed;
    snd_mixer_t *m = NULL;
    int fd = -1, last_raw = -1000, last_a = -1, last_d = -1, last_sw = -1;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    while (!quit && (fd = open(KNOB, O_RDONLY | O_CLOEXEC)) < 0)
        sleep(1);
    while (!quit) {
        if (!m && !(m = mixer_open(&ea, &ed))) { /* the card can come late at boot */
            sleep(1);
            continue;
        }
        int raw = read_knob(fd);
        if (raw < 0 || abs(raw - last_raw) < JITTER) {
            usleep(POLL_US);
            continue;
        }
        last_raw = raw;

        int d, a;
        if (!level(raw, &d, &a)) { /* the bottom: the driver off, levels as they are */
            if (last_sw != 0) {
                snd_mixer_selem_set_playback_switch_all(ed, 0);
                last_sw = 0;
            }
            usleep(POLL_US);
            continue;
        }
        /* whichever change lowers the gain first: no jump across a driver step */
        if (d < last_d) {
            snd_mixer_selem_set_playback_volume_all(ed, d);
            last_d = d;
        }
        if (a != last_a) {
            snd_mixer_selem_set_playback_volume_all(ea, a);
            last_a = a;
        }
        if (d != last_d) {
            snd_mixer_selem_set_playback_volume_all(ed, d);
            last_d = d;
        }
        if (last_sw != 1) { /* back from the bottom: on once the levels are set */
            snd_mixer_selem_set_playback_switch_all(ed, 1);
            last_sw = 1;
        }
        usleep(POLL_US);
    }
    if (m)
        snd_mixer_close(m);
    if (fd >= 0)
        close(fd);
    return 0;
}
