/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * racer.c: see racer.h. The track is a picture of 3072 x 3072 pixels, two for
 * each unit of the world, drawn at the start from a closed curve. The camera
 * stands behind the kart: each row of the display below the horizon is one
 * distance, so it is a straight line through that picture, nine samples for
 * each pixel. Karts, trees and
 * masts are sprites (dev/racer_assets.py), drawn from far to near.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "racer.h"
#include "racer_snd.h"
#include "font6x12.h"
#include "racer_assets.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef RACER_BEST
#define RACER_BEST "/var/lib/linht/racer-best"
#endif

#define W 160
#define H 128
#define PI 3.14159265f
#define MAP 1536 /* units */
#define TEX 3072 /* the picture of them */
#define MIPS 5
#define HOR 40     /* the row of the horizon */
#define FOC 120.0f /* pixels, the focal length */
#define CAM_H 28.0f
#define CAM_D 60.0f /* behind the kart */
#define EDGE 6.0f   /* the kerb beside the road */
#define LAPS trk[theme].laps
#define DEMO_S 8 /* the title alone for so long: a race without a player */
#define PAN 754 /* the panorama: 360 degrees */

typedef struct r3_rgb rgb;

__asm__(".section .rodata\n.balign 4\nracer_assets:\n.incbin \"racer_assets.bin\"\n.previous\n");
extern const uint8_t racer_assets[];

static rgb *fb;
static rgb *map[MIPS]; /* 3072, 1536 ... 192 */
static uint8_t *surf;
static rgb pano[2 * HOR + 2][2 * PAN]; /* 2 x 2 for a pixel */
static float fog; /* for the next sprites, 0 to 1 */
enum { SF_ROAD, SF_KERB, SF_GRASS, SF_WATER, SF_WOOD, SF_ICE, SF_VOID };

typedef struct {
    float r, g, b;
} tone;
static tone glow = { 1, 1, 1 }; /* the light on the sprites */
static rgb haze_;               /* the colour of far away */

/* ---- drawing ------------------------------------------------------------- */

static rgb col(int r, int g, int b)
{
#define C8(x) (uint8_t)((x) < 0 ? 0 : (x) > 255 ? 255 : (x))
    return (rgb){ C8(r), C8(g), C8(b), 255 };
}

static rgb mix(rgb a, rgb b, float f)
{
    return (rgb){ (uint8_t)(a.r + (b.r - a.r) * f), (uint8_t)(a.g + (b.g - a.g) * f),
                  (uint8_t)(a.b + (b.b - a.b) * f), 255 };
}

static void box(int x, int y, int w, int h, rgb c)
{
    for (int j = y < 0 ? 0 : y; j < y + h && j < H; j++)
        for (int i = x < 0 ? 0 : x; i < x + w && i < W; i++)
            fb[j * W + i] = c;
}

static void shade(int x, int y, int w, int h, float f)
{
    for (int j = y < 0 ? 0 : y; j < y + h && j < H; j++)
        for (int i = x < 0 ? 0 : x; i < x + w && i < W; i++)
            fb[j * W + i] = mix(fb[j * W + i], col(8, 12, 30), f);
}

/* the arrow keys, as in menu.c: \1 up, \2 down, \3 left, \4 right */
static const unsigned char arrows[4][FU_FONT_H] = {
    { 0, 0, 0, 0, 0x20, 0x70, 0x70, 0xf8, 0xf8 },
    { 0, 0, 0, 0, 0xf8, 0xf8, 0x70, 0x70, 0x20 },
    { 0, 0, 0, 0x10, 0x30, 0x70, 0xf0, 0x70, 0x30, 0x10 },
    { 0, 0, 0, 0x40, 0x60, 0x70, 0x78, 0x70, 0x60, 0x40 },
};

static void glyphs(int x, int y, int s, rgb c, const char *t)
{
    for (; *t; t++, x += FU_FONT_W * s) {
        int ch = (unsigned char)*t;
        const bool arrow = ch >= 1 && ch <= 4;
        if (!arrow && (ch < FU_FONT_FIRST || ch >= FU_FONT_FIRST + FU_FONT_COUNT))
            ch = '?';
        const unsigned char *g = arrow ? arrows[ch - 1] : fu_font6x12[ch - FU_FONT_FIRST];
        for (int r = 0; r < FU_FONT_H; r++)
            for (int k = 0; k < FU_FONT_W; k++)
                if (g[r] & (0x80 >> k))
                    box(x + k * s, y + r * s, s, s, c);
    }
}

/* with a dark edge, readable on any background */
static void str(int x, int y, int s, rgb c, const char *t)
{
    static const int8_t d[8][2] = { { -1, 0 }, { 1, 0 }, { 0, -1 }, { 0, 1 }, { 1, 1 }, { -1, 1 }, { 1, -1 }, { -1, -1 } };

    for (int i = 0; i < 8; i++)
        glyphs(x + d[i][0], y + d[i][1], s, col(16, 18, 40), t);
    glyphs(x, y, s, c, t);
}

static void cstr(int y, int s, rgb c, const char *t)
{
    str((W - FU_FONT_W * s * (int)strlen(t) + s) / 2, y, s, c, t);
}

/* sprite i with its point (ax, ay) at (x, y), scaled. Every pixel is the mean
 * of what it covers, to fractions of a source pixel */
static void sprite(int i, float ax, float ay, float x, float y, float k)
{
    const int w = spr[i].w, h = spr[i].h;
    const uint8_t *p = racer_assets + spr[i].at;
    const unsigned char(*pal)[3] = spr_pal[spr[i].pal];

    if (i != S_TITLE) {
        k /= SPR_Z;
        ax *= SPR_Z;
        ay *= SPR_Z;
    }
    if (k * h < 1.5f || k > 12)
        return;
    const float st = 1 / k;
    const int inc = st > 5 ? 2 : 1; /* far away every second one is enough */
    int x0 = (int)floorf(x - ax * k), x1 = (int)ceilf(x + (w - ax) * k);
    int y0 = (int)floorf(y - ay * k), y1 = (int)ceilf(y + (h - ay) * k);
    x0 = x0 < 0 ? 0 : x0;
    x1 = x1 > W ? W : x1;
    y0 = y0 < 0 ? 0 : y0;
    y1 = y1 > H ? H : y1;
    for (int j = y0; j < y1; j++) {
        const float v = (j - y) * st + ay, ve = v + st;
        const int a0 = v < 0 ? 0 : (int)v, a1 = ve > h ? h : (int)ceilf(ve);
        for (int l = x0; l < x1; l++) {
            const float u = (l - x) * st + ax, ue = u + st;
            const int c0 = u < 0 ? 0 : (int)u, c1 = ue > w ? w : (int)ceilf(ue);
            float R = 0, G = 0, B = 0, n = 0;
            for (int a = a0; a < a1; a += inc) {
                const float wy = fminf(a + 1, ve) - fmaxf(a, v);
                const uint8_t *q = p + a * w;
                for (int c = c0; c < c1; c += inc) {
                    if (!q[c])
                        continue;
                    const float f = wy * (fminf(c + 1, ue) - fmaxf(c, u));
                    R += pal[q[c]][0] * f;
                    G += pal[q[c]][1] * f;
                    B += pal[q[c]][2] * f;
                    n += f;
                }
            }
            if (n > 0.002f) {
                rgb c = { (uint8_t)fminf(255, R / n * glow.r), (uint8_t)fminf(255, G / n * glow.g), (uint8_t)fminf(255, B / n * glow.b), 255 };
                if (fog > 0)
                    c = mix(c, haze_, fog);
                fb[j * W + l] = mix(fb[j * W + l], c, fminf(1, n * inc * inc / (st * st)));
            }
        }
    }
}

/* ---- noise -------------------------------------------------------------------- */

static uint32_t seed = 1;

static float frand(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return (seed >> 8) / 16777216.0f;
}

static float hash2(int x, int y)
{
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;

    h = (h ^ (h >> 13)) * 1274126177u;
    return ((h ^ (h >> 16)) & 0xffff) / 65535.0f;
}

static float noise(float x, float y)
{
    const int i = (int)floorf(x), j = (int)floorf(y);
    float f = x - i, g = y - j;

    f = f * f * (3 - 2 * f);
    g = g * g * (3 - 2 * g);
    return (hash2(i, j) * (1 - f) + hash2(i + 1, j) * f) * (1 - g) + (hash2(i, j + 1) * (1 - f) + hash2(i + 1, j + 1) * f) * g;
}

/* with finer parts, for edges that do not look like a grid */
static float rough(float x, float y)
{
    return noise(x, y) * 0.60f + noise(x * 2.3f + 5, y * 2.3f) * 0.27f + noise(x * 5.1f, y * 5.1f + 5) * 0.13f;
}

/* ---- the track -------------------------------------------------------------------- */

#define TRACKS 7
#define WAYS_MAX 24
#define PADS 4
enum { G_GRASS, G_SAND, G_DESERT, G_SNOW, G_MOON, G_CITY, G_SKY };
enum { W_LAKE, W_SEA, W_NONE, W_ICE, W_VOID };
/* what a piece of road is, from its point to the next one */
enum { T_ROAD, T_WOOD, T_GAP, T_ICE };
enum { K_RED, K_BLUE, K_CORNERS, K_SNOW, K_STREET, K_GLOW }; /* the edge of the road */
static const struct {
    const char *name, *about;
    /* the points, the start at the first one. r 0: a soft curve through all of
     * them, else straight lines with corners of that radius, 1 for a point on
     * a straight line. w: half the width */
    struct {
        short x, y, r, w, t;
    } way[WAYS_MAX];
    float pad[PADS];        /* boosts on the road: point and fraction, as 3.5 */
    int edge, laps;
    int ground, water;
    float grip, jump, pull; /* 1: dry road, speed up at a ramp, gravity */
    tone light, road;       /* of everything, of the asphalt */
    rgb sky0, sky1;         /* top, horizon */
    rgb haze, out;          /* far away, outside of the map */
    float snow, far_, near_; /* heights of the mountains, 1: the Alps */
    int tall, low, house, house2; /* what stands around */
} trk[TRACKS] = {
    { "SOTA HILLS", "summits, huts and masts",
      { { 386, 896, 0, 40, 0 }, { 386, 656, 0, 40, 0 }, { 426, 456, 0, 40, 0 }, { 576, 376, 0, 40, 0 }, { 726, 446, 0, 40, 0 },
        { 736, 636, 0, 40, 0 }, { 846, 746, 0, 40, 0 }, { 966, 666, 0, 40, 0 }, { 956, 486, 0, 40, 0 }, { 1056, 376, 0, 40, 0 },
        { 1161, 486, 0, 40, 0 }, { 1146, 736, 0, 40, 0 }, { 1156, 996, 0, 40, 0 }, { 1036, 1146, 0, 40, 0 }, { 876, 1076, 0, 40, 0 },
        { 776, 936, 0, 40, 0 }, { 636, 956, 0, 40, 0 }, { 586, 1116, 0, 40, 0 }, { 456, 1146, 0, 40, 0 }, { 391, 1046, 0, 40, 0 } },
      { 0 }, K_RED, 3,
      G_GRASS, W_LAKE, 1, 78, 175, { 1, 1, 1 }, { 1, 1, 1 }, { 20, 84, 214, 255 }, { 172, 222, 255, 255 }, { 138, 192, 176, 255 }, { 78, 168, 66, 255 },
      1, 1, 1, S_TREE, S_BUSH, S_HUT, S_TENT },
    { "DXPEDITION", "islands, piers and a jump",
      { { 190, 1000, 1, 42, T_ROAD }, { 190, 640, 110, 42, T_ROAD }, { 420, 470, 90, 36, T_ROAD }, { 560, 470, 1, 28, T_WOOD }, { 800, 470, 1, 36, T_ROAD },
        { 970, 470, 75, 38, T_ROAD }, { 970, 220, 85, 40, T_ROAD }, { 1310, 220, 110, 40, T_ROAD }, { 1310, 500, 1, 31, T_WOOD }, { 1310, 650, 1, 31, T_GAP },
        { 1310, 736, 1, 36, T_WOOD }, { 1310, 890, 1, 44, T_ROAD }, { 1310, 1200, 100, 44, T_ROAD }, { 1080, 1330, 85, 38, T_ROAD }, { 880, 1110, 75, 38, T_ROAD },
        { 700, 1330, 80, 34, T_ROAD }, { 590, 1330, 1, 28, T_WOOD }, { 390, 1330, 1, 38, T_ROAD }, { 250, 1330, 120, 42, T_ROAD } },
      { 8.45f }, K_BLUE, 3,
      G_SAND, W_SEA, 0.95f, 78, 175, { 1.04f, 1.02f, 0.97f }, { 1.10f, 1.05f, 0.96f }, { 10, 110, 226, 255 }, { 150, 232, 250, 255 }, { 150, 218, 232, 255 }, { 40, 140, 214, 255 },
      0, 0.16f, 0.10f, S_PALM, S_BUSH, S_PARASOL, S_TENT },
    { "GREYLINE", "highways and a crossing",
      { { 230, 1000, 1, 50, T_ROAD }, { 230, 520, 66, 50, T_ROAD }, { 560, 520, 66, 50, T_ROAD }, { 560, 210, 66, 50, T_ROAD }, { 1000, 210, 100, 50, T_ROAD },
        { 1000, 1310, 70, 50, T_ROAD }, { 1310, 1310, 100, 50, T_ROAD }, { 1310, 780, 66, 50, T_ROAD }, { 530, 780, 66, 50, T_ROAD }, { 530, 1310, 80, 50, T_ROAD },
        { 230, 1310, 90, 50, T_ROAD } },
      { 4.28f, 4.72f, 7.25f, 7.80f }, K_CORNERS, 3,
      G_DESERT, W_NONE, 1, 78, 175, { 1.08f, 0.82f, 0.66f }, { 1.12f, 1.0f, 0.95f }, { 60, 44, 128, 255 }, { 255, 168, 84, 255 }, { 232, 152, 116, 255 }, { 200, 154, 114, 255 },
      0, 0.9f, 0.5f, S_CACTUS, S_ROCK, S_DISH, S_HUT },
    { "AURORA", "hairpins and a frozen lake",
      { { 620, 1340, 1, 32, T_ROAD }, { 190, 1340, 80, 32, T_ROAD }, { 190, 1090, 50, 30, T_ROAD }, { 640, 1090, 52, 30, T_ROAD }, { 640, 950, 52, 30, T_ROAD },
        { 220, 950, 52, 30, T_ROAD }, { 220, 810, 52, 30, T_ROAD }, { 660, 810, 64, 30, T_ROAD }, { 660, 560, 56, 30, T_ROAD }, { 250, 560, 56, 30, T_ROAD },
        { 250, 230, 90, 32, T_ROAD }, { 720, 190, 120, 34, T_ROAD }, { 880, 330, 1, 92, T_ICE }, { 1220, 800, 1, 34, T_ROAD }, { 1320, 980, 80, 32, T_ROAD },
        { 1320, 1340, 110, 32, T_ROAD } },
      { 0 }, K_SNOW, 2,
      G_SNOW, W_ICE, 0.70f, 78, 175, { 0.66f, 0.80f, 1.0f }, { 1.18f, 1.22f, 1.30f }, { 6, 10, 38, 255 }, { 30, 70, 104, 255 }, { 70, 104, 148, 255 }, { 148, 182, 224, 255 },
      0.62f, 0.5f, 0.6f, S_SNOWPINE, S_PENGUIN, S_IGLOO, S_HUT },
    { "MOONBOUNCE", "long jumps, no hurry down",
      { { 250, 1000, 1, 46, T_ROAD }, { 250, 290, 140, 46, T_ROAD }, { 600, 290, 1, 46, T_GAP }, { 745, 290, 1, 50, T_ROAD }, { 1290, 290, 150, 48, T_ROAD },
        { 1290, 640, 1, 46, T_GAP }, { 1290, 790, 1, 52, T_ROAD }, { 1290, 1060, 110, 48, T_ROAD }, { 780, 1060, 90, 44, T_ROAD }, { 780, 620, 90, 44, T_ROAD },
        { 510, 620, 90, 44, T_ROAD }, { 510, 830, 1, 44, T_GAP }, { 510, 960, 1, 48, T_ROAD }, { 510, 1300, 110, 46, T_ROAD }, { 250, 1300, 110, 46, T_ROAD } },
      { 8.4f }, K_RED, 3,
      G_MOON, W_NONE, 0.86f, 56, 74, { 1, 1, 1.02f }, { 1.06f, 1.06f, 1.10f }, { 2, 2, 8, 255 }, { 10, 10, 24, 255 }, { 96, 96, 108, 255 }, { 150, 150, 158, 255 },
      0, 0.75f, 0.5f, S_MOONROCK, S_ASTRONAUT, S_LANDER, S_DOME },
    { "CONTEST CITY", "tight streets, 3 crossings",
      { { 600, 1330, 1, 42, T_ROAD }, { 220, 1330, 58, 42, T_ROAD }, { 220, 220, 58, 42, T_ROAD }, { 560, 220, 58, 42, T_ROAD }, { 560, 1060, 58, 42, T_ROAD },
        { 1320, 1060, 62, 42, T_ROAD }, { 1320, 220, 62, 42, T_ROAD }, { 920, 220, 58, 42, T_ROAD }, { 920, 630, 58, 42, T_ROAD }, { 390, 630, 56, 42, T_ROAD },
        { 390, 845, 56, 42, T_ROAD }, { 740, 845, 56, 42, T_ROAD }, { 740, 1330, 58, 42, T_ROAD } },
      { 1.45f, 4.62f }, K_STREET, 2,
      G_CITY, W_NONE, 0.92f, 78, 175, { 0.74f, 0.74f, 0.98f }, { 0.80f, 0.82f, 0.92f }, { 10, 8, 34, 255 }, { 96, 44, 108, 255 }, { 58, 40, 88, 255 }, { 56, 58, 74, 255 },
      0, 1, 1, S_TOWER, S_LAMP, S_BLOCK, S_BLOCK },
    { "WATERFALL", "a road in space, no edges",
      { { 210, 900, 1, 38, T_ROAD }, { 210, 250, 100, 38, T_ROAD }, { 530, 250, 85, 36, T_ROAD }, { 530, 570, 85, 36, T_ROAD }, { 860, 570, 85, 36, T_ROAD },
        { 860, 230, 90, 36, T_ROAD }, { 1300, 230, 115, 38, T_ROAD }, { 1300, 690, 1, 38, T_GAP }, { 1300, 770, 1, 44, T_ROAD }, { 1300, 1010, 95, 38, T_ROAD },
        { 1010, 1010, 85, 36, T_ROAD }, { 1010, 1310, 95, 38, T_ROAD }, { 620, 1310, 1, 38, T_GAP }, { 540, 1310, 1, 44, T_ROAD }, { 210, 1310, 115, 38, T_ROAD } },
      { 0.55f, 6.55f, 11.5f }, K_GLOW, 3,
      G_SKY, W_VOID, 1, 78, 175, { 1, 1, 1 }, { 1, 1, 1 }, { 6, 4, 26, 255 }, { 38, 30, 110, 255 }, { 34, 26, 92, 255 }, { 14, 10, 46, 255 },
      0, 0, 0, S_SAT, S_BALLOON, S_SAT, S_BALLOON },
};
static int track;               /* the player's choice */
static int built = -1;          /* the one in map[], only to be read while nothing is being built */
static int theme;               /* of the one that is being built, or built */

