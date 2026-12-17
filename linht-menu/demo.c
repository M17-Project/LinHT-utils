/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * demo.c: see demo.h. Four scenes of 12 bars each, then from the start:
 * the logo over a star field, the news of LinHT over a plasma, FART over a
 * rotozoomer, the greetings over copper bars. A sine scroller runs below
 * all of them.
 *
 * Every frame is drawn into one 160 x 128 buffer and shown as one texture:
 * the i.MX93 has no GPU, and Mesa's software renderer is slow with many
 * small primitives but quick with one textured rectangle.
 *
 * The music is made here too: a thread with four chip voices (a lead,
 * a running arpeggio, chords, bass), an echo and drums of a sine and noise,
 * 150 beats a minute, to the speaker.
 */
#include "demo.h"
#include "font6x12.h"

#include <alsa/asoundlib.h>
#include <math.h>
#include <pthread.h>
#include <raylib.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#define DW 160
#define DH 128

/* ---- the code -------------------------------------------------------- */

int demo_konami(enum key k)
{
    static const enum key code[] = { K_UP, K_UP, K_DOWN, K_DOWN, K_LEFT, K_RIGHT,
                                     K_LEFT, K_RIGHT, K_2, K_2 };
    static const int n = (int)(sizeof(code) / sizeof(code[0]));
    static int at;

    if (k == code[at]) {
        at++;
        if (at == n) {
            at = 0;
            return 2;
        }
        return at > 8; /* the first 2: the menu must not open its tile */
    }
    /* a third up is still two ups */
    at = k == K_UP ? (at == 2 ? 2 : 1) : 0;
    return 0;
}

/* ---- music ----------------------------------------------------------- */

#define SR 48000
#define STEP (SR / 10) /* a sixteenth at 150 beats a minute */
#define BAR (16 * STEP)
#define SCENE_BARS 12
#define SONG_BARS (4 * SCENE_BARS)
#define BAR_S ((float)BAR / SR)

static const char *const pcm_names[] = { "plug:dmix_48000", "plughw:AUDIO", "default" };

/* E Dorian, one chord a bar: Em G D A, Em G D Bm. The major A is what
 * makes it sound Celtic. */
static const int8_t chord[8][3] = { { 64, 67, 71 }, { 62, 67, 71 }, { 62, 66, 69 }, { 61, 64, 69 },
                                    { 64, 67, 71 }, { 62, 67, 71 }, { 62, 66, 69 }, { 62, 66, 71 } };
/* the same chords spread out with their ninth, for the running arpeggio */
static const int8_t spread[8][4] = { { 64, 71, 78, 79 }, { 67, 74, 81, 83 }, { 62, 69, 76, 78 }, { 69, 76, 83, 85 },
                                     { 64, 71, 78, 79 }, { 67, 74, 81, 83 }, { 62, 69, 76, 78 }, { 71, 78, 81, 86 } };
static const int8_t spread_at[16] = { 0, 1, 2, 3, 1, 2, 3, 1, 0, 1, 2, 3, 1, 2, 3, 2 };
static const int8_t bass_root[8] = { 40, 43, 38, 45, 40, 43, 38, 35 };
/* the bass: semitones above the root, -1 holds the note */
static const int8_t bass_riff[16] = { 0, -1, 0, 12, -1, 0, 7, -1, 0, -1, 12, 0, -1, 7, 10, 12 };
static const uint16_t stab_gate = 0x4949; /* steps 0 3 6 8 11 14 */
static const uint16_t kick_four = 0x1111; /* steps 0 4 8 12 */
static const uint16_t kick_break = 0x4949;
/* the lead, MIDI notes: 0 holds the last one, -1 is a rest. Every bar
 * starts long-short, the way a reel does; four bars ask and stop on the
 * C sharp of the A chord, four bars answer an octave up. */
static const int8_t lead[8][16] = {
    { 76, 0, 0, 83, 0, 0, 81, 83, 0, 0, 79, 0, 78, 0, 76, 0 },
    { 74, 0, 0, 79, 0, 0, 83, 0, 81, 0, 79, 0, 81, 0, 83, 0 },
    { 81, 0, 0, 78, 0, 0, 74, 0, 78, 0, 81, 0, 86, 0, 0, 0 },
    { 85, 0, 0, 0, 83, 0, 81, 0, 76, 0, 0, 0, 0, 0, 81, 83 },
    { 88, 0, 0, 83, 0, 0, 88, 0, 86, 0, 83, 0, 81, 0, 83, 0 },
    { 86, 0, 0, 83, 0, 0, 79, 0, 81, 0, 83, 0, 86, 0, 0, 0 },
    { 90, 0, 0, 88, 0, 0, 86, 0, 81, 0, 86, 0, 88, 0, 90, 0 },
    { 86, 0, 0, 0, 85, 0, 83, 0, 78, 0, 0, 0, 0, 0, -1, 0 },
};

static snd_pcm_t *pcm;
static pthread_t music_thr;
static atomic_bool music_run;
static atomic_int beat_level; /* the kick drum, 0 to 255, for the picture */

static float note_hz(int midi)
{
    return 440.0f * powf(2.0f, (float)(midi - 69) / 12.0f);
}