static int ways(int t)
{
    int n = 0;

    while (n < WAYS_MAX && trk[t].way[n].x)
        n++;
    return n;
}

/* how a sprite stands: its point on the ground in its picture, its size in the
 * world, how close a kart gets, how long its shadow is */
static const struct {
    int s;
    float ax, ay, k, r, shadow;
} stand[] = {
    { S_TREE, 24, 70, 0.90f, 12, 17 },     { S_BUSH, 24, 28, 0.60f, 10, 12 },  { S_MAST, 32, 124, 1.70f, 12, 15 },
    { S_HUT, 48, 83.5f, 1.05f, 30, 34 },   { S_TENT, 40, 62, 0.80f, 20, 24 },  { S_TYRES, 40, 26, 0.55f, 12, 14 },
    { S_POST, 24, 30, 0.75f, 0, 9 },       { S_POST_R, 24, 30, 0.75f, 0, 9 },  { S_PALM, 40, 89.5f, 0.86f, 10, 18 },
    { S_PARASOL, 36, 50, 0.80f, 14, 22 },  { S_CACTUS, 24, 58, 0.80f, 9, 12 }, { S_ROCK, 28, 31, 0.80f, 15, 16 },
    { S_DISH, 48, 102.5f, 1.35f, 26, 46 }, { S_SNOWPINE, 24, 70, 0.90f, 12, 17 }, { S_IGLOO, 40, 62, 1.0f, 26, 28 },
    { S_PENGUIN, 20, 43.5f, 0.50f, 7, 8 }, { S_LANDER, 48, 77.5f, 0.95f, 24, 26 }, { S_MOONROCK, 28, 31, 0.85f, 15, 16 },
    { S_DOME, 52, 54, 1.05f, 30, 34 },     { S_ASTRONAUT, 20, 50.5f, 0.55f, 7, 8 }, { S_TOWER, 36, 172, 1.15f, 24, 10 },
    { S_BLOCK, 48, 86, 1.0f, 32, 10 },     { S_LAMP, 20, 68, 0.80f, 5, 3 },      { S_SAT, 48, 84, 0.85f, 0, 0 },
    { S_BALLOON, 28, 104, 0.80f, 0, 0 },
};

static int stand_of(int s)
{
    for (int i = 0; i < (int)(sizeof(stand) / sizeof(stand[0])); i++)
        if (stand[i].s == s)
            return i;
    return 0;
}

static rgb lit(rgb c, tone l)
{
    const int r = (int)(c.r * l.r), g = (int)(c.g * l.g), b = (int)(c.b * l.b);

    return (rgb){ (uint8_t)(r > 255 ? 255 : r), (uint8_t)(g > 255 ? 255 : g), (uint8_t)(b > 255 ? 255 : b), 255 };
}

#define TMAX 2400
static struct {
    float x, y, a, c; /* the direction, and how much it turns: rad per point */
    float w;          /* half the width */
    uint8_t t, pad;   /* T_, a boost is here */
    uint8_t cross;    /* on a crossing 1, the stripes in front of it 2 */
    float o, lx, ly, lc; /* the racing line: beside the middle, where, how much it turns */
} tr[TMAX];
static int tn; /* points, 4 units apart */
static int ramp[4], ramps;        /* the points where a gap begins */
static float mm_x, mm_y, mm_k;    /* for the small map */

static float wrap(float a)
{
    while (a > PI)
        a -= 2 * PI;
    while (a < -PI)
        a += 2 * PI;
    return a;
}

static int ti(int i)
{
    return ((i % tn) + tn) % tn;
}

/*
 * The line of track tk, one point for each 4 units: x, y, and where it is
 * between the points of the table (3.5: in the middle after the third). Called
 * by the thread that builds and by the screen at the same time: no globals.
 */
struct spot {
    float x, y, u;
};

static int line_soft(int tk, struct spot *o, int max)
{
    const int n = ways(tk);
    float px = 0, py = 0, left = 0;
    int m = 0;

    for (float t = 0; t < n && m < max; t += 0.002f) {
        const int i = (int)t;
        const float f = t - i;
        float v[2];
        for (int k = 0; k < 2; k++) {
#define WAY(q) (k ? trk[tk].way[(i + (q) + n) % n].y : trk[tk].way[(i + (q) + n) % n].x)
            const float a = WAY(-1), b = WAY(0), c = WAY(1), d = WAY(2);
            v[k] = 0.5f * (2 * b + (c - a) * f + (2 * a - 5 * b + 4 * c - d) * f * f + (3 * b - a - 3 * c + d) * f * f * f);
        }
        left -= m ? hypotf(v[0] - px, v[1] - py) : 0;
        if (left <= 0) {
            o[m++] = (struct spot){ v[0], v[1], t };
            left += 4;
        }
        px = v[0];
        py = v[1];
    }
    return m;
}

static int line_hard(int tk, struct spot *o, int max)
{
    const int n = ways(tk);
    float px = trk[tk].way[0].x, py = trk[tk].way[0].y, left = 0;
    int m = 0;

    /* from the end of the last corner to this corner, then around it */
    for (int i = 1; i <= n; i++) {
        const int a = i - 1, b = i % n, c = (i + 1) % n;
        const float bx = trk[tk].way[b].x, by = trk[tk].way[b].y;
        float ux = bx - trk[tk].way[a].x, uy = by - trk[tk].way[a].y, vx = trk[tk].way[c].x - bx, vy = trk[tk].way[c].y - by;
        const float lu = hypotf(ux, uy), lv = hypotf(vx, vy), rad = trk[tk].way[b].r;
        ux /= lu, uy /= lu, vx /= lv, vy /= lv;
        const float turn = wrap(atan2f(vy, vx) - atan2f(uy, ux)), cut_ = i < n && rad > 1 ? rad * tanf(fabsf(turn) / 2) : 0;
        const float ex = bx - ux * cut_, ey = by - uy * cut_, len = hypotf(ex - px, ey - py), arc = cut_ > 0 ? rad * fabsf(turn) : 0;
        const float off = hypotf(px - trk[tk].way[a].x, py - trk[tk].way[a].y);
        for (; left < len && m < max; left += 4)
            o[m++] = (struct spot){ px + ux * left, py + uy * left, a + (off + left) / lu };
        left -= len;
        const float sg = turn > 0 ? 1 : -1, cx = ex - uy * rad * sg, cy = ey + ux * rad * sg, a0 = atan2f(ey - cy, ex - cx);
        for (; left < arc && m < max; left += 4) {
            const float w = a0 + sg * left / rad;
            o[m++] = (struct spot){ cx + cosf(w) * rad, cy + sinf(w) * rad, left < arc / 2 ? i - 0.001f : i + 0.001f };
        }
        left -= arc;
        px = bx + vx * cut_;
        py = by + vy * cut_;
    }
    return m;
}

static int line_of(int tk, struct spot *o, int max)
{
    return trk[tk].way[0].r ? line_hard(tk, o, max) : line_soft(tk, o, max);
}

/* so that it fits into a square of size pixels */
static void fit(const struct spot *o, int n, float size, float *x, float *y, float *k)
{
    float x0 = 1e9f, y0 = 1e9f, x1 = 0, y1 = 0;

    for (int i = 0; i < n; i++) {
        x0 = fminf(x0, o[i].x);
        y0 = fminf(y0, o[i].y);
        x1 = fmaxf(x1, o[i].x);
        y1 = fmaxf(y1, o[i].y);
    }
    *k = size / fmaxf(x1 - x0, y1 - y0);
    *x = (x0 + x1) / 2 - size / 2 / *k;
    *y = (y0 + y1) / 2 - size / 2 / *k;
}

static void track_make(void)
{
    static struct spot o[TMAX];
    const int n = ways(theme);

    tn = line_of(theme, o, TMAX);
    fit(o, tn, 30, &mm_x, &mm_y, &mm_k);
    memset(tr, 0, sizeof(tr));
    ramps = 0;
    for (int i = 0; i < tn; i++) {
        const int a = (int)o[i].u % n, b = (a + 1) % n;
        const float f = fminf(1, (o[i].u - (int)o[i].u) * 6); /* the width changes soon after a point */
        const int before = trk[theme].way[(a + n - 1) % n].w;
        tr[i].x = o[i].x;
        tr[i].y = o[i].y;
        tr[i].t = (uint8_t)trk[theme].way[a].t;
        tr[i].w = trk[theme].way[0].r ? before + (trk[theme].way[a].w - before) * f * f * (3 - 2 * f) : trk[theme].way[a].w;
        (void)b;
        for (int p = 0; p < PADS; p++)
            if (trk[theme].pad[p] > 0 && i && o[i].u >= trk[theme].pad[p] && o[i - 1].u < trk[theme].pad[p])
                for (int q = 0; q < 7; q++)
                    tr[(i + q) % TMAX].pad = 1;
    }
    for (int i = 0; i < tn; i++) {
        tr[i].a = atan2f(tr[ti(i + 2)].y - tr[ti(i - 2)].y, tr[ti(i + 2)].x - tr[ti(i - 2)].x);
        if (tr[i].t == T_GAP && tr[ti(i - 1)].t != T_GAP && ramps < 4)
            ramp[ramps++] = i;
    }
    for (int i = 0; i < tn; i++)
        tr[i].c = wrap(tr[ti(i + 4)].a - tr[ti(i - 4)].a) / 8;
    for (int i = 0; i < tn; i++) /* where another part of it is on the same place */
        for (int j = i + 40; j < tn && j - i < tn - 40; j++)
            if (fabsf(tr[i].x - tr[j].x) < 3 && fabsf(tr[i].y - tr[j].y) < 3)
                for (int q = -19; q <= 19; q++) {
                    const uint8_t v = abs(q) * 4 < tr[i].w + 5 ? 1 : abs(q) * 4 < tr[i].w + 19 ? 2 : 0;
                    if (v && tr[ti(i + q)].cross != 1)
                        tr[ti(i + q)].cross = v;
                    if (v && tr[ti(j + q)].cross != 1)
                        tr[ti(j + q)].cross = v;
                }
}

static float bend(float ax, float ay, float bx, float by, float cx, float cy)
{
    const float l = hypotf(bx - ax, by - ay) * hypotf(cx - bx, cy - by) * hypotf(cx - ax, cy - ay);

    return l > 1e-3f ? 2 * ((bx - ax) * (cy - by) - (by - ay) * (cx - bx)) / l : 0;
}

/* The racing line for the drivers of PILE-UP: each point goes to where the line
 * bends as much as at the points before and after it, first in long steps, then
 * in short ones (the method K1999 by Remi Coulom). */
static void line_make(void)
{
    for (int step = 64; step; step /= 2) {
        const int n = tn / step;
        for (int it = 0; it < 60; it++)
            for (int j = 0; j < n; j++) {
                int at[5];
                for (int q = 0; q < 5; q++)
                    at[q] = (j + q - 2 + n) % n * tn / n;
                float x[5], y[5];
                for (int q = 0; q < 5; q++) {
                    x[q] = tr[at[q]].x - sinf(tr[at[q]].a) * tr[at[q]].o;
                    y[q] = tr[at[q]].y + cosf(tr[at[q]].a) * tr[at[q]].o;
                }
                const int i = at[2];
                const float nx = -sinf(tr[i].a), ny = cosf(tr[i].a), dx = x[3] - x[1], dy = y[3] - y[1];
                const float c0 = bend(x[0], y[0], x[1], y[1], x[2], y[2]), c1 = bend(x[2], y[2], x[3], y[3], x[4], y[4]);
                const float l0 = hypotf(x[2] - x[1], y[2] - y[1]), l1 = hypotf(x[3] - x[2], y[3] - y[2]);
                const float want = (l1 * c0 + l0 * c1) / (l0 + l1 + 1e-6f), cr = dx * ny - dy * nx;
                if (fabsf(cr) < 1e-3f)
                    continue;
                float o = -(dx * (tr[i].y - y[1]) - dy * (tr[i].x - x[1])) / cr; /* straight between its neighbours */
                const float one = bend(x[1], y[1], tr[i].x + nx * (o + 0.1f), tr[i].y + ny * (o + 0.1f), x[3], y[3]) * 10;
                if (fabsf(one) > 1e-9f)
                    o += want / one;
                const float most = tr[i].w - (tr[i].t == T_GAP || tr[i].t == T_WOOD ? 22 : trk[theme].water == W_VOID ? 17 : 13);
                tr[i].o = fmaxf(-most, fminf(most, o));
            }
        for (int j = 0; j < n && step > 1; j++) { /* the points between */
            const int a = j * tn / n, b = (j + 1) * tn / n;
            for (int i = a + 1; i < b; i++)
                tr[i].o = tr[a].o + (tr[b % tn].o - tr[a].o) * (i - a) / (b - a);
        }
    }
    for (int i = 0; i < tn; i++) {
        tr[i].lx = tr[i].x - sinf(tr[i].a) * tr[i].o;
        tr[i].ly = tr[i].y + cosf(tr[i].a) * tr[i].o;
    }
    for (int i = 0; i < tn; i++)
        tr[i].lc = 4 * bend(tr[ti(i - 5)].lx, tr[ti(i - 5)].ly, tr[i].lx, tr[i].ly, tr[ti(i + 5)].lx, tr[ti(i + 5)].ly);
}

/* the distance to the road everywhere, coarse: one value for each 8 x 8 units,
 * to all of it and to what is on land */
#define RC (MAP / 8 + 1)
static float rdist[2][RC][RC];

static void rdist_make(void)
{
    for (int y = 0; y < RC; y++)
        for (int x = 0; x < RC; x++) {
            float m[2] = { 1e9f, 1e9f };
            for (int i = 0; i < tn; i += 3) {
                const float dx = x * 8 - tr[i].x, dy = y * 8 - tr[i].y, d = dx * dx + dy * dy;
                m[0] = d < m[0] ? d : m[0];
                if (tr[i].t == T_ROAD)
                    m[1] = d < m[1] ? d : m[1];
            }
            rdist[0][y][x] = sqrtf(m[0]);
            rdist[1][y][x] = sqrtf(m[1]);
        }
}

static float off_(int k, float x, float y)
{
    const float u = fmaxf(0, fminf(RC - 1.01f, x / 8)), v = fmaxf(0, fminf(RC - 1.01f, y / 8));
    const int i = (int)u, j = (int)v;
    const float f = u - i, g = v - j;

    return (rdist[k][j][i] * (1 - f) + rdist[k][j][i + 1] * f) * (1 - g) + (rdist[k][j + 1][i] * (1 - f) + rdist[k][j + 1][i + 1] * f) * g;
}

static float off_road(float x, float y)
{
    return off_(0, x, y);
}

/* the distance to the water, below 0: in it */
static float lake(float x, float y)
{
    switch (trk[theme].water) {
    case W_SEA: return 98 + 46 * noise(x / 55, y / 55) - off_(1, x, y);
    case W_VOID:
    case W_NONE: return 1e3f;
    case W_ICE: { /* long, under the part without a road */
        const float dx = 1210 - 890, dy = 785 - 345, t = fmaxf(0, fminf(1, ((x - 890) * dx + (y - 345) * dy) / (dx * dx + dy * dy)));
        return hypotf(x - 890 - t * dx, y - 345 - t * dy) - 128 * sinf(0.35f + t * 2.44f) - 30 * noise(x / 60, y / 60);
    }
    default: return hypotf(x - 556, (y - 676) / 1.9f) - 62 - 14 * noise(x / 40, y / 40);
    }
}

#define THINGS 330
static struct {
    float x, y;
    int s;
} thing[THINGS];
static int things;

static void things_make(void);

/* the line most karts take: to the inside of the corner, smooth */
static float line_at(int i)
{
    float c = 0;

    for (int j = -10; j <= 10; j += 2)
        c += tr[ti(i + j)].c;
    c *= 1 / 11.0f;
    return fmaxf(-20, fminf(20, c * 420));
}

/* arrows on the road: the boosts, and the ramp in front of a gap */
static bool chevron(float along, float side, rgb *c)
{
    const float v = fmodf(2 * 4 * TMAX + along + fabsf(side) * 0.8f, 12); /* along can be negative */

    *c = v < 6 ? col(255, 226, 40) : col(30, 34, 60);
    return true;
}

/* WATERFALL: the road is the picture of a receiver, signals along it */
static rgb fall_at(float along, float side, float w, int X, int Y)
{
    static const float at_[7] = { -0.80f, -0.52f, -0.27f, 0.04f, 0.33f, 0.60f, 0.84f };
    float p = 0.10f + 0.26f * hash2(X, Y) * noise(side / 2, along / 3) + 0.10f * noise(side / 9, along / 40);

    for (int i = 0; i < 7; i++) {
        const float wide = i == 3 ? 4.2f : i == 5 ? 2.4f : 1.0f, d = (side / w - at_[i]) * w + 1.6f * (noise(along / 50, i * 7.0f) - 0.5f) * 2;
        float on = noise(along / 70, i * 3.0f + 20) > 0.36f;
        if (i == 1 || i == 6) /* Morse */
            on = noise(along / 5, i * 9.0f) > 0.48f;
        if (i == 3) /* speech */
            on *= 0.45f + 0.75f * noise(along / 4, 50);
        p += on * (i == 3 ? 0.55f * noise(side / 1.2f, along / 2.5f) + 0.2f : 0.62f) * expf(-d * d / (wide * wide));
    }
    if (fabsf(side) > w - 2.6f)
        return col(150, 240, 255);
    if (along >= 0 && along < 18)
        return ((int)floorf(along / 6) + (int)floorf((side + 120) / 6)) & 1 ? col(26, 26, 34) : col(246, 246, 248);
    /* dark blue, blue, green, yellow, red */
    static const rgb m[5] = { { 10, 14, 66, 255 }, { 28, 84, 214, 255 }, { 40, 206, 170, 255 }, { 250, 226, 70, 255 }, { 250, 70, 44, 255 } };
    p = fminf(0.999f, fmaxf(0, p)) * 4;
    return mix(m[(int)p], m[(int)p + 1], p - (int)p);
}

static rgb wood_at(float x, float y, float along, float side, float w)
{
    const float b = floorf(along / 6), g = fmodf(along + 600, 6), l = 0.78f + 0.30f * hash2((int)b, 7) + 0.10f * noise(side / 2, b * 3) - 0.05f;

    (void)x;
    (void)y;
    if (g < 0.9f) /* between two boards the water */
        return col(40, 60, 70);
    rgb c = col((int)(186 * l), (int)(140 * l), (int)(92 * l));
    if (fabsf(side) > w - 3.2f)
        c = col((int)(122 * l), (int)(84 * l), (int)(54 * l));
    if (fabsf(fabsf(side) - w + 8) < 0.8f && g > 2 && g < 3.6f)
        c = col(90, 90, 96); /* nails */
    return c;
}

static rgb road_at(float x, float y, int X, int Y, float along, float side, float line, float curve_, float w, bool cross)
{
    const float n = hash2(X, Y);
    float g = 92 + 15 * (n - 0.5f) + 16 * (noise(x / 17, y / 17) - 0.5f) + 12 * (noise(side / 3, along / 60) - 0.5f);

    const float q = (side - line) / 10; /* rubber on the line */
    g *= 1 - 0.20f * expf(-q * q);
    if (fabsf(curve_) > 0.026f && (fabsf(side - line * 0.7f - 4) < 0.9f || fabsf(side - line * 0.7f + 4) < 0.9f) && noise(along / 13, 3) > 0.35f)
        g *= 0.74f; /* tyre marks */
    if (fabsf(noise(x / 10, y / 10) - 0.5f) < 0.014f && noise(x / 46 + 9, y / 46) > 0.60f)
        g *= 0.66f; /* cracks */
    rgb c = col((int)g, (int)g, (int)g + 15);
    const float r = fabsf(side);
    const int e = trk[theme].edge;
    if (e != K_SNOW && !cross && r > w - 4.2f && r < w - 2.2f && n + noise(x / 6, y / 6) > 0.35f)
        c = mix(c, col(236, 236, 240), 0.9f);
    const bool mid = e == K_SNOW || cross ? false : e == K_STREET ? r < 1.3f && fmodf(along + 32, 22) > 11 : e == K_CORNERS ? fabsf(r - 2.4f) < 0.9f : r < 1.1f && fmodf(along + 32, 32) > 15;
    if (mid && n + noise(x / 5, y / 5) > 0.40f)
        c = mix(c, e == K_BLUE || e == K_STREET ? col(240, 240, 244) : col(244, 212, 92), 0.9f);
    if (along >= 0 && along < 18)
        c = ((int)floorf(along / 6) + (int)floorf((side + 120) / 6)) & 1 ? col(26, 26, 34) : col(246 - (int)(14 * n), 246 - (int)(14 * n), 248);
    return c;
}

/* blocks of 96 units: pavement along the street, then yards, parks, car parks */
static rgb city_at(float x, float y, int X, int Y, float r)
{
    const float n = hash2(X, Y), q = 0.90f + 0.12f * n;
    const int kind = (int)(hash2((int)(x / 96), (int)(y / 96) + 5) * 3.99f);
    rgb c;

    if (r < 66) { /* r is 40 at the street */
        c = fmodf(x, 8) < 0.7f || fmodf(y, 8) < 0.7f ? col(104, 106, 118) : col(150, 152, 164);
    } else if (kind == 0) {
        c = mix(col(50, 104, 60), col(36, 82, 50), noise(x / 5, y / 5));
        if (fabsf(fmodf(x + y, 96) - 48) < 4)
            c = col(150, 140, 120);
    } else if (kind == 1) {
        c = col(64, 66, 78);
        if (fmodf(x, 14) < 1 && fmodf(y, 48) < 26)
            c = col(206, 208, 216);
    } else if (kind == 2) {
        c = ((int)(x / 6) + (int)(y / 6)) & 1 ? col(122, 98, 92) : col(138, 112, 104);
    } else {
        c = col(84, 86, 100);
    }
    return col((int)(c.r * q), (int)(c.g * q), (int)(c.b * q));
}

static rgb ground_at(float x, float y, int X, int Y, float r)
{
    static const struct {
        rgb a, b, dry, dirt; /* two tones, patches, next to the kerb */
        float beds;          /* flowers or stones */
    } gr[7] = {
        { { 96, 196, 74, 255 }, { 80, 178, 68, 255 }, { 176, 186, 84, 255 }, { 166, 138, 96, 255 }, 0.955f },
        { { 246, 224, 164, 255 }, { 240, 214, 150, 255 }, { 116, 190, 84, 255 }, { 222, 190, 128, 255 }, 0.975f },
        { { 226, 184, 142, 255 }, { 212, 166, 124, 255 }, { 190, 128, 96, 255 }, { 180, 134, 104, 255 }, 0.96f },
        { { 244, 250, 255, 255 }, { 230, 240, 252, 255 }, { 196, 218, 244, 255 }, { 206, 220, 238, 255 }, 0.985f },
        { { 168, 168, 174, 255 }, { 150, 150, 157, 255 }, { 124, 124, 132, 255 }, { 138, 138, 146, 255 }, 0.97f },
        { { 0, 0, 0, 255 }, { 0, 0, 0, 255 }, { 0, 0, 0, 255 }, { 0, 0, 0, 255 }, 1 },
        { { 0, 0, 0, 255 }, { 0, 0, 0, 255 }, { 0, 0, 0, 255 }, { 0, 0, 0, 255 }, 1 },
    };
    const int k = trk[theme].ground;

    if (k == G_CITY)
        return city_at(x, y, X, Y, r);
    if (k == G_SKY) { /* the night side of the Earth, far below */
        const float cl = rough(x / 70, y / 70), land = rough(x / 130 + 9, y / 130);
        rgb c = mix(col(12, 10, 44), col(22, 26, 74), cl);
        if (land > 0.52f) {
            c = mix(c, col(26, 30, 50), 0.8f);
            const float l = rough(x / 16 + 40, y / 16);
            if (l > 0.60f && hash2(X >> 1, Y >> 1) > 0.72f)
                c = col(255, 206, 110);
        }
        return cl > 0.62f ? mix(c, col(96, 100, 160), fminf(0.5f, (cl - 0.62f) * 4)) : c;
    }
    const float blade = hash2(X, Y >> 2) * 0.5f + hash2(X >> 1, Y) * 0.5f;
    const float tuft = noise(x / 3.1f, y / 3.1f), big = k == G_GRASS ? noise(x / 31, y / 31) : rough(x / 34, y / 34);
    float q, t;

    if (k == G_GRASS) {
        q = 0.74f + 0.20f * big + 0.20f * blade - (tuft > 0.70f ? 0.13f : 0);
        t = (((int)x >> 6) + ((int)y >> 6)) & 1 ? 0 : 1;
    } else { /* waves of the wind */
        const float w = sinf((x * 0.5f + y * 0.9f) / (k == G_SNOW ? 6.5f : 4.2f) + 5 * noise(x / 24, y / 24));
        q = 0.86f + 0.10f * big + 0.07f * blade + (k == G_MOON ? 0 : k == G_SNOW ? 0.035f : 0.055f) * w;
        t = noise(x / 70 + 7, y / 70);
    }
    rgb c = mix(gr[k].a, gr[k].b, t);
    c = col((int)(c.r * q), (int)(c.g * q), (int)(c.b * q));
    if (big > 0.60f) { /* dry places, green ones on the island */
        const rgb d = gr[k].dry;
        c = mix(c, k == G_SAND ? col((int)(d.r * q), (int)(d.g * q), (int)(d.b * q)) : d, fminf(k == G_SAND ? 0.95f : 0.45f, (big - 0.60f) * (k == G_SAND ? 9 : 2)));
    }
    const float bed = noise(x / 26 + 50, y / 26);
    if (bed > 0.62f && hash2(X >> 1, (Y >> 1) + 7) > gr[k].beds) {
        const float f = noise(x / 60, y / 60 + 20);
        if (k == G_GRASS)
            c = f > 0.55f ? col(255, 236, 110) : f > 0.42f ? col(252, 252, 255) : col(236, 110, 170);
        else
            c = k == G_SNOW ? col(255, 255, 255) : k == G_MOON ? col(96, 96, 104) : k == G_SAND ? col(255, 246, 230) : col(150, 92, 66);
    }
    if (k == G_MOON) /* craters: one in most cells of a grid, three sizes */
        for (int s_ = 0; s_ < 3; s_++) {
            static const float cell[3] = { 170, 74, 31 };
            const float g = cell[s_], u = x / g, v = y / g;
            const int i = (int)u, j = (int)v;
            const float rad = g * (0.16f + 0.20f * hash2(i + 50 * s_, j)), cx = (i + 0.4f + 0.2f * hash2(i, j + 9 + s_)) * g, cy = (j + 0.4f + 0.2f * hash2(i + 3, j + s_)) * g;
            const float dx = x - cx, dy = y - cy, d = hypotf(dx, dy) / rad;
            if (d > 1.25f || hash2(i + 7, j + 31 * s_) < 0.25f)
                continue;
            const float side = (dx + dy) / (rad * 1.42f); /* the light comes from the north west */
            const float l = d < 1 ? 0.80f + 0.24f * side * d : 1 + (1.25f - d) * (side < 0 ? 0.9f : -0.5f);
            c = col((int)(c.r * l), (int)(c.g * l), (int)(c.b * l));
        }
    const float dirt = 40 + EDGE + 3 + 7 * noise(x / 7, y / 7) - r; /* earth next to the kerb */
    if (dirt > 0) {
        const float e = 0.80f + 0.3f * hash2(X >> 1, Y >> 1);
        const rgb d = gr[k].dirt;
        c = mix(c, col((int)(d.r * e), (int)(d.g * e), (int)(d.b * e)), fminf(0.85f, dirt / 3));
    }
    return c;
}

static rgb water_at(float x, float y, float e)
{
    if (trk[theme].water == W_ICE) { /* frozen: smooth, with white cracks */
        const float w = noise(x / 14, y / 14);
        rgb c = mix(col(150, 206, 238), col(206, 236, 250), w);
        if (e > -3)
            return col(250, 252, 255);
        if (fabsf(noise(x / 19 + 3, y / 19) - 0.5f) < 0.012f || fabsf(noise(x / 11, y / 13 + 9) - 0.5f) < 0.008f)
            c = col(246, 252, 255);
        return c;
    }
    if (trk[theme].water == W_SEA) { /* beach, surf, lagoon, deep water */
        const float w = noise(x / 12, y / 4) * 0.6f + noise(x / 5, y / 2) * 0.4f, deep = fminf(1, fmaxf(0, (-e - 12) / 70));
        rgb c = mix(mix(col(86, 224, 220), col(60, 206, 214), w), mix(col(24, 112, 200), col(44, 140, 220), w), deep);
        const float surf_ = -e - 5 - 4 * noise(x / 9, y / 9);
        if (surf_ < 0)
            return mix(col(226, 204, 148), col(206, 180, 124), hash2((int)(x * 2), (int)(y * 2)) * 0.6f);
        if (surf_ < 2.5f || fabsf(surf_ - 11) < 1.2f * noise(x / 8, y / 8 + 4))
            c = mix(c, col(250, 255, 255), 0.85f);
        return w > 0.76f ? mix(c, col(235, 250, 255), 0.4f) : c;
    }
    if (e > -4)
        return mix(col(232, 216, 160), col(206, 186, 128), hash2((int)(x * 2), (int)(y * 2)) * 0.6f);
    const float w = noise(x / 9, y / 3) * 0.6f + noise(x / 4, y / 1.6f) * 0.4f;
    rgb c = mix(col(30, 108, 204), col(84, 178, 240), w);
    if (e > -6.5f || w > 0.71f)
        c = mix(c, col(235, 250, 255), 0.65f);
    return c;
}

/* the sun stands in the north west: soft shadows of what stands around */
static void shadow_at(float x, float y, float rx, float ry, float f)
{
    const int S = TEX / MAP;

    for (int j = (int)((y - ry) * S); j <= (int)((y + ry) * S); j++)
        for (int i = (int)((x - rx) * S); i <= (int)((x + rx) * S); i++) {
            if (i < 0 || j < 0 || i >= TEX || j >= TEX)
                continue;
            const float dx = ((float)i / S - x) / rx, dy = ((float)j / S - y) / ry, d = dx * dx + dy * dy;
            if (d < 1)
                map[0][j * TEX + i] = mix(map[0][j * TEX + i], col(14, 34, 40), f * fminf(1, (1 - d) * 2.5f));
        }
}

/* light on the ground */
static void glow_at(float x, float y, float rad, rgb c, float f)
{
    const int S = TEX / MAP;

    for (int j = (int)((y - rad) * S); j <= (int)((y + rad) * S); j++)
        for (int i = (int)((x - rad) * S); i <= (int)((x + rad) * S); i++) {
            if (i < 0 || j < 0 || i >= TEX || j >= TEX)
                continue;
            const float dx = ((float)i / S - x) / rad, dy = ((float)j / S - y) / rad, d = dx * dx + dy * dy;
            if (d < 1) {
                rgb *p = &map[0][j * TEX + i];
                const float l = f * (1 - d) * (1 - d);
                *p = col((int)(p->r * (1 + l) + c.r * l * 0.35f), (int)(p->g * (1 + l) + c.g * l * 0.35f), (int)(p->b * (1 + l) + c.b * l * 0.35f));
            }
        }
}