static void *music(void *arg)
{
    static int16_t out[2 * 960];
    static float echo[3 * STEP]; /* lead and arpeggio again, three sixteenths later */
    long pos = 0;                /* samples since the start of the song */
    float ph_lead = 0, ph_lead2 = 0, ph_bass = 0, ph_stab = 0, ph_run = 0, ph_kick = 0, ph_snare = 0;
    float ph_lfo = 0, ph_vib = 0;
    float hz_lead = 0, hz_bass = 0, to_bass = 0, hz_run = 0, hz_kick = 0;
    float e_lead = 0, e_stab = 0, e_run = 0, e_bass = 0, e_kick = 0, e_click = 0, e_snare = 0, e_hat = 0;
    float d_hat = 0.997f, hat_last = 0, chip = 0;
    long lead_age = 0; /* samples since the lead's last note: the vibrato comes late */
    int c = 0, tr = 0;
    uint32_t rnd = 0x1234567u;

    (void)arg;
    memset(echo, 0, sizeof(echo));
    while (atomic_load(&music_run)) {
        for (int i = 0; i < 960; i++, pos++, lead_age++) {
            if (pos % STEP == 0) {
                const int bar = (int)(pos / BAR) % SONG_BARS, step = (int)(pos / STEP) % 16;
                const int sec = bar / SCENE_BARS;
                const bool fill = (bar % SCENE_BARS == SCENE_BARS - 1 || bar == 3) && step >= 8;
                /* four bars of arpeggio and chords only, a roll, and then
                 * all of it with the tune. The third scene starts without
                 * the lead, so that it is missed; the last one is a whole
                 * tone up. */
                const bool with_drums = bar >= 4;
                const bool with_lead = with_drums && !(sec == 2 && bar < 2 * SCENE_BARS + 4);
                const bool half = sec == 2 && !with_lead;

                c = (bar + 4) % 8; /* the tune starts where the drums do */
                tr = sec == 3 ? 2 : 0;
                hz_run = note_hz(spread[c][spread_at[step]] + tr);
                e_run = step % 2 ? 0.6f : 1;
                if (stab_gate >> step & 1)
                    e_stab = 1;
                if (with_drums && bass_riff[step] >= 0) {
                    to_bass = note_hz(bass_root[c] + bass_riff[step] + tr);
                    if (step == 0)
                        hz_bass = to_bass;
                    e_bass = 1;
                }
                if (with_lead && lead[c][step] > 0) {
                    hz_lead = note_hz(lead[c][step] + tr);
                    e_lead = 1;
                    lead_age = 0;
                } else if (!with_lead || lead[c][step] < 0) {
                    e_lead = 0;
                }
                if (with_drums && ((half ? kick_break : kick_four) >> step & 1)) {
                    e_kick = e_click = 1;
                    hz_kick = 220;
                    ph_kick = 0;
                }
                if (fill)
                    e_snare = 0.4f + 0.6f * (float)(step - 8) / 7;
                else if (with_drums && (step == 4 || step == 12))
                    e_snare = 1;
                else if (with_drums && sec >= 1 && step == 15 && (bar & 1))
                    e_snare = 0.35f; /* a ghost note */
                if (step % 4 == 2) { /* open on the off beat */
                    e_hat = with_drums ? 1 : 0.5f;
                    d_hat = 0.9993f;
                } else {
                    e_hat = with_drums ? 0.4f : 0.15f;
                    d_hat = 0.997f;
                }
            }
            rnd = rnd * 1664525u + 1013904223u;
            const float noise = (float)(int32_t)rnd / 2147483648.0f;

            ph_vib += 5.5f / SR;
            ph_vib -= floorf(ph_vib);
            ph_lfo += 0.23f / SR;
            ph_lfo -= floorf(ph_lfo);
            hz_bass += (to_bass - hz_bass) * 0.002f;
            const float vib = lead_age < 2 * STEP ? 0 : lead_age < 5 * STEP ? (float)(lead_age - 2 * STEP) / (3 * STEP) : 1;
            const float hz_l = hz_lead * (1 + 0.006f * vib * sinf(2 * (float)M_PI * ph_vib));
            ph_lead += hz_l / SR;
            ph_lead -= floorf(ph_lead);
            ph_lead2 += hz_l * 1.006f / SR;
            ph_lead2 -= floorf(ph_lead2);
            ph_bass += hz_bass / SR;
            ph_bass -= floorf(ph_bass);
            ph_run += hz_run / SR;
            ph_run -= floorf(ph_run);
            /* the chord as on a SID: one voice, a new note 50 times a second */
            ph_stab += note_hz(chord[c][(pos / 960) % 3] + tr) / SR;
            ph_stab -= floorf(ph_stab);
            ph_kick += hz_kick / SR;
            hz_kick += (48 - hz_kick) * 0.002f;
            ph_snare += 185.0f / SR;
            ph_snare -= floorf(ph_snare);

            if (pos % 3 == 0) { /* the voices at 16 kHz and in coarse steps, as a chip has them */
                const float pw = 0.3f + 0.2f * fabsf(2 * ph_lfo - 1); /* the pulse width wanders */
                const float s_lead = (ph_lead < pw ? 1.0f : -1.0f) + 0.25f * (2 * ph_lead2 - 1);
                const float s_run = ph_run < 0.125f ? 1.0f : -1.0f;
                const float s_stab = ph_stab < 0.8f - pw ? 1.0f : -1.0f;
                /* a saw and a square an octave above it, a little overdriven */
                const float s_bass = tanhf(1.6f * ((2 * ph_bass - 1) + 0.6f * (fmodf(2 * ph_bass, 1) < 0.5f ? 1 : -1)));
                float *const ec = &echo[pos % (3 * STEP)];
                const float l = 0.6f * s_lead * e_lead + 0.45f * s_run * e_run + 0.42f * *ec;

                *ec = l;
                chip = 0.22f * l + 0.07f * s_stab * e_stab + 0.30f * s_bass * e_bass;
                chip = floorf(chip * 24 + 0.5f) / 24;
            }
            const float s_kick = tanhf(3 * sinf(2 * (float)M_PI * ph_kick) * e_kick) + 0.4f * noise * e_click;
            const float s_snare = tanhf(3 * (0.8f * noise + 0.5f * sinf(2 * (float)M_PI * ph_snare)) * e_snare);
            const float s_hat = noise - hat_last; /* noise, the lows taken out */
            hat_last = noise;

            /* the kick pushes the rest down */
            float v = (1 - 0.5f * e_kick) * chip + 0.65f * s_kick + 0.26f * s_snare + 0.08f * s_hat * e_hat;
            e_lead *= 0.99995f;
            e_run *= 0.9994f;
            e_stab *= 0.9996f;
            e_bass *= 0.99985f;
            e_kick *= 0.9995f;
            e_click *= 0.97f;
            e_snare *= 0.9992f;
            e_hat *= d_hat;

            v = tanhf(1.3f * v);
            out[2 * i] = out[2 * i + 1] = (int16_t)(v * 26000);
        }
        atomic_store(&beat_level, (int)(e_kick * 255));
        const int16_t *p = out;
        snd_pcm_sframes_t left = 960;
        while (left > 0 && atomic_load(&music_run)) {
            snd_pcm_sframes_t w = snd_pcm_writei(pcm, p, (snd_pcm_uframes_t)left);
            if (w < 0) {
                if (snd_pcm_recover(pcm, (int)w, 1) < 0)
                    return NULL;
                continue;
            }
            p += 2 * w;
            left -= w;
        }
    }
    return NULL;
}