static void pano_make(void)
{
    const rgb sky0 = trk[theme].sky0, sky1 = trk[theme].sky1;
    const float hs = trk[theme].snow, hf = trk[theme].far_, hn = trk[theme].near_;
    const int gnd = trk[theme].ground;
    const bool stars = gnd == G_SNOW || gnd == G_MOON || gnd == G_SKY;
    const bool night = trk[theme].ground == G_SNOW, dusk = trk[theme].ground == G_DESERT, sea = trk[theme].water == W_SEA;

    for (int x = 0; x < 2 * PAN; x++) {
        const float a = x * PI / PAN, X = x * 0.5f;
        /* all waves fit into 360 degrees */
        const float snow = hs * (21 + 6 * sinf(3 * a + 0.6f) + 4 * sinf(8 * a + 2) + 2.2f * sinf(19 * a) + 1.3f * sinf(43 * a + 1) + 0.7f * sinf(89 * a));
        float far_ = hf * (13 + 4 * sinf(5 * a + 1) + 2.5f * sinf(11 * a) + 1.5f * sinf(23 * a + 2) + 0.6f * sinf(71 * a));
        if (dusk) /* table mountains */
            far_ = 6 + 14 * fminf(1, fmaxf(0, 3.2f * sinf(5 * a + 1) - 1.1f)) + 8 * fminf(1, fmaxf(0, 4 * sinf(9 * a) - 2.2f)) + 0.7f * sinf(71 * a);
        if (sea) /* other islands, here and there */
            far_ = 8 * fmaxf(0, sinf(3 * a + 1) - 0.55f) + 10 * fmaxf(0, sinf(7 * a + 4) - 0.82f) * 2 + 0.6f;
        const float near_ = hn * (6.5f + 2.5f * sinf(7 * a + 2) + 1.6f * sinf(17 * a));
        const float trees = trk[theme].ground == G_GRASS || night ? near_ + 2.4f * fabsf(sinf(113 * a)) + 1.4f * fabsf(sinf(179 * a + 1)) + hash2(x / 2, 5) : near_;
        /* the curtains of the aurora: their lower edge and how bright */
        const float edge = 23 + 4 * sinf(2 * a + 1) + 3 * sinf(5 * a) + 1.5f * sinf(13 * a + 2);
        const float bright = fmaxf(0.12f, 0.62f + 0.55f * sinf(3 * a + 0.5f)) * (0.66f + 0.40f * sinf(61 * a + 4 * sinf(7 * a)) * sinf(23 * a));
        for (int y = 0; y < 2 * HOR + 2; y++) {
            const float up = HOR + 0.75f - y * 0.5f, f = fminf(1, y * 0.5f / HOR);
            rgb c = mix(sky0, sky1, dusk ? f * f : f);
            const float Y = y * 0.5f;
            const float seam = fminf(1, fminf(X, PAN - X) / 40.0f);
            if (stars && hash2(x, y * 7 + 3) > (night ? 0.9955f : 0.988f))
                c = mix(c, col(255, 255, 255), 0.35f + 0.65f * hash2(y, x));
            if (gnd == G_SKY) { /* the Milky Way, and the thin air at the edge of the Earth */
                const float band = fabsf(Y - 14 - 9 * sinf(a + 0.5f)), m = rough(X / 9, Y / 5);
                c = mix(c, mix(col(150, 110, 220), col(250, 210, 240), m), fmaxf(0, 0.55f - band / 17) * m);
                c = mix(c, col(90, 190, 255), 0.85f * expf(-up / 2.6f));
            }
            if (gnd == G_MOON) { /* the Earth: sea, land, clouds, half of it in the dark */
                const float dx = wrap(a - 4.75f) * PAN / (2 * PI), dy = up - 25, d = hypotf(dx, dy) / 10.5f;
                if (d < 1) {
                    const float u = dx / 5 + 30, v = dy / 5 + 30, li = fmaxf(0.10f, fminf(1, 0.75f + (dy - dx) / 13));
                    rgb e = rough(u * 0.7f, v * 0.7f) > 0.53f ? col(70, 150, 70) : col(36, 96, 214);
                    if (rough(u * 1.1f + 9, v * 1.9f) > 0.56f)
                        e = col(244, 248, 255);
                    c = mix(c, col((int)(e.r * li), (int)(e.g * li), (int)(e.b * li)), fminf(1, (1 - d) * 11));
                } else if (d < 1.25f) {
                    c = mix(c, col(90, 160, 255), (1.25f - d) * 1.6f);
                }
            }
            if (gnd == G_CITY) { /* houses in two rows, with lights */
                for (int q = 0; q < 2; q++) {
                    const int wd = q ? 13 : 19, b = x / wd, f_ = x % wd;
                    const float h = q ? 5 + 15 * hash2(b, 3) : 9 + 22 * hash2(b, 8) * hash2(b, 9) + 4;
                    if (up > h || b >= 2 * PAN / wd)
                        continue;
                    c = q ? col(34, 28, 62) : col(58, 40, 88);
                    if (f_ % 3 == 1 && y % 3 == 1 && f_ > 1 && f_ < wd - 2 && hash2(x, y + 99 * q) > 0.55f)
                        c = q ? col(255, 214, 130) : col(190, 150, 160);
                }
                if (up < 2)
                    c = col(40, 34, 66);
            }
            if (night) {
                if (Y < edge + 2) {
                    const float h = (edge - Y) / 22, k = bright * (h < 0 ? fmaxf(0, 1 + h * 8) : expf(-1.5f * h));
                    c = mix(c, mix(col(70, 255, 150), col(190, 90, 250), fminf(1, fmaxf(0, h * 1.3f - 0.1f))), fminf(0.92f, k));
                }
            }
            if (dusk) { /* the sun, half down */
                const float dx = wrap(a - 4.4f) * PAN / (2 * PI), dy = up - 7, d = hypotf(dx, dy);
                if (d < 13)
                    c = mix(col(255, 250, 190), col(255, 196, 90), fminf(1, d / 13));
                else
                    c = mix(c, col(255, 214, 120), 0.75f * expf(-(d - 13) / 16));
            }
            const float cl = noise(X * 40.0f / PAN + 100, Y / 5.5f) * 0.5f + noise(X * 100.0f / PAN + 100, Y / 2.6f) * 0.32f + noise(X * 230.0f / PAN + 100, Y / 1.2f) * 0.18f;
            const float m = fminf(1, fmaxf(0, (cl * seam - (sea ? 0.60f : 0.555f)) * 8));
            if (Y < 30 && !stars && gnd != G_CITY)
                c = mix(c, dusk ? mix(col(255, 150, 120), col(150, 80, 130), noise(X * 100.0f / PAN + 100, Y / 2.6f + 0.5f)) : mix(col(255, 255, 255), col(198, 214, 236), noise(X * 100.0f / PAN + 100, Y / 2.6f + 0.5f)), m * fminf(1, (30 - Y) / 6));
            if (up < snow && hs > 0) {
                const float q = noise(X / 3.5f, up / 2.5f + X / 9);
                rgb e = mix(col(120, 158, 190), col(92, 128, 168), q);
                if (up > (night ? 8 : 18) + 5 * noise(X / 4, 2) && q > 0.30f)
                    e = mix(col(246, 250, 255), col(196, 212, 234), q);
                e = mix(e, col(168, 206, 226), 0.28f);
                c = night ? col((int)(e.r * 0.30f), (int)(e.g * 0.42f), (int)(e.b * 0.62f)) : e;
            }
            if (up < far_ && gnd != G_CITY && gnd != G_SKY) {
                const float q = noise(X / 2.5f, up) * 0.5f;
                if (gnd == G_MOON)
                    c = mix(col(120, 120, 130), col(74, 74, 84), fminf(1, q + up / far_ * 0.5f));
                else
                                if (dusk)
                    c = mix(mix(col(176, 84, 84), col(120, 58, 92), fminf(1, up / far_)), col(214, 110, 84), fmodf(up, 4) < 1.3f ? 0.4f : q * 0.4f);
                else if (sea)
                    c = mix(col(64, 150, 140), col(92, 178, 150), q);
                else if (night)
                    c = mix(col(34, 58, 92), col(52, 84, 122), q);
                else
                    c = mix(mix(col(74, 140, 132), col(58, 120, 112), up / far_), col(104, 164, 140), q);
            }
            if (up < trees && gnd == G_MOON)
                c = mix(col(146, 146, 154), col(104, 104, 114), noise(X / 4, up));
            else if (up < trees && gnd != G_CITY && gnd != G_SKY) {
                const float q = fminf(1, up / near_) * 0.7f + 0.3f * hash2(x, y);
                c = dusk ? mix(col(206, 122, 76), col(160, 84, 66), q) : sea ? mix(col(52, 168, 214), col(96, 204, 226), q) : night ? mix(col(120, 150, 190), col(24, 44, 66), q) : mix(col(58, 138, 72), col(26, 88, 54), q);
            }
            pano[y][x] = c;
        }
    }
}

/* the rows from y0 to y1 of the picture. Two threads do it, each one half */
static atomic_int rows_done; /* how far it is, of TEX */
static atomic_int wanted;    /* the track to have next: another one than theme stops the work */
static float *px_d;     /* for each pixel: the distance to the road as a part of its width, squared */
static uint16_t *px_at; /* the nearest point of the track */

struct rows {
    int y0, y1;
};

static void *paint(void *arg)
{
    const struct rows *q_ = arg;
    const float S = (float)TEX / MAP;

    for (int i = q_->y0 * TEX; i < q_->y1 * TEX; i++)
        px_d[i] = 1e9f;
    for (int i = 0; i < tn; i += 2) {
        if (atomic_load(&wanted) != theme)
            return NULL;
        if (tr[i].t == T_GAP && (trk[theme].water == W_SEA || trk[theme].water == W_VOID))
            continue;
        const float w2 = 1 / (tr[i].w * tr[i].w);
        const int cx = (int)(tr[i].x * S), cy = (int)(tr[i].y * S), m = (int)((tr[i].w + 22) * S);
        for (int y = cy - m < q_->y0 ? q_->y0 : cy - m; y <= cy + m && y < q_->y1; y++)
            for (int x = cx - m < 0 ? 0 : cx - m; x <= cx + m && x < TEX; x++) {
                const float dx = x / S - tr[i].x, dy = y / S - tr[i].y, q = (dx * dx + dy * dy) * w2;
                if (q < px_d[y * TEX + x]) {
                    px_d[y * TEX + x] = q;
                    px_at[y * TEX + x] = (uint16_t)i;
                }
            }
    }
    for (int Y = q_->y0; Y < q_->y1 && atomic_load(&wanted) == theme; Y++)
        for (int X = 0; X < TEX; X++) {
            const int k = Y * TEX + X, i = px_at[k];
            const bool close_ = px_d[k] < 1e8f;
            const float x = X / S, y = Y / S, w = close_ ? tr[i].w : 40, r = close_ ? sqrtf(px_d[k]) * w : 1e4f;
            const int type = close_ ? tr[i].t : T_ROAD;
            int sf = SF_GRASS, edge = trk[theme].edge;
            float along = 0, side = 0;
            rgb c;
            if (close_) {
                const float dx = x - tr[i].x, dy = y - tr[i].y, ca = cosf(tr[i].a), sa = sinf(tr[i].a);
                along = i * 4 + dx * ca + dy * sa;
                side = dy * ca - dx * sa;
            }
            if (edge == K_CORNERS && close_ && fabsf(tr[i].c) < 0.02f)
                edge = -1; /* only dust beside the straight highway */
            const float e = lake(x, y);
            if (type == T_GAP && r < w + 16 - 9 * noise(x / 9, y / 9)) { /* a crevasse across the road */
                const float in = fminf(1, (w + 16 - r) / 14);
                sf = SF_VOID;
                c = mix(col(70, 70, 80), col(6, 6, 14), in);
            } else if (trk[theme].edge == K_GLOW && r < w) {
                sf = SF_ROAD;
                c = fall_at(along, side, w, X, Y);
            } else if (trk[theme].water == W_VOID) {
                sf = SF_VOID;
                c = ground_at(x, y, X, Y, 1e3f);
                if (r < w + 5)
                    c = mix(col(120, 230, 255), c, fminf(1, (r - w) / 5));
            } else if (r < w && type == T_WOOD) {
                sf = SF_WOOD;
                c = wood_at(x, y, along, side, w);
            } else if (r < w && type == T_ICE) {
                sf = SF_ICE;
                c = mix(water_at(x, y, -40), col(120, 176, 214), 0.25f * noise(side / 4, along / 90)); /* scratched by many karts */
                if (fabsf(fabsf(side) - w + 3) < 1.4f && fmodf(along, 22) < 11)
                    c = col(255, 120, 40);
            } else if (r < w) {
                sf = SF_ROAD;
                c = lit(road_at(x, y, X, Y, along, side, line_at(i), tr[i].c, w, tr[i].cross == 1), trk[theme].road);
                if (trk[theme].ground != G_GRASS && trk[theme].ground != G_CITY && along >= 18) { /* sand or snow blown over it, ice in between */
                    const float d = rough(x / 17 + 30, y / 17) + fmaxf(0, fabsf(side) - w * 0.55f) / 70;
                    if (d > 0.70f)
                        c = mix(c, ground_at(x, y, X, Y, 1e3f), fminf(0.75f, (d - 0.70f) * 9));
                    if (trk[theme].ground == G_SNOW && rough(x / 24, y / 24 + 60) > 0.57f)
                        c = mix(c, col(150, 200, 236), 0.45f);
                }
            } else if (r < w + EDGE && type == T_ROAD && edge >= 0) {
                const float q = (r - w) / EDGE, b = fmodf(along + 140, 14);
                const float l = (1.06f - 0.28f * q) * (b < 0.8f ? 0.7f : 1) * (0.95f + 0.08f * hash2(X, Y));
                sf = SF_KERB;
                if (edge == K_STREET) {
                    c = col((int)(176 * l), (int)(178 * l), (int)(190 * l));
                } else if (edge == K_SNOW) { /* a bank of snow from the plough */
                    const float h = sinf(q * PI) * (0.8f + 0.4f * noise(x / 4, y / 4)), g = 0.74f + 0.30f * h;
                    c = col((int)(238 * g), (int)(246 * g), (int)(255 * g));
                } else if ((int)floorf(along / 14) & 1) {
                    c = edge == K_BLUE ? col((int)(36 * l), (int)(104 * l), (int)(206 * l)) : col((int)(228 * l), (int)(42 * l), (int)(44 * l));
                } else {
                    c = col((int)(244 * l), (int)(244 * l), (int)(246 * l));
                }
            } else {
                if (e < 0)
                    sf = SF_WATER;
                c = e < 0 ? water_at(x, y, e) : ground_at(x, y, X, Y, type == T_ROAD ? r - w + 40 : 1e3f);
                if (type == T_WOOD && r < w + 9 && side > 0) /* the shadow of the pier */
                    c = mix(c, col(10, 40, 70), 0.45f);
            }
            if (tr[i].cross == 2 && r < w && type == T_ROAD && close_ && fmodf(side + 180, 10) < 5 && fabsf(side) < w - 4)
                c = lit(col(226, 226, 232), trk[theme].road);
            if (r < w && close_ && type != T_ICE) {
                bool mark = tr[i].pad && fabsf(side) < 15;
                for (int q = 0; q < ramps; q++)
                    mark |= ti(ramp[q] - i) <= 7;
                if (mark)
                    chevron(-along, side, &c);
            }
            map[0][k] = lit(c, trk[theme].light);
            if (!(X & 1) && !(Y & 1))
                surf[Y / 2 * MAP + X / 2] = (uint8_t)sf;
            if (!X)
                atomic_fetch_add(&rows_done, 1);
        }
    return NULL;
}

static bool world_make(void)
{
    pthread_t t;

    for (int i = 0; i < MIPS; i++)
        map[i] = map[i] ? map[i] : malloc((size_t)(TEX >> i) * (size_t)(TEX >> i) * sizeof(rgb));
    surf = surf ? surf : malloc(MAP * MAP);
    px_d = malloc((size_t)TEX * TEX * sizeof(float));
    px_at = calloc((size_t)TEX * TEX, sizeof(uint16_t));
    if (!px_d || !px_at || !surf || !map[0] || !map[1] || !map[2] || !map[3] || !map[4]) {
        free(px_d);
        free(px_at);
        return false;
    }
    atomic_store(&rows_done, 0);
    track_make();
    line_make();
    rdist_make();
    things_make();
    struct rows up = { 0, TEX / 2 }, low = { TEX / 2, TEX };
    const bool two = pthread_create(&t, NULL, paint, &up) == 0;
    paint(&low);
    if (two)
        pthread_join(t, NULL);
    else
        paint(&up);
    free(px_d);
    free(px_at);
    if (atomic_load(&wanted) != theme)
        return false;
    for (int i = 0; i < things; i++) {
        const int q = thing[i].s;
        if (q == S_LAMP)
            glow_at(thing[i].x, thing[i].y, 62, col(255, 206, 120), 0.80f);
        if (trk[theme].ground == G_CITY && q == S_BLOCK)
            glow_at(thing[i].x, thing[i].y, 88, i & 1 ? col(255, 70, 170) : col(70, 220, 255), 0.55f);
        if (trk[theme].ground == G_SKY)
            continue;
        const float z = stand[stand_of(q)].shadow, far_ = trk[theme].ground == G_DESERT ? 1.0f : 0.45f; /* long ones at sunset */
        shadow_at(thing[i].x + z * far_, thing[i].y + z * far_, z * (far_ + 0.55f), z * 0.8f, q == S_MAST ? 0.28f : 0.50f);
    }
    for (int l = 1; l < MIPS; l++) {
        const int m = TEX >> l;
        for (int y = 0; y < m; y++)
            for (int x = 0; x < m; x++) {
                const rgb *a = &map[l - 1][2 * y * 2 * m + 2 * x], *b = a + 2 * m;
                map[l][y * m + x] = (rgb){ (uint8_t)((a[0].r + a[1].r + b[0].r + b[1].r) / 4), (uint8_t)((a[0].g + a[1].g + b[0].g + b[1].g) / 4),
                                           (uint8_t)((a[0].b + a[1].b + b[0].b + b[1].b) / 4), 255 };
            }
    }
    pano_make();
    return true;
}

/* it takes a second or two: beside the title picture */
static atomic_int made; /* 0 no, 1 on the way, 2 yes, 3 no memory */

static void *make_main(void *arg)
{
    (void)arg;
    const bool ok = world_make();

    atomic_store(&made, ok ? 2 : atomic_load(&wanted) != theme ? 0 : 3); /* 0: make_wanted() begins again */
    return NULL;
}

/* called in each frame of the screens that do not show the world */
static void make_wanted(void)
{
    pthread_t t;

    if (atomic_load(&made) == 1 || (atomic_load(&made) == 2 && built == wanted))
        return;
    if (atomic_load(&made) == 3 && theme == wanted)
        return;
    theme = built = wanted;
    atomic_store(&made, 1);
    if (pthread_create(&t, NULL, make_main, NULL) == 0)
        pthread_detach(t);
    else
        make_main(NULL);
}

static bool have(int t)
{
    return atomic_load(&made) == 2 && built == t;
}

/* ---- the race ---------------------------------------------------------------------- */

static const struct {
    const char *name;
    float vmax, acc, turn, grass;
    int bar[3]; /* shown in the choice: speed, start, grass */
} drv[3] = {
    { "Mr. Nibble", 152, 1.00f, 2.05f, 0.50f, { 4, 4, 3 } },
    { "Old Fart", 157, 0.72f, 1.95f, 0.46f, { 5, 2, 2 } },
    { "Field Day", 148, 1.35f, 2.10f, 0.64f, { 3, 5, 5 } },
};

/* the levels. Everything that makes it harder is here */
#define LEVELS 4
#ifndef RACER_PRO /* the tests compare both */
#define RACER_PRO true
#define RACER_FAIR 1.0f
#define RACER_PULL 0.08f /* faster when they are behind */
#endif
#ifndef RACER_PAY
#define RACER_PAY 3.0f /* 1.9 as before was too much for drivers who use it well */
#endif
static const struct {
    const char *name, *about;
    float fair;             /* how fast the others are, 1: as the player */
    float pay;              /* they get a coin every so many seconds, 0: only what they find */
    float mean;             /* how often they attack */
    int shell, light;       /* coins */
    int oil;                /* spills on the road */
    float gap;              /* seconds from one disturbance to the next, 0: none */
    int kinds;              /* how many of EV_ */
    bool block;             /* they get in the way of who wants to pass */
    bool pro;               /* they drive the racing line, work together, and a hit takes all coins */
} lev[LEVELS] = {
    { "QRP", "QRP: take it easy", 0.80f, 0, 0.3f, 2, 1, 0, 0, 0, false, false },
    { "QSO", "QSO: the normal race", 0.86f, 0, 1, 2, 1, 0, 0, 0, false, false },
    { "CONTEST", "CONTEST: oil, QRM, QSB", 0.91f, 4.5f, 3, 3, 2, 5, 13, 3, true, false },
    { "PILE-UP", "PILE-UP: good luck, OM", RACER_FAIR, RACER_PAY, 6, 3, 2, 9, 7, 4, true, RACER_PRO },
};
static int level = 1;

/* what comes over the band: noise in the picture, fading, an ionosonde, the
 * Woodpecker */
enum { EV_QRM, EV_QSB, EV_SONDE, EV_PECKER };
static int ev;
static float ev_t, ev_len, ev_next; /* left of it, all of it, until the next one */

#define SPILLS 10
#define OILS (SPILLS + 8) /* and those that somebody dropped */
#define OIL_COINS 2
static struct {
    float x, y, move; /* seconds until it is somewhere else, or gone */
} oil[OILS];

struct kart {
    int d; /* the driver */
    bool ai;
    float x, y, a, va, v, steer;
    int at, lap; /* the nearest point of the track, laps done, -1 before the line */
    int coins;
    float turbo, puff, dizzy, lost, lane;
    float z, vz, wet, pad;  /* in the air, in the water, on a boost */
    float pay, safe;        /* ammunition of the others, after a hit */
    float slide, way; /* on oil, and to which side it turns */
    float tow;        /* in the slipstream, seconds */
    float spin, blind, light; /* hit by a shell, blinded, the own flashlight is on */
    double lap_t, best, end; /* end: the time of its race, 0 not there yet */
};
static struct kart k[3]; /* 0: the player */

#define COINS 60
static struct {
    float x, y, gone;
} coin[COINS];
static int coins;

#define PUFFS 96
static struct {
    float x, y, age, life, size;
    int by; /* the kart whose cloud it is, -1: only dust */
} puff[PUFFS];
static int puff_at;

/* Andy's ideas: a QRM shell flies along the road and takes the next
 * one in front, the flashlight of a Baofeng blinds who is close ahead */
#define SHELLS 6
static struct {
    float x, y, a, life, age;
    int by, at;
} shell[SHELLS];


static enum { R_TITLE, R_CHOICE, R_TRACK, R_COUNT, R_RACE, R_PAUSE, R_END } st;
static int me; /* the driver of the player */
static bool start_wanted; /* ENT was pressed, the track is not ready yet */
static bool demo; /* nobody plays: the title was left alone */
static double demo_at;
static int was_me, was_level; /* what the player had chosen, during the demo */
static double clk, race_t;
static float cam, shake;
static struct {
    double lap, race;
} rec[TRACKS][LEVELS];
static bool new_lap, new_race;
static char say[28];
static double say_to;

static void tell(const char *s, double t)
{
    snprintf(say, sizeof(say), "%s", s);
    say_to = clk + t;
}

static void need(int n)
{
    char t[16];

    snprintf(t, sizeof(t), n == 1 ? "%d COIN" : "%d COINS", n);
    tell(t, 0.6);
}

static void best_load(void)
{
    FILE *f = fopen(RACER_BEST, "r");
    char l[80];
    int n, a, b, c;
    double x, y;

    memset(rec, 0, sizeof(rec));
    if (!f)
        return;
    while (fgets(l, sizeof(l), f)) {
        if (sscanf(l, "course %d level %d lap %lf race %lf", &c, &n, &x, &y) == 4 && c >= 0 && c < TRACKS && n >= 0 && n < LEVELS) {
            rec[c][n].lap = x;
            rec[c][n].race = y;
        } else if (sscanf(l, "track 0 level %d lap %lf race %lf", &n, &x, &y) == 3 && n >= 0 && n < LEVELS) { /* the others were different ones then */
            rec[0][n].lap = x;
            rec[0][n].race = y;
        } else if (sscanf(l, "level %d lap %lf race %lf", &n, &x, &y) == 3 && n >= 0 && n < LEVELS) { /* from before there were tracks */
            rec[0][n].lap = x;
            rec[0][n].race = y;
        } else if ((a = b = c = 0, sscanf(l, "last %d %d %d", &a, &b, &c)) >= 2 && a >= 0 && a < LEVELS && b >= 0 && b < 3 && c >= 0 && c < TRACKS) {
            level = a;
            me = b;
            track = c;
        } else if (sscanf(l, "lap %lf", &x) == 1) { /* from before there were levels */
            rec[0][1].lap = x;
        } else if (sscanf(l, "race %lf", &x) == 1) {
            rec[0][1].race = x;
        }
    }
    fclose(f);
}

static void best_save(void)
{
    FILE *f = fopen(RACER_BEST ".tmp", "w");
    bool ok = f != NULL;

    if (!f)
        return;
    for (int t = 0; t < TRACKS; t++)
        for (int n = 0; n < LEVELS; n++)
            if (rec[t][n].lap > 0)
                ok &= fprintf(f, "course %d level %d lap %.2f race %.2f\n", t, n, rec[t][n].lap, rec[t][n].race) > 0;
    ok &= fprintf(f, "last %d %d %d\n", level, me, track) > 0;
    if (fclose(f) == 0 && ok)
        rename(RACER_BEST ".tmp", RACER_BEST);
}

static void things_make(void)
{
    things = 0;
    seed = 4711;
    for (int i = 0; i < 60000 && things < 235; i++) {
        const float x = 12 + frand() * (MAP - 24), y = 12 + frand() * (MAP - 24), r = off_road(x, y);
        if (trk[theme].ground == G_SKY && things >= 70)
            break;
        const int kind = things % 13 == 5 && trk[theme].ground < G_MOON ? S_MAST : things % 19 == 3 ? trk[theme].house : things % 19 == 12 ? trk[theme].house2 : frand() < 0.64f ? trk[theme].tall : trk[theme].low;
        const bool wide = kind == trk[theme].house || kind == trk[theme].house2;
        const bool sea = trk[theme].water == W_SEA; /* narrow land: closer together */
        const bool town = trk[theme].ground == G_CITY;
        if (town && (kind == S_LAMP ? r < 49 || r > 53 : r < 84 || r > 200))
            continue;
        if ((!town && r < (sea ? (wide ? 74 : 58) : wide ? 92 : 70)) || (wide && r > 190) || lake(x, y) < (sea ? (wide ? 12 : 5) : wide ? 34 : 14))
            continue;
        bool near_ = false;
        for (int j = 0; j < things; j++)
            near_ |= hypotf(x - thing[j].x, y - thing[j].y) < (wide || thing[j].s == trk[theme].house ? (town ? 70 : 50) : sea ? 21 : town ? (kind == S_LAMP || thing[j].s == S_LAMP ? 40 : 56) : 32);
        if (near_)
            continue;
        thing[things].x = x;
        thing[things].y = y;
        thing[things++].s = kind;
    }
    /* arrow boards outside of the sharp corners */
    for (int i = 0, last = -100; i < tn && things < THINGS; i++)
        if (fabsf(tr[i].c) > 0.042f && i - last > 11 && tr[i].t == T_ROAD && trk[theme].ground != G_SKY && !tr[i].cross) {
            const float o = (tr[i].c > 0 ? -1 : 1) * (tr[i].w + 20); /* to the right of the direction is +90 degrees */
            thing[things].x = tr[i].x + cosf(tr[i].a + PI / 2) * o;
            thing[things].y = tr[i].y + sinf(tr[i].a + PI / 2) * o;
            thing[things++].s = tr[i].c > 0 ? S_POST_R : S_POST;
            if (things < THINGS && fabsf(tr[i].c) > 0.048f) { /* with a stack of tyres */
                thing[things].x = tr[ti(i + 5)].x + cosf(tr[ti(i + 5)].a + PI / 2) * o * 0.95f;
                thing[things].y = tr[ti(i + 5)].y + sinf(tr[ti(i + 5)].a + PI / 2) * o * 0.95f;
                thing[things++].s = S_TYRES;
            }
            last = i;
        }
    for (int i = 0; i < tn && things < THINGS; i += 9) /* on the lake penguins show the way */
        if (tr[i].t == T_ICE && trk[theme].water == W_ICE) {
            const float o = (i & 1 ? 1 : -1) * (tr[i].w + 10);
            thing[things].x = tr[i].x + cosf(tr[i].a + PI / 2) * o;
            thing[things].y = tr[i].y + sinf(tr[i].a + PI / 2) * o;
            thing[things++].s = S_PENGUIN;
        }
    coins = 0;
    const int groups = tn / 82;
    for (int g = 0; g < groups; g++) {
        const int i = ti((int)((g + 0.55f) * tn / groups));
        for (int j = 0; j < 3 && coins < COINS; j++) {
            /* rows across and lines along the road in turn */
            const float o = (g & 1 ? (g & 2 ? 20 : -20) : (j - 1) * 22.0f) * fminf(1.2f, tr[i].w / 40);
            const int q = ti(i + (g & 1 ? j * 7 : 0));
            coin[coins].x = tr[q].x + cosf(tr[q].a + PI / 2) * o;
            coin[coins].y = tr[q].y + sinf(tr[q].a + PI / 2) * o;
            coin[coins++].gone = 0;
        }
    }
}

/* a spill somewhere on the road, not at the start and not under a kart */
static void oil_put(int j)
{
    for (int n = 0; n < 40; n++) {
        const int i = 45 + (int)(frand() * (tn - 90));
        if (tr[i].t != T_ROAD)
            continue;
        const float o = (frand() - 0.5f) * 1.4f * tr[i].w;
        const float x = tr[i].x + cosf(tr[i].a + PI / 2) * o, y = tr[i].y + sinf(tr[i].a + PI / 2) * o;
        bool ok = true;
        for (int q = 0; q < 3; q++)
            ok &= hypotf(k[q].x - x, k[q].y - y) > 260;
        if (!ok)
            continue;
        oil[j].x = x;
        oil[j].y = y;
        break;
    }
    oil[j].move = 14 + 16 * frand();
}

/* lev[level].oil of them belong to the road, the others were dropped */
static bool oil_on(int j)
{
    if (j < SPILLS) /* none where the road has no edge: there is no way to save it */
        return j < lev[level].oil && trk[theme].water != W_VOID;
    return oil[j].move > 0;
}

static void race_begin(void)
{
    static const int back[3] = { 24, 8, 14 }, side[3] = { 0, -50, 50 }; /* % of half the width */

    memset(k, 0, sizeof(k));
    k[0].slide = k[1].slide = k[2].slide = -1;
    memset(puff, 0, sizeof(puff));
    memset(shell, 0, sizeof(shell));
    for (int i = 0; i < 3; i++) {
        struct kart *q = &k[i];
        q->d = (me + i) % 3;
        q->ai = i > 0 || demo;
        q->at = ti(-back[i]);
        q->a = q->va = tr[q->at].a;
        q->x = tr[q->at].x + cosf(q->a + PI / 2) * side[i] * tr[q->at].w / 100;
        q->y = tr[q->at].y + sinf(q->a + PI / 2) * side[i] * tr[q->at].w / 100;
        q->lap = -1;
        q->lane = i == 1 ? -14 : 12;
    }
    for (int i = 0; i < coins; i++)
        coin[i].gone = 0;
    seed ^= (uint32_t)(clk * 1000) * 2654435761u; /* another race each time */
    seed |= 1;
    memset(oil, 0, sizeof(oil));
    for (int i = 0; i < lev[level].oil; i++)
        oil_put(i);
    ev_t = 0;
    ev_next = lev[level].gap * (0.8f + 0.5f * frand());
    cam = k[0].a;
    new_lap = new_race = false;
    race_t = -3.4;
    say_to = 0;
    st = R_COUNT;
}

static float progress(const struct kart *q)
{
    return q->lap * (float)tn + q->at;
}

static int place(int i)
{
    int p = 1;

    for (int j = 0; j < 3; j++) {
        if (j == i)
            continue;
        if (k[i].end > 0 || k[j].end > 0)
            p += k[j].end > 0 && (k[i].end <= 0 || k[j].end < k[i].end);
        else
            p += progress(&k[j]) > progress(&k[i]);
    }
    return p;
}

static void smoke(float x, float y, float size, float life, int by)
{
    puff[puff_at].x = x + (frand() - 0.5f) * 6;
    puff[puff_at].y = y + (frand() - 0.5f) * 6;
    puff[puff_at].age = 0;
    puff[puff_at].life = life;
    puff[puff_at].size = size;
    puff[puff_at].by = by;
    puff_at = (puff_at + 1) % PUFFS;
}

static bool shoot(int i)
{
    struct kart *q = &k[i];

    if (q->coins < lev[level].shell || q->spin > 0)
        return false;
    for (int j = 0; j < SHELLS; j++)
        if (shell[j].life <= 0) {
            shell[j].x = q->x + cosf(q->a) * 18;
            shell[j].y = q->y + sinf(q->a) * 18;
            shell[j].a = q->a;
            shell[j].by = i;
            shell[j].at = q->at;
            shell[j].life = 4;
            shell[j].age = 0;
            q->coins -= lev[level].shell;
            atomic_fetch_add(&rs.shot, 1);
            return true;
        }
    return false;
}

/* the next kart in front of i within dist and an angle, -1: none */
static int in_front(int i, float dist, float angle)
{
    int n = -1;

    for (int j = 0; j < 3; j++) {
        const float d = hypotf(k[j].x - k[i].x, k[j].y - k[i].y);
        if (j == i || d > dist || fabsf(wrap(atan2f(k[j].y - k[i].y, k[j].x - k[i].x) - k[i].a)) > angle)
            continue;
        dist = d;
        n = j;
    }
    return n;
}

static bool flash(int i)
{
    struct kart *q = &k[i];

    if (q->coins < lev[level].light || q->light > 0 || q->spin > 0)
        return false;
    q->coins -= lev[level].light;
    q->light = 0.45f;
    atomic_fetch_add(&rs.click, 1);
    for (int j = 0; j < 3; j++)
        if (j != i && hypotf(k[j].x - q->x, k[j].y - q->y) < 150 &&
            fabsf(wrap(atan2f(k[j].y - q->y, k[j].x - q->x) - q->a)) < 0.42f) {
            k[j].blind = j ? 1.7f : 1.4f;
            if (!j)
                tell("BAOFENG!", 1.2);
            else if (!i)
                tell("BLINDED!", 0.8);
        }
    return true;
}

/* an oil spill behind the kart */
static bool drop(int i)
{
    struct kart *q = &k[i];

    if (q->coins < OIL_COINS || q->spin > 0 || q->z > 0)
        return false;
    for (int j = SPILLS; j < OILS; j++)
        if (oil[j].move <= 0) {
            oil[j].x = q->x - cosf(q->a) * 27;
            oil[j].y = q->y - sinf(q->a) * 27;
            oil[j].move = 14;
            q->coins -= OIL_COINS;
            if (!i || hypotf(k[0].x - q->x, k[0].y - q->y) < 300)
                atomic_fetch_add(&rs.drop, 1);
            return true;
        }
    return false;
}

/* somebody in front to shoot at. On the hard levels mostly the player */
static bool target(int i, float dist, float angle)
{
    const int n = in_front(i, dist, angle);

    if (lev[level].pro && i)
        return n == 0; /* they do not shoot at each other */
    return n == 0 || (n > 0 && (!i || !lev[level].pay || frand() < 0.25f));
}

static void shells_step(float dt)
{
    for (int j = 0; j < SHELLS; j++) {
        if (shell[j].life <= 0)
            continue;
        shell[j].life -= dt;
        shell[j].age += dt;
        float bd = 1e9f;
        int at = shell[j].at;
        for (int o = -4; o <= 14; o++) {
            const int t = ti(shell[j].at + o);
            const float d = hypotf(shell[j].x - tr[t].x, shell[j].y - tr[t].y);
            if (d < bd) {
                bd = d;
                at = t;
            }
        }
        shell[j].at = at;
        float gx = tr[ti(at + 14)].x, gy = tr[ti(at + 14)].y, near_ = 105;
        for (int i = 0; i < 3; i++) {
            const float d = hypotf(k[i].x - shell[j].x, k[i].y - shell[j].y);
            if ((i == shell[j].by && shell[j].age < 1.2f) || (lev[level].pro && i && shell[j].by && !demo))
                continue;
            if (d < near_ && fabsf(wrap(atan2f(k[i].y - shell[j].y, k[i].x - shell[j].x) - shell[j].a)) < 1.2f) {
                near_ = d;
                gx = k[i].x;
                gy = k[i].y;
            }
            if (d < 13 && k[i].z < 12) {
                shell[j].life = 0;
                if (k[i].safe > 0)
                    break;
                k[i].safe = 2.6f;
                k[i].spin = 1.0f;
                k[i].turbo = 0;
                k[i].v *= 0.5f;
                for (int n = 0; n < 5; n++)
                    smoke(k[i].x, k[i].y, 9, 0.6f, -1);
                const int lost = lev[level].pro ? k[i].coins : 0; /* for who has hit */
                k[i].coins -= lost;
                k[shell[j].by].coins = k[shell[j].by].coins + lost > 4 ? 4 : k[shell[j].by].coins + lost;
                if (!i || !shell[j].by) {
                    char t[16];
                    atomic_fetch_add(&rs.hit, 1);
                    snprintf(t, sizeof(t), i ? "HIT! +%d" : "QRM! -%d", lost);
                    tell(lost ? t : i ? "HIT! QRM" : "QRM!", 1.0);
                }
            }
        }
        const float e = wrap(atan2f(gy - shell[j].y, gx - shell[j].x) - shell[j].a);
        shell[j].a += fmaxf(-6 * dt, fminf(6 * dt, e));
        shell[j].x += cosf(shell[j].a) * 290 * dt;
        shell[j].y += sinf(shell[j].a) * 290 * dt;
    }
}

/* oil on the racing line: x, y is where the kart wants to go, 'ahead' points
 * from here. A point beside the oil instead, counted along the road, so it works
 * in a bend as well */
static void around_oil(const struct kart *q, int ahead, float *x, float *y)
{
    int first = ahead + 16;

    for (int j = 0; j < OILS; j++) {
        if (!oil_on(j) || hypotf(oil[j].x - q->x, oil[j].y - q->y) > 4.5f * (ahead + 16))
            continue;
        int m = 0;
        float d = 1e9f;
        for (int n = 0; n <= ahead + 16; n++) {
            const float e = hypotf(oil[j].x - tr[ti(q->at + n)].x, oil[j].y - tr[ti(q->at + n)].y);
            if (e < d) {
                d = e;
                m = n;
            }
        }
        if (m < 2 || m >= first)
            continue;
        const int t = ti(q->at + m), a = ti(q->at + (m > ahead ? ahead : m)); /* steer for it early */
        const float at = (oil[j].y - tr[t].y) * cosf(tr[t].a) - (oil[j].x - tr[t].x) * sinf(tr[t].a);
        if (fabsf(at - tr[t].o) > 24)
            continue;
        float to = at + (tr[t].o > at ? 26 : -26); /* the side of the racing line, if there is road */
        if (fabsf(to) > tr[t].w - 8)
            to = at + (tr[t].o > at ? -26 : 26);
        to = fmaxf(-tr[a].w + 8, fminf(tr[a].w - 8, to));
        *x = tr[a].x - sinf(tr[a].a) * to;
        *y = tr[a].y + cosf(tr[a].a) * to;
        first = m;
    }
}

/* somebody is close in front and goes the same way */
static bool in_tow(int i)
{
    for (int j = 0; j < 3; j++) {
        const float dx = k[j].x - k[i].x, dy = k[j].y - k[i].y, f = dx * cosf(k[i].va) + dy * sinf(k[i].va);
        if (j != i && f > 18 && f < 95 && fabsf(dy * cosf(k[i].va) - dx * sinf(k[i].va)) < 15 && fabsf(wrap(k[j].va - k[i].va)) < 0.35f)
            return true;
    }
    return false;
}