/* ---- picture --------------------------------------------------------- */

static Color fb[DH][DW];
static Texture2D tex;
static double t0;
static float sin_tab[256]; /* a full turn in 256 steps */

static double mono_s(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static inline float fsin(float turns) /* the angle in turns */
{
    return sin_tab[(int)(turns * 256) & 255];
}

static inline void px(int x, int y, Color c)
{
    if (x >= 0 && x < DW && y >= 0 && y < DH)
        fb[y][x] = c;
}

static Color hsv(float h, float s, float v) /* h in turns */
{
    h -= floorf(h);
    const int i = (int)(h * 6);
    const float f = h * 6 - i, p = v * (1 - s), q = v * (1 - f * s), u = v * (1 - (1 - f) * s);
    float r, g, b;

    switch (i % 6) {
    case 0: r = v, g = u, b = p; break;
    case 1: r = q, g = v, b = p; break;
    case 2: r = p, g = v, b = u; break;
    case 3: r = p, g = q, b = v; break;
    case 4: r = u, g = p, b = v; break;
    default: r = v, g = p, b = q; break;
    }
    return (Color){ (unsigned char)(r * 255), (unsigned char)(g * 255), (unsigned char)(b * 255), 255 };
}

static Color dim(Color c, float f)
{
    return (Color){ (unsigned char)(c.r * f), (unsigned char)(c.g * f), (unsigned char)(c.b * f), 255 };
}

/* one column of a glyph, sx pixels wide: the scroller bends by the column */
static void glyph_col(int x, int y, int sx, int sy, char ch, int col, Color c)
{
    if (ch < FU_FONT_FIRST || ch >= FU_FONT_FIRST + FU_FONT_COUNT)
        ch = '?';
    const unsigned char *g = fu_font6x12[ch - FU_FONT_FIRST];

    for (int r = 0; r < FU_FONT_H; r++)
        if (g[r] & (0x80 >> col))
            for (int dy = 0; dy < sy; dy++)
                for (int dx = 0; dx < sx; dx++)
                    px(x + dx, y + r * sy + dy, c);
}

static void str(int x, int y, int scale, Color c, const char *s)
{
    for (; *s; s++, x += FU_FONT_W * scale)
        for (int col = 0; col < FU_FONT_W; col++)
            glyph_col(x + col * scale, y, scale, scale, *s, col, c);
}

/* centred, with a shadow so that it reads on any background */
static void title(int y, int scale, Color c, const char *s)
{
    const int x = (DW - (int)strlen(s) * FU_FONT_W * scale) / 2;

    str(x + 1, y + 1, scale, (Color){ 0, 0, 0, 255 }, s);
    str(x, y, scale, c, s);
}

/* which of n lines is shown: each for `each` seconds of the scene */
static int line_at(float ts, float each, int n)
{
    const int i = (int)(ts / each);

    return i >= n ? n - 1 : i;
}

static void scene_logo(float ts, float beat)
{
    static float sx[90], sy[90], sz[90];
    static bool init;

    if (!init) {
        for (int i = 0; i < 90; i++) {
            sx[i] = (float)GetRandomValue(-1000, 1000);
            sy[i] = (float)GetRandomValue(-1000, 1000);
            sz[i] = (float)GetRandomValue(50, 1000);
        }
        init = true;
    }
    memset(fb, 0, sizeof(fb));
    for (int i = 0; i < 90; i++) {
        sz[i] -= 6 + 8 * beat;
        if (sz[i] < 20)
            sz[i] = 1000;
        const unsigned char b = (unsigned char)(255 - sz[i] / 4);
        px(DW / 2 + (int)(sx[i] * 60 / sz[i]), 48 + (int)(sy[i] * 60 / sz[i]), (Color){ b, b, b, 255 });
    }
    /* the logo: every row its own colour, the rows sway */
    const char *logo = "LinHT";
    const int scale = ts < 1.0f ? 1 + (int)(ts * 4) : 4;
    const int w = 5 * FU_FONT_W * scale, y0 = 16 + (4 - scale) * 6;

    for (int ci = 0; ci < 5; ci++)
        for (int col = 0; col < FU_FONT_W; col++)
            for (int r = 0; r < FU_FONT_H; r++)
                if (fu_font6x12[logo[ci] - FU_FONT_FIRST][r] & (0x80 >> col)) {
                    const int sway = (int)(3 * fsin(ts * 0.5f + r * 0.06f));
                    const Color c = hsv(0.55f + r * 0.03f + ts * 0.1f, 0.8f, 1);
                    for (int dy = 0; dy < scale; dy++)
                        for (int dx = 0; dx < scale; dx++)
                            px((DW - w) / 2 + (ci * FU_FONT_W + col) * scale + dx + sway, y0 + r * scale + dy, c);
                }
    if (ts > 2.5f)
        title(70, 1, (Color){ 255, 255, 255, 255 }, "the Linux handheld");
    if (ts > 5.0f)
        title(82, 1, (Color){ 80, 230, 255, 255 }, "M17 Project presents");
}

static void scene_news(float ts, float beat)
{
    static const char *const lines[][2] = {
        { "500 kS/s", "full duplex" },   { "display on", "SPI DMA" },      { "M17 voice+SMS", "stream signing" },
        { "TETRA", "TMO and DMO" },      { "FM AM USB LSB", "all in C" },  { "self cal:", "LO, IQ, DPD" },
        { "satellites:", "passes+Doppler" }, { "CARI 2.1", "remote" },
    };
    const int n = (int)(sizeof(lines) / sizeof(lines[0]));

    for (int y = 0; y < 96; y++)
        for (int x = 0; x < DW; x++) {
            const float v = fsin(x * 0.011f + ts * 0.13f) + fsin(y * 0.014f - ts * 0.17f) +
                            fsin((x + y) * 0.008f + ts * 0.09f) +
                            fsin(sqrtf((float)((x - 80) * (x - 80) + (y - 48) * (y - 48))) * 0.016f - ts * 0.25f);
            fb[y][x] = hsv(0.6f + v * 0.11f, 0.85f, 0.45f + 0.12f * v + 0.2f * beat);
        }
    const int i = line_at(ts, 1.5f * BAR_S, n);
    title(28, 2, (Color){ 255, 255, 255, 255 }, lines[i][0]);
    title(54, 2, (Color){ 255, 230, 0, 255 }, lines[i][1]);
}

static void scene_fart(float ts, float beat)
{
    static const char *const lines[] = { "IP over RF", "15 profiles", "GMSK to 256QAM",
                                         "25 to 350 kHz", "up to 1.1 Mbit/s", "on 70 cm" };
    const int n = (int)(sizeof(lines) / sizeof(lines[0]));
    const float a = ts * 0.07f, zoom = 1.6f + 0.9f * fsin(ts * 0.11f);
    const float ca = fsin(a + 0.25f) * zoom, sa = fsin(a) * zoom;

    for (int y = 0; y < 96; y++)
        for (int x = 0; x < DW; x++) {
            const int u = (int)((x - 80) * ca - (y - 48) * sa + ts * 40) & 255;
            const int v = (int)((x - 80) * sa + (y - 48) * ca) & 255;
            const int t = (u ^ v) & 0x70;
            fb[y][x] = hsv(0.08f + t / 900.0f, 0.9f, 0.18f + t / 260.0f + 0.15f * beat);
        }
    /* the name bounces on the beat */
    const int by = 10 - (int)(8 * beat);
    title(by, 3, (Color){ 255, 255, 255, 255 }, "FART");
    title(62, 1, (Color){ 255, 255, 255, 255 }, lines[line_at(ts, 2 * BAR_S, n)]);
}

static void scene_greets(float ts, float beat)
{
    static const char *const names[] = { "OpenRTX", "M17 Project", "GNU Radio", "Codec2",
                                         "and YOU", "fuck DVSI" };
    const int n = (int)(sizeof(names) / sizeof(names[0]));

    for (int y = 0; y < 96; y++)
        for (int x = 0; x < DW; x++)
            fb[y][x] = (Color){ 0, 0, (unsigned char)(20 + y / 4), 255 };
    for (int b = 0; b < 4; b++) { /* copper bars */
        const int cy = 48 + (int)(34 * fsin(ts * 0.21f + b * 0.11f));
        for (int d = -5; d <= 5; d++) {
            const Color c = dim(hsv(b * 0.23f + 0.02f, 0.9f, 1), 1.0f - fabsf((float)d) / 6.5f);
            if (cy + d >= 0 && cy + d < 96)
                for (int x = 0; x < DW; x++)
                    fb[cy + d][x] = c;
        }
    }
    /* the name swings in from the side and waves */
    const int i = line_at(ts, 2 * BAR_S, n);
    const bool rude = i == n - 1; /* the last one is no greeting */
    const Color ink = rude ? (Color){ 255, 60, 40, 255 } : (Color){ 255, 255, 255, 255 };
    title(6, 1, (Color){ 255, 255, 255, 255 }, rude ? "and one more thing:" : "greetings fly out to");
    const float in = fmodf(ts, 2 * BAR_S);
    const char *s = names[i];
    const int w = (int)strlen(s) * FU_FONT_W * 2;
    const int x0 = (DW - w) / 2 + (in < 0.3f ? (int)((0.3f - in) * 600) : 0);

    for (int ci = 0; s[ci]; ci++) {
        const int y = 38 + (int)(7 * fsin(ts * 0.6f + ci * 0.09f)) - (int)(3 * beat);
        for (int col = 0; col < FU_FONT_W; col++) {
            glyph_col(x0 + (ci * FU_FONT_W + col) * 2 + 1, y + 1, 2, 2, s[ci], col, (Color){ 0, 0, 0, 255 });
            glyph_col(x0 + (ci * FU_FONT_W + col) * 2, y, 2, 2, s[ci], col, ink);
        }
    }
}

static void scroller(float t)
{
    static const char text[] =
        "                 LinHT - the Linux handheld transceiver of the M17 Project ...   "
        "news from the lab: the SX1255 runs 500 kS/s in both directions at once ...   "
        "the display is on SPI DMA at 25 MHz ...   M17 voice and SMS with signed streams, "
        "TETRA TMO and DMO, FM, AM, USB and LSB - all of it in C now ...   "
        "the radio calibrates itself: LO, IQ and predistortion ...   satellite passes, sky view "
        "and Doppler ...   CARI 2.1 remote ...   and FART: IP over RF, from GMSK in 25 kHz to "
        "64QAM in 350 kHz, up to 1.1 Mbit/s ...   no GPU was harmed: every pixel of this "
        "comes from the CPU ...   73 and see you on 70 cm ...   ";
    const int n = (int)sizeof(text) - 1, cw = FU_FONT_W * 2;
    const int off = (int)(t * 70) % (n * cw);

    for (int y = 96; y < DH; y++)
        for (int x = 0; x < DW; x++)
            fb[y][x] = (Color){ 0, 0, (unsigned char)((y - 96) * 2), 255 };
    for (int x = 0; x < DW; x++)
        fb[96][x] = (Color){ 80, 230, 255, 255 };
    for (int x = 0; x < DW; x += 2) {
        const int p = off + x, ci = (p / cw) % n, col = (p % cw) / 2;
        const int y = 100 + (int)(2.5f * fsin(x * 0.006f + t * 0.7f));

        glyph_col(x, y, 2, 2, text[ci], col, hsv(x * 0.004f + t * 0.2f, 0.5f, 1));
    }
}

void demo_draw(void)
{
    const float t = (float)(mono_s() - t0);
    const float scene_s = SCENE_BARS * BAR_S;
    const float ts = fmodf(t, scene_s);
    const float beat = (float)atomic_load(&beat_level) / 255.0f;

    switch ((int)(t / scene_s) % 4) {
    case 0: scene_logo(ts, beat); break;
    case 1: scene_news(ts, beat); break;
    case 2: scene_fart(ts, beat); break;
    default: scene_greets(ts, beat); break;
    }
    scroller(t);
    if (ts < 0.25f) /* a flash at the cut */
        for (int y = 0; y < 96; y++)
            for (int x = 0; x < DW; x++) {
                const float f = 1 - ts * 4;
                fb[y][x].r = (unsigned char)(fb[y][x].r + (255 - fb[y][x].r) * f);
                fb[y][x].g = (unsigned char)(fb[y][x].g + (255 - fb[y][x].g) * f);
                fb[y][x].b = (unsigned char)(fb[y][x].b + (255 - fb[y][x].b) * f);
            }
    UpdateTexture(tex, fb);
    DrawTexture(tex, 0, 0, WHITE);
}

void demo_start(void)
{
    if (!tex.id) {
        Image im = GenImageColor(DW, DH, BLACK);

        tex = LoadTextureFromImage(im);
        UnloadImage(im);
        SetTextureFilter(tex, TEXTURE_FILTER_POINT);
        for (int i = 0; i < 256; i++)
            sin_tab[i] = sinf(2 * (float)M_PI * i / 256);
    }
    t0 = mono_s();
    atomic_store(&beat_level, 0);
    if (pcm)
        return;
    for (unsigned i = 0; i < sizeof(pcm_names) / sizeof(pcm_names[0]) && !pcm; i++) {
        if (snd_pcm_open(&pcm, pcm_names[i], SND_PCM_STREAM_PLAYBACK, 0) < 0) {
            pcm = NULL;
        } else if (snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                                      2, SR, 1, 60000) < 0) {
            snd_pcm_close(pcm);
            pcm = NULL;
        }
    }
    if (!pcm)
        return; /* silent */
    atomic_store(&music_run, true);
    if (pthread_create(&music_thr, NULL, music, NULL) != 0) {
        atomic_store(&music_run, false);
        snd_pcm_close(pcm);
        pcm = NULL;
    }
}

void demo_stop(void)
{
    if (!pcm)
        return;
    atomic_store(&music_run, false);
    pthread_join(music_thr, NULL);
    snd_pcm_drop(pcm);
    snd_pcm_close(pcm);
    pcm = NULL;
}