static void kart_step(int i, const struct racer_held *h, float dt)
{
    struct kart *q = &k[i];
    float steer = 0, fac = 1;
    bool brake = false, fire = false;
    const bool pro = lev[level].pro && i;

    /* where on the track */
    float bd = 1e9f;
    int ba = q->at;
    for (int j = -10; j <= 10; j++) {
        const int t = ti(q->at + j);
        const float d = hypotf(q->x - tr[t].x, q->y - tr[t].y);
        if (d < bd) {
            bd = d;
            ba = t;
        }
    }
    const int step = wrap((ba - q->at) * 2 * PI / tn) > 0 ? 1 : -1;
    if (step > 0 && ba < q->at) {
        q->lap++;
        if (q->lap > 0) {
            const double lt = race_t - q->lap_t;
            if (q->best <= 0 || lt < q->best)
                q->best = lt;
        }
        q->lap_t = q->lap ? race_t : 0;
        if (q->lap == LAPS && q->end <= 0)
            q->end = race_t;
        if (!i && q->lap > 0 && q->lap < LAPS)
            tell(q->lap == LAPS - 1 ? "LAST LAP" : "LAP 2", 1.4);
    } else if (step < 0 && ba > q->at && ba - q->at > tn / 2) {
        q->lap--;
    }
    q->at = ba;

    /* who steers: the player, until the end of the race */
    if (!q->ai && q->end <= 0) {
        steer = (float)h->right - (float)h->left;
        brake = h->brake;
        fire = h->fire;
    } else {
        const int ahead = 9 + (int)(q->v * 0.085f);
        const int t = ti(q->at + ahead);
        const float room = tr[t].t == T_WOOD || tr[t].t == T_GAP ? 0.15f : fminf(1.3f, tr[t].w / 40);
        float lane = (q->lane + 8 * sinf(q->at * 0.02f + i * 2)) * room * (trk[theme].water == W_VOID ? 0.7f : 1);
        bool way_in = false;
        if (lev[level].block && i) { /* in front of the player: in the way */
            const float dx = k[0].x - q->x, dy = k[0].y - q->y, d = hypotf(dx, dy);
            if (d < 120 && cosf(q->a) * dx + sinf(q->a) * dy < 0) {
                const int p = k[0].at;
                lane = (k[0].y - tr[p].y) * cosf(tr[p].a) - (k[0].x - tr[p].x) * sinf(tr[p].a);
                const float most = tr[p].w - (trk[theme].water == W_VOID ? 18 : 12);
                lane = fmaxf(-most, fminf(most, lane));
                way_in = true;
            }
        }
        if (pro && !way_in)
            lane = tr[t].o + fmaxf(-tr[t].w - tr[t].o + 12, fminf(tr[t].w - tr[t].o - 12, 0.2f * q->lane));
        float gx = tr[t].x + cosf(tr[t].a + PI / 2) * lane, gy = tr[t].y + sinf(tr[t].a + PI / 2) * lane;
        if (pro)
            around_oil(q, ahead, &gx, &gy);
        const float e = wrap(atan2f(gy - q->y, gx - q->x) - q->va);
        steer = e * 4 > 1 ? 1 : e * 4 < -1 ? -1 : e * 4;
        brake = fabsf(e) > 0.45f && q->v > 95;
        /* what the sharpest corner ahead allows */
        for (int j = 2; j < 4 + (int)(q->v * 0.16f); j += 2) {
            const float c = fabsf(pro && !way_in ? tr[ti(q->at + j)].lc : tr[ti(q->at + j)].c);
            const float can = c > 0.02f ? 4 / c * drv[q->d].turn * (0.80f + 0.35f * trk[theme].grip) * 0.98f : 1e3f;
            brake |= q->v > can + j * 3.2f;
        }
        fire = q->coins == 4 && fabsf(tr[ti(q->at + 12)].c) < 0.012f && fabsf(tr[ti(q->at + 30)].c) < 0.02f;
        if (pro) {
            fire = q->coins == 4;
            for (int j = 4; j < 46; j += 3)
                fire &= fabsf(tr[ti(q->at + j)].lc) < 0.022f;
        }
        /* not faster than fair: a little help for who is behind */
        const float gap = (progress(&k[0]) - progress(q)) / tn;
        if (i)
            fac = lev[level].fair + (pro ? fmaxf(0, fminf(RACER_PULL, gap * 0.8f)) : fmaxf(-0.045f, fminf(0.04f, gap * 0.35f)));
    }

    /* the others, and the demo, use them when somebody is in front or behind */
    if (q->ai && q->end <= 0 && race_t > 3) {
        const float p = lev[level].mean * dt;
        if (i && lev[level].pay > 0 && (q->pay += dt) > lev[level].pay) {
            q->pay = 0;
            q->coins += q->coins < 4;
        }
        float shells = 0.55f, lights = lev[level].pay > 0 ? 0.10f : 0.30f, spill = 0.16f;
        if (pro) {
            /* the other one is in front of the player: he is between the two */
            const struct kart *o = &k[3 - i];
            const float lead = (progress(o) - progress(&k[0])) * 4;
            shells = lead > 0 && lead < 350 ? 0.7f : 0.25f;
            /* the light just before a corner */
            lights = 0;
            for (int j = 10; j < 28; j += 3)
                lights = fabsf(tr[ti(k[0].at + j)].c) > 0.035f ? 0.5f : lights;
            spill = 0.4f;
        }
        if (q->coins >= lev[level].shell && frand() < shells * p && target(i, 340, 0.8f)) {
            shoot(i);
        } else if (q->coins >= lev[level].light && frand() < lights * p && target(i, 120, 0.35f)) {
            flash(i);
        } else if (q->coins >= OIL_COINS && frand() < spill * p) {
            for (int j = 0; j < 3; j++) {
                const float dx = k[j].x - q->x, dy = k[j].y - q->y, d = hypotf(dx, dy);
                if (j != i && (!pro || !j) && d > 45 && d < 190 && cosf(q->a) * dx + sinf(q->a) * dy < -0.85f * d) {
                    drop(i);
                    break;
                }
            }
        }
        if (fire && lev[level].pay > 0 && i && in_front(i, 340, 0.8f) >= 0)
            fire = false; /* a shell for this one instead */
    }
    q->safe -= dt;
    q->light -= dt;
    if (q->blind > 0) { /* the player only sees white */
        q->blind -= dt;
        if (q->ai) {
            steer = steer * 0.3f + 0.8f * sinf(q->blind * 7);
            brake = q->v > 85;
        }
    }
    for (int j = 0; j < OILS; j++)
        if (oil_on(j) && q->z <= 0 && q->slide <= -0.6f && q->v > 40 && hypotf(q->x - oil[j].x, q->y - oil[j].y) < 13) {
            q->slide = 0.8f;
            q->way = q->steer > 0.1f ? 1 : q->steer < -0.1f ? -1 : frand() < 0.5f ? 1 : -1;
            if (!i)
                tell("OIL!", 0.8);
        }
    q->slide = fmaxf(-1, q->slide - dt);
    if (q->spin > 0) {
        q->spin -= dt;
        steer = 0;
        fire = brake = false;
        fac *= 0.35f;
    }

    const int mx = (int)q->x, my = (int)q->y;
    const int s = mx < 0 || my < 0 || mx >= MAP || my >= MAP ? (trk[theme].water == W_SEA ? SF_WATER : trk[theme].water == W_VOID ? SF_VOID : SF_GRASS) : surf[my * MAP + mx];
    const bool air = q->z > 0;
    if (air) {
        steer *= 0.35f;
    } else if (s == SF_GRASS && q->turbo <= 0)
        fac *= drv[q->d].grass;
    else if (s == SF_WATER)
        fac *= trk[theme].water == W_ICE ? 0.85f : 0.26f;
    if (q->dizzy > 0)
        fac *= 0.75f;
    if (fire && q->coins == 4 && q->turbo <= 0) {
        q->coins = 0;
        q->turbo = 1.7f;
        if (!i)
            tell("FART!", 0.7);
        if (!i)
            atomic_fetch_add(&rs.fart, 1);
    }
    float vm = drv[q->d].vmax * fac;
    if (!air && tr[q->at].pad && bd < 20) {
        if (q->pad <= 0 && !i)
            atomic_fetch_add(&rs.pad, 1);
        q->pad = 0.75f;
    }
    q->pad -= dt;
    q->tow = lev[level].pro && !air && q->spin <= 0 && in_tow(i) ? fminf(1, q->tow + dt) : fmaxf(0, q->tow - 2 * dt);
    vm *= 1 + 0.07f * q->tow;
    if (q->turbo > 0)
        vm *= 1.42f;
    else if (q->pad > 0)
        vm *= 1.34f;
    if (brake)
        q->v -= 190 * dt;
    else if (q->v < vm)
        q->v += (vm - q->v) * (q->turbo > 0 || q->pad > 0 ? 4.0f : 0.95f * drv[q->d].acc) * dt + 12 * dt;
    else
        q->v += (vm - q->v) * 3.2f * dt;
    if (q->v < 0)
        q->v = 0;
    q->steer += (steer - q->steer) * fminf(1, dt * 8);
    q->a += q->steer * drv[q->d].turn * fminf(1, q->v / 55) * (q->turbo > 0 ? 0.85f : 1) * dt;
    if (q->slide > 0) /* the nose turns away, the kart goes on as it was */
        q->a += q->way * 2.1f * q->slide * dt;
    const float slip = wrap(q->a - q->va);
    const float hold = s == SF_ICE || (s == SF_WATER && trk[theme].water == W_ICE) ? 0.28f : trk[theme].grip;
    q->va += slip * fminf(1, dt * (air ? 0.4f : q->slide > 0 ? 0.9f : 6.5f * hold));
    q->v *= 1 - slip * slip * 0.45f * dt;
    q->x += cosf(q->va) * q->v * dt;
    q->y += sinf(q->va) * q->v * dt;
    if (q->x < 6 || q->y < 6 || q->x > MAP - 6 || q->y > MAP - 6) {
        q->x = fmaxf(6, fminf(MAP - 6, q->x));
        q->y = fmaxf(6, fminf(MAP - 6, q->y));
        q->v *= 1 - 3 * dt;
    }

    /* the ramp in front of a gap, and the way down again */
    for (int j = 0; j < ramps; j++)
        if (!air && ti(ramp[j] - q->at) <= 2 && q->v > 45 && bd < tr[q->at].w + 4) {
            q->vz = trk[theme].jump;
            q->z = 0.1f;
            if (!i)
                atomic_fetch_add(&rs.jump, 1);
        }
    if (q->z > 0) {
        q->vz -= trk[theme].pull * dt;
        q->z += q->vz * dt;
        if (q->z <= 0) {
            q->z = 0;
            if (!i && (s == SF_WATER || s == SF_GRASS || s == SF_ROAD || s == SF_WOOD))
                atomic_fetch_add(&rs.bump, 1);
        }
    }
    /* into the sea: somebody fishes it out, behind the gap */
    q->wet = q->z <= 0 && (s == SF_VOID || (s == SF_WATER && trk[theme].water == W_SEA)) ? q->wet + dt : 0;
    const bool splash = q->wet > (s == SF_VOID ? 0.32f : tr[q->at].t == T_ROAD ? 0.9f : 0.3f);

    /* what stands there, and the other karts */
    for (int j = 0; j < things; j++) {
        const float dx = q->x - thing[j].x, dy = q->y - thing[j].y, r = stand[stand_of(thing[j].s)].r;
        const float d2 = dx * dx + dy * dy;
        if (d2 < r * r && thing[j].s != S_POST && thing[j].s != S_POST_R) {
            const float d = sqrtf(d2) + 0.01f;
            q->x = thing[j].x + dx / d * r;
            q->y = thing[j].y + dy / d * r;
            if (q->v > 50 && !i) {
                shake = 0.3f;
                atomic_fetch_add(&rs.bump, 1);
            }
            q->v *= 0.45f;
        }
    }
    for (int j = i + 1; j < 3; j++) {
        const float dx = k[j].x - q->x, dy = k[j].y - q->y, d = hypotf(dx, dy) + 0.01f;
        if (d < 17 && fabsf(k[j].z - q->z) < 10) {
            const float p = (17 - d) / 2;
            q->x -= dx / d * p;
            q->y -= dy / d * p;
            k[j].x += dx / d * p;
            k[j].y += dy / d * p;
        }
    }

    /* far away from the road, or stuck beside it, for a while: back onto it */
    q->lost = bd > tr[q->at].w + 65 || (bd > tr[q->at].w + EDGE && q->v < 36 && q->spin <= 0 && st == R_RACE && !brake) ? q->lost + dt : 0;
    if (q->lost > 1.2f || splash) {
        while (tr[q->at].t == T_GAP)
            q->at = ti(q->at + 1);
        q->x = tr[q->at].x;
        q->y = tr[q->at].y;
        q->a = q->va = tr[q->at].a;
        q->v = q->lost = q->turbo = q->wet = 0;
        if (splash)
            q->at = ti(q->at + 3);
        if (!i) {
            cam = q->a;
            tell(!splash ? "QSY!" : trk[theme].water == W_SEA ? "SPLASH!" : trk[theme].water == W_VOID ? "QRT!" : "CRATER!", 1);
        }
    }

    for (int j = 0; j < coins; j++)
        if (coin[j].gone <= 0 && hypotf(q->x - coin[j].x, q->y - coin[j].y) < 14) {
            coin[j].gone = q->ai ? 2.5f : 5; /* the others leave some for the player */
            if (q->coins == 4 && !i)
                atomic_fetch_add(&rs.more, 1); /* taken, but there is no room for it */
            if (q->coins < 4 && (!q->ai || !i || frand() < 0.35f)) {
                q->coins++;
                if (!i)
                    atomic_fetch_add(q->coins == 4 ? &rs.full : &rs.coin, 1);
            }
        }

    /* clouds: behind the turbo, and dust in corners and on grass */
    q->puff -= dt;
    const float bx = q->x - cosf(q->a) * 14, by = q->y - sinf(q->a) * 14;
    if (q->turbo > 0) {
        q->turbo -= dt;
        if (q->puff <= 0) {
            smoke(bx, by, 15, 2.4f, i);
            q->puff = 0.055f;
        }
    } else if (q->puff <= 0 && !air && ((fabsf(slip) > 0.20f && q->v > 90) || (s == SF_GRASS && q->v > 40))) {
        smoke(bx, by, 4, 0.5f, -1);
        q->puff = 0.09f;
    }
    q->dizzy -= dt;
    for (int j = 0; j < PUFFS; j++)
        if (puff[j].age < puff[j].life && puff[j].by >= 0 && (puff[j].by != i || puff[j].age > 1.4f) && q->turbo <= 0 &&
            hypotf(q->x - puff[j].x, q->y - puff[j].y) < 15) {
            if (q->dizzy <= 0 && !i)
                tell("PHEW!", 0.9);
            q->dizzy = 0.35f;
        }
}

static void step(const struct racer_held *h, float dt)
{
    const double was = race_t;

    race_t += dt;
    if (st == R_COUNT && race_t > -3.05 && race_t < 0 && floor(was) != floor(race_t))
        atomic_fetch_add(&rs.beep, 1);
    if (st == R_COUNT && race_t >= 0) {
        atomic_fetch_add(&rs.go, 1);
        st = R_RACE;
        race_t = 0;
        tell("GO!", 0.9);
    }
    if (st == R_RACE || st == R_END)
        for (int i = 0; i < 3; i++)
            kart_step(i, h, dt);
    if (st == R_RACE || st == R_END)
        shells_step(dt);
    for (int j = 0; j < PUFFS; j++)
        puff[j].age += dt;
    for (int j = 0; j < coins; j++)
        coin[j].gone -= dt;
    shake -= dt;
    for (int j = SPILLS; j < OILS; j++)
        oil[j].move -= dt;
    for (int j = 0; j < lev[level].oil; j++)
        if ((oil[j].move -= dt) < 0 && hypotf(k[0].x - oil[j].x, k[0].y - oil[j].y) > 260)
            oil_put(j);
    if (st == R_RACE && lev[level].gap > 0) {
        ev_t -= dt;
        if (ev_t <= 0 && (ev_next -= dt) <= 0) {
            ev = (int)(frand() * lev[level].kinds);
            ev_t = ev_len = ev == EV_QSB ? 5 : 3;
            ev_next = lev[level].gap * (0.7f + 0.6f * frand());
            tell(ev == EV_QRM ? "QRM" : ev == EV_QSB ? "QSB" : ev == EV_SONDE ? "A wild IONOSONDE appeared!" : "WOODPECKER", ev == EV_SONDE ? 1.6 : 0.9);
        }
    } else {
        ev_t = 0;
    }
    cam += wrap(k[0].va * 0.45f + (k[0].va + wrap(k[0].a - k[0].va)) * 0.55f - cam) * fminf(1, dt * 7);
    if (st == R_RACE && k[0].end > 0) {
        st = R_END;
        demo_at = clk + 6;
        atomic_fetch_add(place(0) == 1 ? &rs.win : &rs.lose, 1);
        if (demo)
            return; /* no records */
        new_lap = rec[theme][level].lap <= 0 || k[0].best < rec[theme][level].lap;
        new_race = rec[theme][level].race <= 0 || k[0].end < rec[theme][level].race;
        if (new_lap)
            rec[theme][level].lap = k[0].best;
        if (new_race)
            rec[theme][level].race = k[0].end;
        if (new_lap || new_race)
            best_save();
    }
}

/* ---- the picture ----------------------------------------------------------------------- */

static void cloud(float x, float y, float r, float f, rgb c)
{
    if (r < 1 || f <= 0)
        return;
    for (int j = (int)(y - r); j <= (int)(y + r); j++)
        for (int i = (int)(x - r); i <= (int)(x + r); i++) {
            if (i < 0 || j < 0 || i >= W || j >= H)
                continue;
            const float dx = (i - x) / r, dy = (j - y) / r, d = dx * dx + dy * dy;
            if (d < 1)
                fb[j * W + i] = mix(fb[j * W + i], mix(c, col(255, 255, 255), fmaxf(0, -dy * 0.5f - dx * 0.3f)), f * (1 - d * d));
        }
}

struct item {
    float z, x, y, s;
    int what, i;
};

static int far_first(const void *a, const void *b)
{
    const float p = ((const struct item *)a)->z, q = ((const struct item *)b)->z;

    return p < q ? 1 : p > q ? -1 : 0;
}

static void soft(float x, float y, float rx, float ry, float f)
{
    for (int j = (int)(y - ry); j <= (int)(y + ry); j++)
        for (int i = (int)(x - rx); i <= (int)(x + rx); i++) {
            const float dx = (i + 0.5f - x) / rx, dy = (j + 0.5f - y) / ry, d = dx * dx + dy * dy;
            if (i >= 0 && j >= 0 && i < W && j < H && d < 1)
                fb[j * W + i] = mix(fb[j * W + i], col(8, 12, 24), f * fminf(1, (1 - d) * 2));
        }
}

/* the banner over the start: its posts are ax and bx on the display, at the
 * distances az and bz. Nine samples a pixel */
static void arch(float ax, float az, float bx, float bz, int hor)
{
    static const char t[] = "73 FART RACER 73";
    const int tw = FU_FONT_W * (int)(sizeof(t) - 1);

    if (bx - ax < 3)
        return;
    for (int x = (int)ax < 0 ? 0 : (int)ax; x <= (int)bx && x < W; x++) {
        uint16_t sum[H][4] = { { 0 } };
        for (int q = 0; q < 9; q++) {
            const float X = x + (q % 3 + 0.5f) / 3, f = (X - ax) / (bx - ax);
            if (f < 0 || f > 1)
                continue;
            const float iz = (1 - f) / az + f / bz, s = f / bz / iz, k = FOC * iz; /* pixels a unit */
            const bool post = s < 0.022f || s > 0.978f;
            const float y0 = hor + (CAM_H - 62) * k, y1 = hor + (CAM_H - (post ? 0 : 46)) * k;
            for (int y = (int)y0 < 0 ? 0 : (int)y0; y <= (int)y1 && y < H; y++) {
                const float Y = y + (q / 3 + 0.5f) / 3, v = (Y - y0) / ((62 - 46) * k);
                if (Y < y0 || Y > y1)
                    continue;
                rgb c = col(255, 206, 40);
                if (v > 1 || post) {
                    c = fmodf(v * 2.5f, 1) < 0.5f ? col(226, 44, 44) : col(244, 244, 248);
                } else if (v < 0.10f || v > 0.90f) {
                    c = fmodf(s * 24 + (v > 0.5f ? 0.5f : 0), 1) < 0.5f ? col(24, 24, 32) : col(250, 250, 252);
                } else {
                    const int u = (int)((s - 0.05f) / 0.90f * tw), w = (int)((v - 0.12f) / 0.76f * FU_FONT_H);
                    if (u >= 0 && u < tw && w >= 0 && w < FU_FONT_H &&
                        (fu_font6x12[t[u / FU_FONT_W] - FU_FONT_FIRST][w] & (0x80 >> (u % FU_FONT_W))))
                        c = col(20, 40, 110);
                }
                sum[y][0] = (uint16_t)(sum[y][0] + c.r);
                sum[y][1] = (uint16_t)(sum[y][1] + c.g);
                sum[y][2] = (uint16_t)(sum[y][2] + c.b);
                sum[y][3]++;
            }
        }
        for (int y = 0; y < H; y++)
            if (sum[y][3]) {
                const int n = sum[y][3];
                const rgb c = { (uint8_t)(sum[y][0] / n), (uint8_t)(sum[y][1] / n), (uint8_t)(sum[y][2] / n), 255 };
                fb[y * W + x] = mix(fb[y * W + x], c, n / 9.0f);
            }
    }
}

/* the display has 5, 6 and 5 bits: a pattern instead of steps in the sky */
static void dither(void)
{
    static const uint8_t b[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };

    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            rgb *c = &fb[y * W + x];
            const int d = b[y & 3][x & 3];
            const int r = c->r + d / 2, g = c->g + d / 4, v = c->b + d / 2;
            *c = (rgb){ (uint8_t)(r > 255 ? 255 : r) & 0xf8, (uint8_t)(g > 255 ? 255 : g) & 0xfc, (uint8_t)(v > 255 ? 255 : v) & 0xf8, 255 };
        }
}

static void world_draw(void)
{
    glow = trk[theme].light;
    haze_ = trk[theme].haze;
    const float fx = cosf(cam), fy = sinf(cam), rx = -fy, ry = fx;
    const float jog = shake > 0 ? 2.5f * sinf(shake * 60) : 0;
    const float cx = k[0].x - fx * CAM_D, cy = k[0].y - fy * CAM_D;
    const int hor = HOR + (int)jog, turn = (int)(cam / (2 * PI) * PAN);

    for (int y = 0; y < hor; y++)
        for (int x = 0; x < W; x++) {
            int py = 2 * (y - hor + HOR), px = (((2 * (turn + x - W / 2)) % (2 * PAN)) + 2 * PAN) % (2 * PAN);
            py = py < 0 ? 0 : py;
            const rgb *a = &pano[py][px], *b = &pano[py + 1][px]; /* px is even, px + 1 is there */
            fb[y * W + x] = (rgb){ (uint8_t)((a[0].r + a[1].r + b[0].r + b[1].r) / 4), (uint8_t)((a[0].g + a[1].g + b[0].g + b[1].g) / 4),
                                   (uint8_t)((a[0].b + a[1].b + b[0].b + b[1].b) / 4), 255 };
        }
    const rgb out_ = lit(trk[theme].out, trk[theme].light);
    for (int y = hor; y < H; y++) {
        uint16_t sum[W][3];
        memset(sum, 0, sizeof(sum));
        for (int v = 0; v < 3; v++) {
            const float down = y - hor + (v + 0.5f) / 3, z = CAM_H * FOC / down, u = z / FOC / 3;
            const float foot = sqrtf(u * z / down / 3) * TEX / MAP; /* what a sample covers, in pixels of map[0] */
            const int l = foot < 1.4f ? 0 : foot < 2.8f ? 1 : foot < 5.6f ? 2 : foot < 11.2f ? 3 : 4, n = TEX >> l;
            const float sc = (float)n / MAP;
            float wx = (cx + fx * z + rx * u * (0.5f - 1.5f * W)) * sc, wy = (cy + fy * z + ry * u * (0.5f - 1.5f * W)) * sc;
            const float dx = rx * u * sc, dy = ry * u * sc;
            const rgb *m = map[l];
            for (int x = 0; x < W; x++)
                for (int q = 0; q < 3; q++, wx += dx, wy += dy) {
                    const int mx = (int)wx, my = (int)wy;
                    if (wx >= 0 && wy >= 0 && mx < n && my < n) {
                        const rgb c = m[my * n + mx];
                        sum[x][0] += c.r;
                        sum[x][1] += c.g;
                        sum[x][2] += c.b;
                    } else {
                        sum[x][0] = (uint16_t)(sum[x][0] + out_.r);
                        sum[x][1] = (uint16_t)(sum[x][1] + out_.g);
                        sum[x][2] = (uint16_t)(sum[x][2] + out_.b);
                    }
                }
        }
        const float z = CAM_H * FOC / (y - hor + 0.5f), haze = fminf(0.85f, fmaxf(0, (z - 260) / 900));
        for (int x = 0; x < W; x++) {
            const rgb c = { (uint8_t)(sum[x][0] / 9), (uint8_t)(sum[x][1] / 9), (uint8_t)(sum[x][2] / 9), 255 };
            fb[y * W + x] = haze > 0 ? mix(c, haze_, haze) : c;
        }
    }

    static struct item it[THINGS + COINS + PUFFS + SHELLS + OILS + 4];
    int n = 0;
#define SEE(px, py, w, j)                                                                 \
    do {                                                                                  \
        const float dx_ = (px) - cx, dy_ = (py) - cy, z_ = dx_ * fx + dy_ * fy;           \
        const float sx_ = W / 2 + (dx_ * rx + dy_ * ry) * FOC / z_;                       \
        if (z_ > 16 && z_ < 900 && sx_ > -120 && sx_ < W + 120)                           \
            it[n++] = (struct item){ z_, sx_, hor + CAM_H * FOC / z_, FOC / z_, w, j };   \
    } while (0)
    for (int i = 0; i < things; i++)
        SEE(thing[i].x, thing[i].y, 0, i);
    for (int i = 0; i < coins; i++)
        if (coin[i].gone <= 0)
            SEE(coin[i].x, coin[i].y, 1, i);
    for (int i = 0; i < PUFFS; i++)
        if (puff[i].age < puff[i].life)
            SEE(puff[i].x, puff[i].y, 2, i);
    for (int i = 0; i < 3; i++)
        SEE(k[i].x, k[i].y, 3, i);
    for (int i = 0; i < SHELLS; i++)
        if (shell[i].life > 0)
            SEE(shell[i].x, shell[i].y, 4, i);
    SEE(tr[0].x, tr[0].y, 5, 0);
    for (int i = 0; i < OILS; i++) { /* flat on the road: below everything else */
        const int n0 = n;
        if (!oil_on(i))
            continue;
        SEE(oil[i].x, oil[i].y, 6, i);
        if (n > n0)
            it[n0].z += 2000;
    }
    qsort(it, (size_t)n, sizeof(it[0]), far_first);
    for (int j = 0; j < n; j++) {
        const struct item *q = &it[j];
        if (q->what == 6) { /* dark, with the colours of a thin film */
            const float z = q->z - 2000, rx_ = 14 * q->s, ry_ = fmaxf(0.8f, 14 * q->s * CAM_H / z);
            for (int y = (int)(q->y - ry_); y <= (int)(q->y + ry_); y++)
                for (int x = (int)(q->x - rx_); x <= (int)(q->x + rx_); x++) {
                    if (x < 0 || y < 0 || x >= W || y >= H)
                        continue;
                    const float dx = (x + 0.5f - q->x) / rx_, dy = (y + 0.5f - q->y) / ry_, w = atan2f(dy, dx);
                    const float e = 0.80f + 0.12f * sinf(3 * w + q->i) + 0.08f * sinf(5 * w - q->i * 2), d = sqrtf(dx * dx + dy * dy) / e;
                    if (d >= 1)
                        continue;
                    const float h = d * 9 + dx * 2 + q->i, gl = fmaxf(0, 1 - fabsf(d - 0.62f) * 4) * 0.55f;
                    const rgb film = col((int)(128 + 110 * sinf(h)), (int)(110 + 100 * sinf(h + 2.1f)), (int)(150 + 105 * sinf(h + 4.2f)));
                    fb[y * W + x] = mix(fb[y * W + x], mix(col(14, 12, 22), film, gl), fminf(1, (1 - d) * 5) * 0.93f);
                }
            continue;
        }
        fog = fminf(0.75f, fmaxf(0, (q->z - 280) / 950));
        if (q->what == 5) {
            const float nx = cosf(tr[0].a + PI / 2) * (tr[0].w + 12), ny = sinf(tr[0].a + PI / 2) * (tr[0].w + 12);
            const float ax = tr[0].x - nx - cx, ay = tr[0].y - ny - cy, bx = tr[0].x + nx - cx, by = tr[0].y + ny - cy;
            const float az = ax * fx + ay * fy, bz = bx * fx + by * fy;
            if (az > 18 && bz > 18)
                arch(W / 2 + (ax * rx + ay * ry) * FOC / az, az, W / 2 + (bx * rx + by * ry) * FOC / bz, bz, hor);
        } else if (q->what == 0) {
            const int t = stand_of(thing[q->i].s);
            sprite(thing[q->i].s, stand[t].ax, stand[t].ay, q->x, q->y, q->s * stand[t].k);
        } else if (q->what == 1) {
            cloud(q->x, q->y, q->s * 5, 0.35f, col(20, 24, 30));
            sprite(S_COIN + (int)(clk * 10 + q->i) % 8, 16, 31, q->x, q->y - q->s * (3 + sinf((float)clk * 4 + q->i)), q->s * 0.42f);
        } else if (q->what == 2) {
            const float a = puff[q->i].age / puff[q->i].life, r = puff[q->i].size * (0.55f + 0.6f * sqrtf(a)) * q->s;
            const bool own = puff[q->i].by >= 0;
            /* right in front of the camera it would hide the road */
            const float f = (own ? 0.80f : 0.6f) * (1 - a) * fminf(1, (q->z - 16) / 50);
            cloud(q->x, q->y - r * 0.75f, r, f, own ? col(196, 224, 120) : col(206, 200, 190));
        } else if (q->what == 4) { /* a ball of noise with sparks */
            const float y = q->y - 7 * q->s;
            shade((int)(q->x - 6 * q->s), (int)q->y, (int)(12 * q->s), 2, 0.35f);
            cloud(q->x, y, 8 * q->s, 0.5f, col(255, 80, 40));
            cloud(q->x, y, 4.5f * q->s, 0.95f, col(255, 210, 40));
            for (int b = 0; b < 14; b++) {
                const float w = (float)clk * 13 + b * 2.4f, d = (2 + 7 * hash2(b, (int)(clk * 24))) * q->s;
                const int z = q->s > 1.5f ? 2 : 1;
                box((int)(q->x + cosf(w) * d), (int)(y + sinf(w) * d), z, z, b & 1 ? col(255, 255, 255) : col(40, 20, 60));
            }
        } else {
            const struct kart *c = &k[q->i];
            const float view = atan2f(c->y - cy, c->x - cx);
            int a = (int)lrintf(wrap(c->a + c->steer * 0.10f + (c->spin > 0 ? c->spin * 4 * PI : 0) - (q->i ? view : cam)) / (2 * PI) * KART_ANGLES);
            const float hop = c->v > 30 ? 0.5f * sinf((float)clk * 38 + q->i * 2) : 0;
            soft(q->x + q->s, q->y + q->s * 0.5f, q->s * 12.5f, q->s * 3.4f + 1, 0.55f);
            a = (a % KART_ANGLES + KART_ANGLES) % KART_ANGLES;
            const float fall = c->wet > 0 && trk[theme].water != W_SEA ? c->wet * c->wet * 180 : 0; /* into the depth */
            sprite(S_KART + c->d * KART_ANGLES + a, 36, 57.5f, q->x, q->y + hop + (fall - c->z) * q->s, q->s * 0.41f * (fall > 0 ? fmaxf(0.4f, 1 - c->wet * 1.6f) : 1));
            if (c->light > 0 && q->i) /* a flashlight, seen from outside */
                cloud(q->x, q->y - 14 * q->s, 16 * q->s, 0.8f, col(255, 255, 220));
            if (c->dizzy > 0 || c->blind > 0)
                for (int b = 0; b < 3; b++) {
                    const float w = (float)clk * 9 + b * 2.1f;
                    box((int)(q->x + cosf(w) * 11 * q->s), (int)(q->y - 27 * q->s + sinf(w) * 3 * q->s), 2, 2, col(255, 240, 90));
                }
        }
    }
}

/* snow falls on AURORA */
static void weather(void)
{
    if (trk[theme].ground != G_SNOW)
        return;
    for (int i = 0; i < 90; i++) {
        const float near_ = 0.4f + 0.6f * hash2(i, 1), t = (float)clk * (28 + 40 * near_) + 400 * hash2(i, 2);
        const int y = (int)fmodf(t, H);
        const float side = 160 * hash2(i, 3) + 9 * sinf((float)clk * 1.6f + i) - cam * PAN / (2 * PI) * near_;
        const int x = (int)(side - W * floorf(side / W));
        fb[y * W + x] = mix(fb[y * W + x], col(255, 255, 255), 0.35f + 0.6f * near_);
        if (near_ > 0.82f && x + 1 < W)
            fb[y * W + x + 1] = mix(fb[y * W + x + 1], col(255, 255, 255), 0.5f);
    }
}

/* noise, fading and the radar, over the world but not over the numbers */
static void band(void)
{
    if (ev_t <= 0)
        return;
    const float in = fminf(1, fminf(ev_t, ev_len - ev_t) * 2.5f);
    if (ev == EV_QSB) {
        const float f = 1 - 0.86f * in * (0.72f + 0.28f * sinf((ev_len - ev_t) * 5));
        for (int i = 0; i < W * H; i++)
            fb[i] = col((int)(fb[i].r * f), (int)(fb[i].g * f), (int)(fb[i].b * f));
        return;
    }
    if (ev == EV_SONDE) { /* a sweep a second, its ionogram stays for a moment */
        const float at = fmodf(ev_len - ev_t, 1) * (W + 60) - 10;
        for (int y = 0; y < H; y++) {
            rgb row[W];
            memcpy(row, &fb[y * W], sizeof(row));
            for (int x = 0; x < W; x++) {
                const float d = at - x; /* so long ago, in pixels */
                const int off = fabsf(d) < 12 ? (int)((12 - fabsf(d)) * (hash2(y / 2, (int)(clk * 30)) - 0.5f) * 2.2f) : 0;
                const int q = x + off;
                rgb c = row[q < 0 ? 0 : q >= W ? W - 1 : q];
                if (d >= 0) {
                    /* bright things as echoes, and a trace that goes up to the critical frequency */
                    const int l = (c.r + 2 * c.g + c.b) / 4;
                    const float u = x / (float)W, h = 92 - 46 * u * u - 18 / (1.06f - u), e = fabsf(y - h);
                    rgb g = col(l / 6, l * 5 / 8 + 14, l / 4);
                    if (e < 3 && u < 0.93f)
                        g = mix(col(230, 255, 90), g, e / 3);
                    c = mix(c, g, 0.92f * expf(-d / 55));
                }
                if (fabsf(d) < 2.5f)
                    c = mix(col(235, 255, 225), c, fabsf(d) / 3);
                fb[y * W + x] = c;
            }
        }
        return;
    }
    const bool peck = ev == EV_PECKER;
    const float on = peck ? (fmodf(ev_len - ev_t, 0.1f) < 0.045f ? in : 0) : in; /* 10 Hz */
    for (int y = 0; y < H; y++) {
        rgb row[W];
        const int t = (int)(clk * 30);
        const float wave = sinf(y * 0.09f + (float)clk * 7) * sinf(y * 0.031f - (float)clk * 3);
        const int off = (int)(on * (peck ? 13 * (hash2(y / 9, t) - 0.5f) : 9 * wave + 5 * (hash2(y / 3, t) - 0.5f)));
        const float much = on * (peck ? 0.30f : 0.20f + 0.34f * fabsf(wave));
        memcpy(row, &fb[y * W], sizeof(row));
        for (int x = 0; x < W; x++) {
            const int q = x + off;
            rgb c = row[q < 0 ? 0 : q >= W ? W - 1 : q];
            frand();
            if ((seed >> 8 & 1023) < much * 1024) {
                const int g = (int)(seed >> 20 & 255);
                c = mix(c, col(g, g, g), 0.85f);
            }
            fb[y * W + x] = c;
        }
    }
}

/* the beam of the own flashlight, then what it does to the eyes */
static void lights(void)
{
    if (k[0].light > 0) {
        const float f = fminf(1, k[0].light / 0.2f) * 0.55f;
        for (int y = 34; y < 84; y++) {
            const float w = 5 + (84 - y) * 0.95f;
            for (int x = (int)(W / 2 - w); x <= (int)(W / 2 + w); x++)
                if (x >= 0 && x < W) {
                    const float e = 1 - fabsf(x - W / 2.0f) / (w + 1);
                    fb[y * W + x] = mix(fb[y * W + x], col(255, 255, 224), f * fminf(1, e * 2.5f));
                }
        }
    }
    if (k[0].blind > 0 && st == R_RACE) {
        const float f = fminf(0.90f, k[0].blind / 1.1f);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                const float d = hypotf(x - W / 2.0f, (y - 50) * 1.2f) / 110;
                fb[y * W + x] = mix(fb[y * W + x], col(255, 255, 240), fmaxf(0, fminf(1, f * (1.25f - 0.55f * d))));
            }
    }
}

static void time_str(char *s, size_t n, double t)
{
    snprintf(s, n, "%d:%05.2f", (int)(t / 60), fmod(t, 60));
}

static void nibble(int x, int y, int n)
{
    const bool on = n == 4 && fmod(clk, 0.4) < 0.25;

    for (int i = 0; i < 4; i++) {
        box(x + 11 * i, y, 10, 10, col(16, 18, 40));
        box(x + 11 * i + 1, y + 1, 8, 8, i < n ? (on ? col(255, 255, 255) : col(255, 206, 40)) : col(70, 80, 110));
        if (i < n && !on)
            box(x + 11 * i + 2, y + 2, 5, 2, col(255, 240, 160));
    }
}

static void hud(void)
{
    static const char *const th[3] = { "1st", "2nd", "3rd" };
    const rgb white = col(255, 255, 255), gold = col(255, 214, 60);
    char s[24];
    const int p = place(0);

    str(4, 2, 2, p == 1 ? gold : white, th[p - 1]);
    snprintf(s, sizeof(s), "LAP %d/%d", k[0].lap < 0 ? 1 : k[0].lap >= LAPS ? LAPS : k[0].lap + 1, LAPS);
    str(W - 4 - 6 * (int)strlen(s), 2, 1, white, s);
    time_str(s, sizeof(s), race_t < 0 ? 0 : k[0].end > 0 ? k[0].end : race_t);
    str(W - 4 - 6 * (int)strlen(s), 14, 1, white, s);
    nibble(4, 114, k[0].coins);
    if (k[0].coins == 4)
        str(50, 113, 1, fmod(clk, 0.4) < 0.25 ? white : gold, "PTT!");
    /* the map */
    for (int i = 0; i < tn; i += 5)
        box(W - 35 + (int)((tr[i].x - mm_x) * mm_k), H - 36 + (int)((tr[i].y - mm_y) * mm_k), 2, 2, col(24, 28, 50));
    for (int i = 0; i < tn; i += 5)
        box(W - 35 + (int)((tr[i].x - mm_x) * mm_k), H - 36 + (int)((tr[i].y - mm_y) * mm_k), 1, 1, col(220, 224, 236));
    static const rgb dot[3] = { { 40, 220, 180, 255 }, { 255, 60, 60, 255 }, { 190, 110, 255, 255 } };
    for (int i = 2; i >= 0; i--) {
        box(W - 37 + (int)((k[i].x - mm_x) * mm_k), H - 38 + (int)((k[i].y - mm_y) * mm_k), 4, 4, i ? col(16, 18, 40) : white);
        box(W - 36 + (int)((k[i].x - mm_x) * mm_k), H - 37 + (int)((k[i].y - mm_y) * mm_k), 2, 2, dot[k[i].d]);
    }
    if (st == R_COUNT) {
        const int c = (int)ceil(-race_t);
        snprintf(s, sizeof(s), "%d", c > 3 ? 3 : c);
        cstr(30, 4, gold, s);
    } else if (demo && st == R_RACE && clk >= say_to) {
        if (fmod(clk, 1.2) < 0.8)
            cstr(40, 1, white, "DEMO - PRESS A KEY");
    } else if (clk < say_to && st == R_RACE) {
        cstr(strlen(say) > 13 ? 40 : 34, strlen(say) > 13 ? 1 : 2, gold, say);
    } else if (st == R_RACE && fabsf(wrap(k[0].va - tr[k[0].at].a)) > 2.0f && k[0].v > 30) {
        cstr(34, 2, col(255, 80, 70), "WRONG WAY");
    }
    if (st == R_COUNT || (st == R_RACE && race_t < 1.5 && !demo)) {
        const rgb c = level < 2 ? col(120, 240, 130) : level == 2 ? col(255, 170, 40) : col(255, 90, 80);
        cstr(88, 2, c, lev[level].name);
    }
}

static void choice_draw(void)
{
    static const char *const what[3] = { "Speed", "Start", "Grass" };
    const rgb white = col(255, 255, 255), gold = col(255, 214, 60), dim = col(180, 190, 220);

    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            fb[y * W + x] = ((x + y + (int)(clk * 10)) / 12) & 1 ? col(24, 70, 150) : col(20, 60, 136);
    box(0, 0, W, 14, col(16, 18, 40));
    cstr(1, 1, gold, "CHOOSE YOUR DRIVER");
    for (int y = -5; y <= 5; y++)
        shade(46 - 34 + y * y / 2, 80 + y, 68 - y * y, 1, 0.4f);
    sprite(S_KART + me * KART_ANGLES + (int)(clk * 0.29 * KART_ANGLES) % KART_ANGLES, 36, 57.5f, 46, 80, 1);
    str(1, 50, 1, white, "\3");
    str(153, 50, 1, white, "\4");
    cstr(91, 1, gold, drv[me].name);
    for (int i = 0; i < 3; i++) {
        str(88, 26 + 18 * i, 1, dim, what[i]);
        for (int j = 0; j < 5; j++)
            box(121 + 6 * j, 29 + 18 * i, 5, 7, j < drv[me].bar[i] ? col(255, 190, 40) : col(40, 50, 90));
    }
    box(0, 106, W, 22, col(16, 18, 40));
    str(88, 77, 1, white, "\1\2");
    str(103, 77, 1, level < 2 ? col(120, 240, 130) : level == 2 ? col(255, 170, 40) : col(255, 90, 80), lev[level].name);
    char c[40];
    snprintf(c, sizeof(c), "   %d       %d       2    4", lev[level].shell, lev[level].light);
    cstr(105, 1, fmod(clk, 6) < 3 ? gold : white, fmod(clk, 6) < 3 ? lev[level].about : fmod(clk, 6) < 4.5 ? "4 6 steer  8 brake" : c);
    cstr(116, 1, white, "2 shell 5 light 0 oil PTT");
}

/* the line of a track small, without building it: its width and what it is */
static void track_small(int t, int x0, int y0, float size)
{
    static struct spot o[TMAX];
    static int n, have_ = -1;
    const int m = ways(t);
    float x, y, k;

    if (have_ != t) {
        n = line_of(t, o, TMAX);
        have_ = t;
    }
    fit(o, n, size, &x, &y, &k);
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < n; i += 2) {
            const int a = (int)o[i].u % m, ty = trk[t].way[a].t;
            const int w = (int)fmaxf(1, trk[t].way[a].w * k * 1.1f), h = pass ? w : w + 1;
            if (ty == T_GAP)
                continue;
            box(x0 + (int)((o[i].x - x) * k) - h, y0 + (int)((o[i].y - y) * k) - h, 2 * h + 1, 2 * h + 1,
                !pass ? col(236, 236, 242) : ty == T_WOOD ? col(170, 116, 66) : ty == T_ICE ? col(150, 214, 246) : col(104, 106, 122));
        }
    box(x0 + (int)((o[0].x - x) * k) - 2, y0 + (int)((o[0].y - y) * k) - 2, 5, 5, col(255, 60, 60));
}

static void track_draw(void)
{
    static const rgb ground[7] = { { 84, 178, 68, 255 }, { 244, 220, 160, 255 }, { 232, 160, 100, 255 }, { 226, 238, 252, 255 }, { 150, 150, 158, 255 }, { 100, 102, 118, 255 }, { 20, 16, 60, 255 } };
    const rgb white = col(255, 255, 255), gold = col(255, 214, 60), dim = col(190, 198, 224);
    const int low[2] = { stand_of(trk[track].low), stand_of(trk[track].house) }, tall = stand_of(trk[track].tall);
    const bool busy = !have(track);
    char s[40], a[12];

    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            fb[y * W + x] = y < 52 ? mix(trk[track].sky0, trk[track].sky1, y / 52.0f) : lit(ground[trk[track].ground], trk[track].light);
    if (trk[track].water == W_SEA)
        box(0, 46, W, 8, col(40, 150, 214));
    glow = trk[track].light;
    sprite(trk[track].house, stand[low[1]].ax, stand[low[1]].ay, 124, 66, 0.62f);
    sprite(trk[track].tall, stand[tall].ax, stand[tall].ay, 92, 72, 0.62f);
    sprite(trk[track].low, stand[low[0]].ax, stand[low[0]].ay, 110, 80, 0.62f);
    glow = (tone){ 1, 1, 1 };
    shade(10, 16, 72, 66, 0.35f);
    track_small(track, 16, 20, 58);
    box(0, 0, W, 14, col(16, 18, 40));
    cstr(1, 1, gold, "CHOOSE YOUR TRACK");
    str(1, 42, 1, white, "\3");
    str(153, 42, 1, white, "\4");
    box(0, 84, W, 44, col(16, 18, 40));
    cstr(84, 1, gold, trk[track].name);
    cstr(95, 1, white, trk[track].about);
    if (rec[track][level].lap > 0) {
        time_str(a, sizeof(a), rec[track][level].race);
        snprintf(s, sizeof(s), "%s %s", lev[level].name, a);
        cstr(106, 1, dim, s);
    } else {
        snprintf(s, sizeof(s), "%s: no record yet", lev[level].name);
        cstr(106, 1, dim, s);
    }
    cstr(116, 1, white, start_wanted ? "ESC back" : "ENT race  ESC back");
    if (start_wanted) { /* ENT was pressed, the track is still being made */
        const int n = !busy ? 100 : built != track ? 0 : atomic_load(&rows_done) * 92 / TEX;
        box(10, 34, 140, 48, col(255, 214, 60));
        box(12, 36, 136, 44, col(16, 18, 40));
        cstr(37, 2, gold, "PLEASE WAIT");
        box(20, 64, 120, 10, col(70, 80, 110));
        box(21, 65, 118 * n / 100, 8, col(90, 230, 120));
    }
}

static void end_draw(void)
{
    const rgb white = col(255, 255, 255), gold = col(255, 214, 60), dim = col(190, 198, 224), good = col(90, 255, 110);
    static const char *const head[3] = { "YOU WIN!", "2nd PLACE", "3rd PLACE" };
    char s[40], t[12];

    shade(6, 22, 148, 92, 0.78f);
    cstr(22, 2, gold, head[place(0) - 1]);
    for (int p = 1; p <= 3; p++)
        for (int i = 0; i < 3; i++) {
            if (place(i) != p)
                continue;
            if (k[i].end > 0)
                time_str(t, sizeof(t), k[i].end);
            else
                snprintf(t, sizeof(t), "  --");
            snprintf(s, sizeof(s), "%d %-12s%s", p, drv[k[i].d].name, t);
            str(14, 34 + 12 * p, 1, i ? dim : white, s);
        }
    time_str(t, sizeof(t), k[0].best);
    snprintf(s, sizeof(s), "lap %s%s", t, new_lap && !demo ? " record!" : "");
    str(14, 85, 1, new_lap ? good : dim, s);
    if (!new_lap && rec[theme][level].lap > 0) {
        time_str(t, sizeof(t), rec[theme][level].lap);
        snprintf(s, sizeof(s), "best %s", t);
        str(14 + 6 * 13, 85, 1, dim, s);
    }
    cstr(100, 1, white, "ENT again  ESC leave");
    snprintf(s, sizeof(s), "%s, %s", trk[theme].name, lev[level].name);
    cstr(112, 1, gold, s);
}

/* what the sound needs to know, once a frame */
static void sound(void)
{
    const bool race = st == R_COUNT || st == R_RACE || st == R_END;

    atomic_store(&rs.quiet, st == R_PAUSE);
    atomic_store(&rs.engine, race);
    atomic_store(&rs.v, (int)k[0].v);
    atomic_store(&rs.slip, race ? (int)(fabsf(wrap(k[0].a - k[0].va)) * 100) : 0);
    atomic_store(&rs.qrm, st == R_RACE && (k[0].dizzy > 0 || k[0].spin > 0 || (ev_t > 0 && ev == EV_QRM)));
    atomic_store(&rs.pecker, st == R_RACE && ev_t > 0 && ev == EV_PECKER);
    atomic_store(&rs.sonde, st == R_RACE && ev_t > 0 && ev == EV_SONDE);
    atomic_store(&rs.fade, st == R_RACE && ev_t > 0 && ev == EV_QSB);
    atomic_store(&rs.music, st == R_TITLE || st == R_CHOICE || st == R_TRACK ? 1 : 0); /* none in the race, it was too much */
}

/* ---- for the menu ------------------------------------------------------------------------ */

static void demo_end(void)
{
    demo = false;
    st = R_TITLE;
    me = was_me;
    level = was_level;
    wanted = (theme + 1) % TRACKS; /* the next demo is somewhere else */
}

void racer_start(void)
{
    best_load();
    wanted = track;
    start_wanted = false;
    st = R_TITLE;
    demo = false;
    clk = 0;
    demo_at = DEMO_S;
    racer_snd_start();
}

void racer_stop(void)
{
    if (demo)
        demo_end();
    wanted = track;
    racer_snd_stop();
}

bool racer_awake(void)
{
    return true; /* as long as the game is open, also without a key */
}

bool racer_press(enum racer_press p)
{
    if (p == RP_MUSIC) {
        atomic_store(&rs.no_music, !atomic_load(&rs.no_music));
        return true;
    }
    demo_at = clk + DEMO_S;
    if (demo) { /* any key ends it */
        demo_end();
        return true;
    }
    switch (st) {
    case R_TITLE:
        if (p == RP_ENT) {
            st = R_CHOICE;
            wanted = track;
        }
        return p != RP_ESC;
    case R_CHOICE:
        if (p == RP_ESC)
            st = R_TITLE;
        else if (p == RP_ENT)
            st = R_TRACK;
        else if (p == RP_SHELL || p == RP_DOWN) /* up and down: the level */
            level += p == RP_DOWN ? level < LEVELS - 1 : -(level > 0); /* not around: the easiest is not next to the hardest */
        else if (p == RP_LEFT || p == RP_RIGHT)
            me = (me + (p == RP_RIGHT ? 1 : 2)) % 3;
        return true;
    case R_TRACK:
        if (p == RP_ESC)
            st = R_CHOICE;
        else if (p == RP_ENT)
            start_wanted = true; /* racer_frame() does it when the track is there */
        else if (p == RP_LEFT || p == RP_RIGHT || p == RP_SHELL || p == RP_DOWN)
            track = (track + (p == RP_RIGHT || p == RP_DOWN ? 1 : TRACKS - 1)) % TRACKS;
        if (p != RP_ENT)
            start_wanted = false;
        wanted = track;
        return true;
    case R_COUNT:
    case R_RACE:
        if (p == RP_ESC)
            st = R_PAUSE;
        if (st == R_RACE && p == RP_SHELL && !shoot(0) && k[0].coins < lev[level].shell)
            need(lev[level].shell);
        if (st == R_RACE && p == RP_OIL && !drop(0) && k[0].coins < OIL_COINS)
            need(OIL_COINS);
        if (st == R_RACE && p == RP_LIGHT && !flash(0) && k[0].coins < lev[level].light)
            need(lev[level].light);
        return true;
    case R_PAUSE:
        if (p == RP_ENT)
            st = race_t < 0 ? R_COUNT : R_RACE;
        return p != RP_ESC;
    case R_END:
        if (p == RP_ENT)
            st = R_CHOICE;
        return p != RP_ESC;
    }
    return true;
}

void racer_frame(double dt, const struct racer_held *h, struct r3_rgb *out)
{
    static double rest;
    static int demos;

    fb = out;
    if (dt > 0.2)
        dt = 0.2;
    clk += dt;
    sound();
    if (demo && st == R_END && clk > demo_at) {
        demo_end();
        demo_at = clk + DEMO_S;
    }
    if (st == R_TITLE && clk > demo_at && have(wanted)) {
        demo = true;
        was_me = me;
        was_level = level;
        me = demos % 3; /* each time another one */
        level = 1 + demos++ % 3;
        race_begin();
    }
    if (st == R_TITLE || st == R_CHOICE || st == R_TRACK)
        make_wanted();
    if (st == R_TITLE) {
        box(0, 0, W, H, col(0, 0, 0));
        sprite(S_TITLE, 0, 0, 0, 0, 1);
        return;
    }
    if (st == R_CHOICE) {
        choice_draw();
        return;
    }
    if (st == R_TRACK && start_wanted && have(track)) {
        start_wanted = false;
        best_save(); /* the driver, the level and the track, for the next time */
        race_begin();
    }
    if (st == R_TRACK) {
        track_draw();
        return;
    }
    if (st != R_PAUSE)
        for (rest += dt; rest >= 1 / 90.0; rest -= 1 / 90.0)
            step(h, 1 / 90.0f);
    world_draw();
    fog = 0;
    glow = (tone){ 1, 1, 1 };
    weather();
    band();
    lights();
    dither();
    if (st == R_END) {
        end_draw();
        return;
    }
    hud();
    if (st == R_PAUSE) {
        shade(0, 0, W, H, 0.5f);
        cstr(44, 2, col(255, 214, 60), "PAUSE");
        cstr(72, 1, col(255, 255, 255), "ENT go on  ESC leave");
        cstr(86, 1, col(200, 210, 235), "2 shell 5 light 0 oil PTT");
        char c[40];
        snprintf(c, sizeof(c), "   %d       %d       2    4", lev[level].shell, lev[level].light);
        cstr(98, 1, col(200, 210, 235), c);
    }
}
