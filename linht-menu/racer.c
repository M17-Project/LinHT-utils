/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * racer.c: see racer.h. The track is a picture of 2048 x 2048 pixels, two for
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
#define MAP 1024 /* units */
#define TEX 2048 /* the picture of them */
#define MIPS 5
#define HOR 40     /* the row of the horizon */
#define FOC 120.0f /* pixels, the focal length */
#define CAM_H 28.0f
#define CAM_D 60.0f /* behind the kart */
#define ROAD 40.0f  /* half of its width */
#define KERB 46.0f
#define LAPS 3
#define DEMO_S 8 /* the title alone for so long: a race without a player */
#define PAN 754 /* the panorama: 360 degrees */

typedef struct r3_rgb rgb;

__asm__(".section .rodata\n.balign 4\nracer_assets:\n.incbin \"racer_assets.bin\"\n.previous\n");
extern const uint8_t racer_assets[];

static rgb *fb;
static rgb *map[MIPS]; /* 2048, 1024 ... 128 */
static uint8_t *surf;
static rgb pano[2 * HOR + 2][2 * PAN]; /* 2 x 2 for a pixel */
static float fog; /* for the next sprites, 0 to 1 */
static const rgb HAZE = { 138, 192, 176, 255 };
enum { SF_ROAD, SF_KERB, SF_GRASS, SF_WATER };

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
                rgb c = { (uint8_t)(R / n), (uint8_t)(G / n), (uint8_t)(B / n), 255 };
                if (fog > 0)
                    c = mix(c, HAZE, fog);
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

/* ---- the track -------------------------------------------------------------------- */

static const short way[][2] = { { 130, 640 }, { 130, 400 }, { 170, 200 }, { 320, 120 }, { 470, 190 }, { 480, 380 }, { 590, 490 },
                                { 710, 410 }, { 700, 230 }, { 800, 120 }, { 905, 230 }, { 890, 480 }, { 900, 740 }, { 780, 890 },
                                { 620, 820 }, { 520, 680 }, { 380, 700 }, { 330, 860 }, { 200, 890 }, { 135, 790 } };
#define WAYS (int)(sizeof(way) / sizeof(way[0]))
#define TMAX 1600
static struct {
    float x, y, a, c; /* the direction, and how much it turns: rad per point */
} tr[TMAX];
static int tn; /* points, 4 units apart */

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

static void curve(float t, float *x, float *y)
{
    const int i = (int)t;
    const float f = t - i;
    float o[2];

    for (int k = 0; k < 2; k++) {
        const float a = way[(i + WAYS - 1) % WAYS][k], b = way[i % WAYS][k], c = way[(i + 1) % WAYS][k], d = way[(i + 2) % WAYS][k];
        o[k] = 0.5f * (2 * b + (c - a) * f + (2 * a - 5 * b + 4 * c - d) * f * f + (3 * b - a - 3 * c + d) * f * f * f);
    }
    *x = o[0];
    *y = o[1];
}

static void track_make(void)
{
    float px, py, left = 0;

    tn = 0;
    curve(0, &px, &py);
    for (float t = 0; t < WAYS && tn < TMAX; t += 0.002f) {
        float x, y;
        curve(t, &x, &y);
        left -= hypotf(x - px, y - py);
        if (left <= 0) {
            tr[tn].x = x;
            tr[tn++].y = y;
            left += 4;
        }
        px = x;
        py = y;
    }
    for (int i = 0; i < tn; i++)
        tr[i].a = atan2f(tr[ti(i + 2)].y - tr[ti(i - 2)].y, tr[ti(i + 2)].x - tr[ti(i - 2)].x);
    for (int i = 0; i < tn; i++)
        tr[i].c = wrap(tr[ti(i + 4)].a - tr[ti(i - 4)].a) / 8;
}

static float lake(float x, float y)
{
    return hypotf((x - 300) / 1.0f, (y - 420) / 1.9f) - 62 - 14 * noise(x / 40, y / 40);
}

#define THINGS 190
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

static rgb road_at(float x, float y, int X, int Y, float along, float side, float line, float curve_)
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
    if (r > ROAD - 4.2f && r < ROAD - 2.2f && n + noise(x / 6, y / 6) > 0.35f)
        c = mix(c, col(236, 236, 240), 0.9f);
    if (r < 1.1f && fmodf(along + 32, 32) > 15 && n + noise(x / 5, y / 5) > 0.40f)
        c = mix(c, col(244, 212, 92), 0.9f);
    if (along >= 0 && along < 18)
        c = ((int)floorf(along / 6) + (int)floorf((side + 60) / 6)) & 1 ? col(26, 26, 34) : col(246 - (int)(14 * n), 246 - (int)(14 * n), 248);
    return c;
}

static rgb grass_at(float x, float y, int X, int Y, float r)
{
    const bool s = (((int)x >> 6) + ((int)y >> 6)) & 1;
    const float blade = hash2(X, Y >> 2) * 0.5f + hash2(X >> 1, Y) * 0.5f;
    const float tuft = noise(x / 3.1f, y / 3.1f), big = noise(x / 31, y / 31);
    const float q = 0.74f + 0.20f * big + 0.20f * blade - (tuft > 0.70f ? 0.13f : 0);
    rgb c = s ? col((int)(96 * q), (int)(196 * q), (int)(74 * q)) : col((int)(80 * q), (int)(178 * q), (int)(68 * q));

    if (big > 0.60f) /* dry places */
        c = mix(c, col(176, 186, 84), fminf(0.45f, (big - 0.60f) * 2));
    const float bed = noise(x / 26 + 50, y / 26);
    if (bed > 0.62f && hash2(X >> 1, (Y >> 1) + 7) > 0.955f) {
        const float k = noise(x / 60, y / 60 + 20);
        c = k > 0.55f ? col(255, 236, 110) : k > 0.42f ? col(252, 252, 255) : col(236, 110, 170);
    }
    const float dirt = KERB + 3 + 7 * noise(x / 7, y / 7) - r; /* earth next to the kerb */
    if (dirt > 0) {
        const float e = 0.80f + 0.3f * hash2(X >> 1, Y >> 1);
        c = mix(c, col((int)(166 * e), (int)(138 * e), (int)(96 * e)), fminf(0.85f, dirt / 3));
    }
    return c;
}

static rgb water_at(float x, float y, float e)
{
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

static void pano_make(void)
{
    for (int x = 0; x < 2 * PAN; x++) {
        const float a = x * PI / PAN, X = x * 0.5f;
        /* all waves fit into 360 degrees */
        const float snow = 21 + 6 * sinf(3 * a + 0.6f) + 4 * sinf(8 * a + 2) + 2.2f * sinf(19 * a) + 1.3f * sinf(43 * a + 1) + 0.7f * sinf(89 * a);
        const float far_ = 13 + 4 * sinf(5 * a + 1) + 2.5f * sinf(11 * a) + 1.5f * sinf(23 * a + 2) + 0.6f * sinf(71 * a);
        const float near_ = 6.5f + 2.5f * sinf(7 * a + 2) + 1.6f * sinf(17 * a);
        const float trees = near_ + 2.4f * fabsf(sinf(113 * a)) + 1.4f * fabsf(sinf(179 * a + 1)) + hash2(x / 2, 5);
        for (int y = 0; y < 2 * HOR + 2; y++) {
            const float up = HOR + 0.75f - y * 0.5f, f = fminf(1, y * 0.5f / HOR);
            rgb c = mix(col(20, 84, 214), col(172, 222, 255), f);
            const float Y = y * 0.5f;
            const float cl = noise(X * 40.0f / PAN + 100, Y / 5.5f) * 0.5f + noise(X * 100.0f / PAN + 100, Y / 2.6f) * 0.32f + noise(X * 230.0f / PAN + 100, Y / 1.2f) * 0.18f;
            const float seam = fminf(1, fminf(X, PAN - X) / 40.0f), m = fminf(1, fmaxf(0, (cl * seam - 0.555f) * 8));
            if (Y < 30)
                c = mix(c, mix(col(255, 255, 255), col(198, 214, 236), noise(X * 100.0f / PAN + 100, Y / 2.6f + 0.5f)), m * fminf(1, (30 - Y) / 6));
            if (up < snow) {
                const float q = noise(X / 3.5f, up / 2.5f + X / 9);
                c = mix(col(120, 158, 190), col(92, 128, 168), q);
                if (up > 18 + 5 * noise(X / 4, 2) && q > 0.30f)
                    c = mix(col(246, 250, 255), col(196, 212, 234), q);
                c = mix(c, col(168, 206, 226), 0.28f);
            }
            if (up < far_)
                c = mix(mix(col(74, 140, 132), col(58, 120, 112), up / far_), col(104, 164, 140), noise(X / 2.5f, up) * 0.5f);
            if (up < trees)
                c = mix(col(58, 138, 72), col(26, 88, 54), fminf(1, up / near_) * 0.7f + 0.3f * hash2(x, y));
            pano[y][x] = c;
        }
    }
}

static bool world_make(void)
{
    float *d = malloc(TEX * TEX * sizeof(float));
    uint16_t *at = malloc(TEX * TEX * sizeof(uint16_t));
    float *line = malloc(TMAX * sizeof(float));
    const float S = (float)TEX / MAP;

    for (int i = 0; i < MIPS; i++)
        map[i] = map[i] ? map[i] : malloc((size_t)(TEX >> i) * (size_t)(TEX >> i) * sizeof(rgb));
    surf = surf ? surf : malloc(MAP * MAP);
    if (!d || !at || !line || !surf || !map[0] || !map[1] || !map[2] || !map[3] || !map[4]) {
        free(d);
        free(at);
        free(line);
        return false;
    }
    track_make();
    things_make();
    for (int i = 0; i < tn; i++)
        line[i] = line_at(i);
    for (int i = 0; i < TEX * TEX; i++)
        d[i] = 1e9f;
    for (int i = 0; i < tn; i++) {
        const int cx = (int)(tr[i].x * S), cy = (int)(tr[i].y * S), m = (int)(60 * S);
        for (int y = cy - m < 0 ? 0 : cy - m; y <= cy + m && y < TEX; y++)
            for (int x = cx - m < 0 ? 0 : cx - m; x <= cx + m && x < TEX; x++) {
                const float dx = x / S - tr[i].x, dy = y / S - tr[i].y, q = dx * dx + dy * dy;
                if (q < d[y * TEX + x]) {
                    d[y * TEX + x] = q;
                    at[y * TEX + x] = (uint16_t)i;
                }
            }
    }
    for (int Y = 0; Y < TEX; Y++)
        for (int X = 0; X < TEX; X++) {
            const int k = Y * TEX + X, i = at[k];
            const float x = X / S, y = Y / S, r = d[k] < 1e8f ? sqrtf(d[k]) : 1e4f;
            int sf = SF_GRASS;
            rgb c;
            if (r < KERB) {
                const float dx = x - tr[i].x, dy = y - tr[i].y, ca = cosf(tr[i].a), sa = sinf(tr[i].a);
                const float along = i * 4 + dx * ca + dy * sa, side = dy * ca - dx * sa;
                if (r >= ROAD) {
                    const float q = (r - ROAD) / (KERB - ROAD), b = fmodf(along + 140, 14);
                    const float l = (1.06f - 0.28f * q) * (b < 0.8f ? 0.7f : 1) * (0.95f + 0.08f * hash2(X, Y));
                    sf = SF_KERB;
                    c = (int)floorf(along / 14) & 1 ? col((int)(228 * l), (int)(42 * l), (int)(44 * l)) : col((int)(244 * l), (int)(244 * l), (int)(246 * l));
                } else {
                    sf = SF_ROAD;
                    c = road_at(x, y, X, Y, along, side, line[i], tr[i].c);
                }
            } else {
                const float e = lake(x, y);
                if (e < 0)
                    sf = SF_WATER;
                c = e < 0 ? water_at(x, y, e) : grass_at(x, y, X, Y, r);
            }
            map[0][k] = c;
            if (!(X & 1) && !(Y & 1))
                surf[Y / 2 * MAP + X / 2] = (uint8_t)sf;
        }
    free(d);
    free(at);
    free(line);
    for (int i = 0; i < things; i++) {
        const int q = thing[i].s;
        const float z = q == S_TREE ? 17 : q == S_BUSH ? 12 : q == S_MAST ? 15 : q == S_HUT ? 34 : q == S_TENT ? 24 : q == S_TYRES ? 14 : 9;
        shadow_at(thing[i].x + z * 0.45f, thing[i].y + z * 0.45f, z, z * 0.8f, q == S_MAST ? 0.28f : 0.50f);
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
    atomic_store(&made, world_make() ? 2 : 3);
    return NULL;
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
static const struct {
    const char *name, *about;
    float fair;             /* how fast the others are, 1: as the player */
    float mean;             /* how often they attack */
    int shell, light;       /* coins */
    int oil;                /* spills on the road */
    float gap;              /* seconds from one disturbance to the next, 0: none */
    int kinds;              /* how many of EV_ */
    bool block;             /* they get in the way of who wants to pass */
} lev[LEVELS] = {
    { "QRP", "QRP: take it easy", 0.80f, 0.3f, 2, 1, 0, 0, 0, false },
    { "QSO", "QSO: the normal race", 0.86f, 1, 2, 1, 0, 0, 0, false },
    { "CONTEST", "CONTEST: oil, QRM, QSB", 0.91f, 2.2f, 3, 2, 5, 13, 3, true },
    { "PILE-UP", "PILE-UP: good luck, OM", 0.97f, 4, 3, 2, 9, 7, 4, true },
};
static int level = 1;

/* what comes over the band: noise in the picture, fading, an ionosonde, the
 * Woodpecker */
enum { EV_QRM, EV_QSB, EV_SONDE, EV_PECKER };
static int ev;
static float ev_t, ev_len, ev_next; /* left of it, all of it, until the next one */

#define OILS 10
static struct {
    float x, y, move; /* seconds until it is somewhere else */
} oil[OILS];

struct kart {
    int d; /* the driver */
    bool ai;
    float x, y, a, va, v, steer;
    int at, lap; /* the nearest point of the track, laps done, -1 before the line */
    int coins;
    float turbo, puff, dizzy, lost, lane;
    float slide, way; /* on oil, and to which side it turns */
    float spin, blind, light; /* hit by a shell, blinded, the own flashlight is on */
    double lap_t, best, end; /* end: the time of its race, 0 not there yet */
};
static struct kart k[3]; /* 0: the player */

#define COINS 33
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


static enum { R_TITLE, R_CHOICE, R_COUNT, R_RACE, R_PAUSE, R_END } st;
static int me; /* the driver of the player */
static bool demo; /* nobody plays: the title was left alone */
static double demo_at;
static int was_me, was_level; /* what the player had chosen, during the demo */
static double clk, race_t;
static float cam, shake;
static struct {
    double lap, race;
} rec[LEVELS];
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
    int n, a, b;
    double x, y;

    memset(rec, 0, sizeof(rec));
    if (!f)
        return;
    while (fgets(l, sizeof(l), f)) {
        if (sscanf(l, "level %d lap %lf race %lf", &n, &x, &y) == 3 && n >= 0 && n < LEVELS) {
            rec[n].lap = x;
            rec[n].race = y;
        } else if (sscanf(l, "last %d %d", &a, &b) == 2 && a >= 0 && a < LEVELS && b >= 0 && b < 3) {
            level = a;
            me = b;
        } else if (sscanf(l, "lap %lf", &x) == 1) { /* from before there were levels */
            rec[1].lap = x;
        } else if (sscanf(l, "race %lf", &x) == 1) {
            rec[1].race = x;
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
    for (int n = 0; n < LEVELS; n++)
        if (rec[n].lap > 0)
            ok &= fprintf(f, "level %d lap %.2f race %.2f\n", n, rec[n].lap, rec[n].race) > 0;
    ok &= fprintf(f, "last %d %d\n", level, me) > 0;
    if (fclose(f) == 0 && ok)
        rename(RACER_BEST ".tmp", RACER_BEST);
}

static float off_road(float x, float y)
{
    float m = 1e9f;

    for (int i = 0; i < tn; i += 2)
        m = fminf(m, hypotf(x - tr[i].x, y - tr[i].y));
    return m;
}

static void things_make(void)
{
    things = 0;
    seed = 4711;
    for (int i = 0; i < 9000 && things < 130; i++) {
        const float x = 12 + frand() * 1000, y = 12 + frand() * 1000, r = off_road(x, y);
        const int kind = things % 13 == 5 ? S_MAST : things % 19 == 3 ? S_HUT : things % 19 == 12 ? S_TENT : frand() < 0.64f ? S_TREE : S_BUSH;
        const bool wide = kind == S_HUT || kind == S_TENT;
        if (r < (wide ? 88 : 66) || (wide && r > 150) || lake(x, y) < (wide ? 34 : 14))
            continue;
        bool near_ = false;
        for (int j = 0; j < things; j++)
            near_ |= hypotf(x - thing[j].x, y - thing[j].y) < (wide || thing[j].s == S_HUT ? 50 : 32);
        if (near_)
            continue;
        thing[things].x = x;
        thing[things].y = y;
        thing[things++].s = kind;
    }
    /* arrow boards outside of the sharp corners */
    for (int i = 0, last = -100; i < tn && things < THINGS; i++)
        if (fabsf(tr[i].c) > 0.042f && i - last > 11) {
            const float o = (tr[i].c > 0 ? -1 : 1) * 60.0f; /* to the right of the direction is +90 degrees */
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
    coins = 0;
    for (int g = 0; g < 11; g++) {
        const int i = ti((int)((g + 0.55f) * tn / 11));
        for (int j = 0; j < 3 && coins < COINS; j++) {
            /* rows across and lines along the road in turn */
            const float o = g & 1 ? (g & 2 ? 20 : -20) : (j - 1) * 22.0f;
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
        const float o = (frand() - 0.5f) * 56;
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

static void race_begin(void)
{
    static const int back[3] = { 24, 8, 14 }, side[3] = { 0, -20, 20 };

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
        q->x = tr[q->at].x + cosf(q->a + PI / 2) * side[i];
        q->y = tr[q->at].y + sinf(q->a + PI / 2) * side[i];
        q->lap = -1;
        q->lane = i == 1 ? -14 : 12;
    }
    for (int i = 0; i < coins; i++)
        coin[i].gone = 0;
    seed ^= (uint32_t)(clk * 1000) * 2654435761u; /* another race each time */
    seed |= 1;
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
            if (i == shell[j].by && shell[j].age < 1.2f)
                continue;
            if (d < near_ && fabsf(wrap(atan2f(k[i].y - shell[j].y, k[i].x - shell[j].x) - shell[j].a)) < 1.2f) {
                near_ = d;
                gx = k[i].x;
                gy = k[i].y;
            }
            if (d < 13) {
                shell[j].life = 0;
                k[i].spin = 1.0f;
                k[i].turbo = 0;
                k[i].v *= 0.5f;
                for (int n = 0; n < 5; n++)
                    smoke(k[i].x, k[i].y, 9, 0.6f, -1);
                if (!i || !shell[j].by) {
                    atomic_fetch_add(&rs.hit, 1);
                    tell(i ? "HIT! QRM" : "QRM!", 1.0);
                }
            }
        }
        const float e = wrap(atan2f(gy - shell[j].y, gx - shell[j].x) - shell[j].a);
        shell[j].a += fmaxf(-6 * dt, fminf(6 * dt, e));
        shell[j].x += cosf(shell[j].a) * 290 * dt;
        shell[j].y += sinf(shell[j].a) * 290 * dt;
    }
}

static void kart_step(int i, const struct racer_held *h, float dt)
{
    struct kart *q = &k[i];
    float steer = 0, fac = 1;
    bool brake = false, fire = false;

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
        float lane = q->lane + 8 * sinf(q->at * 0.02f + i * 2);
        if (lev[level].block && i) { /* in front of the player: in the way */
            const float dx = k[0].x - q->x, dy = k[0].y - q->y, d = hypotf(dx, dy);
            if (d < 120 && cosf(q->a) * dx + sinf(q->a) * dy < 0) {
                const int p = k[0].at;
                lane = (k[0].y - tr[p].y) * cosf(tr[p].a) - (k[0].x - tr[p].x) * sinf(tr[p].a);
                lane = fmaxf(-28, fminf(28, lane));
            }
        }
        const float gx = tr[t].x + cosf(tr[t].a + PI / 2) * lane, gy = tr[t].y + sinf(tr[t].a + PI / 2) * lane;
        const float e = wrap(atan2f(gy - q->y, gx - q->x) - q->va);
        steer = e * 4 > 1 ? 1 : e * 4 < -1 ? -1 : e * 4;
        brake = fabsf(e) > 0.45f && q->v > 95;
        fire = q->coins == 4 && fabsf(tr[ti(q->at + 12)].c) < 0.012f && fabsf(tr[ti(q->at + 30)].c) < 0.02f;
        /* not faster than fair: a little help for who is behind */
        const float gap = (progress(&k[0]) - progress(q)) / tn;
        if (i)
            fac = lev[level].fair + fmaxf(-0.045f, fminf(0.04f, gap * 0.35f));
    }

    /* the others, and the demo, use them when somebody is in front */
    if (q->ai && q->end <= 0 && race_t > 4) {
        if (q->coins >= lev[level].shell && frand() < 0.35f * lev[level].mean * dt && in_front(i, 260, 0.6f) >= 0)
            shoot(i);
        else if (q->coins >= lev[level].light && frand() < 0.30f * lev[level].mean * dt && in_front(i, 110, 0.35f) >= 0)
            flash(i);
    }
    q->light -= dt;
    if (q->blind > 0) { /* the player only sees white */
        q->blind -= dt;
        if (q->ai) {
            steer = steer * 0.3f + 0.8f * sinf(q->blind * 7);
            brake = q->v > 85;
        }
    }
    for (int j = 0; j < lev[level].oil; j++)
        if (q->slide <= -0.6f && q->v > 40 && hypotf(q->x - oil[j].x, q->y - oil[j].y) < 13) {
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
    const int s = mx < 0 || my < 0 || mx >= MAP || my >= MAP ? SF_GRASS : surf[my * MAP + mx];
    if (s == SF_GRASS && q->turbo <= 0)
        fac *= drv[q->d].grass;
    else if (s == SF_WATER)
        fac *= 0.26f;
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
    if (q->turbo > 0)
        vm *= 1.42f;
    if (brake)
        q->v -= 190 * dt;
    else if (q->v < vm)
        q->v += (vm - q->v) * (q->turbo > 0 ? 4.0f : 0.95f * drv[q->d].acc) * dt + 12 * dt;
    else
        q->v += (vm - q->v) * 3.2f * dt;
    if (q->v < 0)
        q->v = 0;
    q->steer += (steer - q->steer) * fminf(1, dt * 8);
    q->a += q->steer * drv[q->d].turn * fminf(1, q->v / 55) * (q->turbo > 0 ? 0.85f : 1) * dt;
    if (q->slide > 0) /* the nose turns away, the kart goes on as it was */
        q->a += q->way * 2.1f * q->slide * dt;
    const float slip = wrap(q->a - q->va);
    q->va += slip * fminf(1, dt * (q->slide > 0 ? 0.9f : 6.5f));
    q->v *= 1 - slip * slip * 0.45f * dt;
    q->x += cosf(q->va) * q->v * dt;
    q->y += sinf(q->va) * q->v * dt;
    if (q->x < 6 || q->y < 6 || q->x > MAP - 6 || q->y > MAP - 6) {
        q->x = fmaxf(6, fminf(MAP - 6, q->x));
        q->y = fmaxf(6, fminf(MAP - 6, q->y));
        q->v *= 1 - 3 * dt;
    }

    /* what stands there, and the other karts */
    for (int j = 0; j < things; j++) {
        const float dx = q->x - thing[j].x, dy = q->y - thing[j].y, r = thing[j].s == S_BUSH ? 10 : thing[j].s == S_HUT ? 30 : thing[j].s == S_TENT ? 20 : 12;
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
        if (d < 17) {
            const float p = (17 - d) / 2;
            q->x -= dx / d * p;
            q->y -= dy / d * p;
            k[j].x += dx / d * p;
            k[j].y += dy / d * p;
        }
    }

    /* far away from the road, or stuck beside it, for a while: back onto it */
    q->lost = bd > 105 || (bd > KERB && q->v < 36 && q->spin <= 0 && st == R_RACE && !brake) ? q->lost + dt : 0;
    if (q->lost > 1.2f) {
        q->x = tr[q->at].x;
        q->y = tr[q->at].y;
        q->a = q->va = tr[q->at].a;
        q->v = q->lost = q->turbo = 0;
        if (!i) {
            cam = q->a;
            tell("QSY!", 1);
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
    } else if (q->puff <= 0 && ((fabsf(slip) > 0.20f && q->v > 90) || (s == SF_GRASS && q->v > 40))) {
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
        new_lap = rec[level].lap <= 0 || k[0].best < rec[level].lap;
        new_race = rec[level].race <= 0 || k[0].end < rec[level].race;
        if (new_lap)
            rec[level].lap = k[0].best;
        if (new_race)
            rec[level].race = k[0].end;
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
                        sum[x][0] += 78;
                        sum[x][1] += 168;
                        sum[x][2] += 66;
                    }
                }
        }
        const float z = CAM_H * FOC / (y - hor + 0.5f), haze = fminf(0.85f, fmaxf(0, (z - 260) / 900));
        for (int x = 0; x < W; x++) {
            const rgb c = { (uint8_t)(sum[x][0] / 9), (uint8_t)(sum[x][1] / 9), (uint8_t)(sum[x][2] / 9), 255 };
            fb[y * W + x] = haze > 0 ? mix(c, HAZE, haze) : c;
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
    for (int i = 0; i < lev[level].oil; i++) { /* flat on the road: below everything else */
        const int n0 = n;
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
            const float nx = cosf(tr[0].a + PI / 2) * 52, ny = sinf(tr[0].a + PI / 2) * 52;
            const float ax = tr[0].x - nx - cx, ay = tr[0].y - ny - cy, bx = tr[0].x + nx - cx, by = tr[0].y + ny - cy;
            const float az = ax * fx + ay * fy, bz = bx * fx + by * fy;
            if (az > 18 && bz > 18)
                arch(W / 2 + (ax * rx + ay * ry) * FOC / az, az, W / 2 + (bx * rx + by * ry) * FOC / bz, bz, hor);
        } else if (q->what == 0) {
            const int s = thing[q->i].s;
            if (s == S_TREE)
                sprite(s, 24, 70, q->x, q->y, q->s * 0.9f);
            else if (s == S_BUSH)
                sprite(s, 24, 28, q->x, q->y, q->s * 0.6f);
            else if (s == S_MAST)
                sprite(s, 32, 124, q->x, q->y, q->s * 1.7f);
            else if (s == S_HUT)
                sprite(s, 48, 83.5f, q->x, q->y, q->s * 1.05f);
            else if (s == S_TENT)
                sprite(s, 40, 62, q->x, q->y, q->s * 0.80f);
            else if (s == S_TYRES)
                sprite(s, 40, 26, q->x, q->y, q->s * 0.55f);
            else
                sprite(s, 24, 30, q->x, q->y, q->s * 0.75f);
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
            sprite(S_KART + c->d * KART_ANGLES + a, 36, 57.5f, q->x, q->y + hop, q->s * 0.41f);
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
        box(W - 35 + (int)(tr[i].x / 32), H - 36 + (int)(tr[i].y / 32), 2, 2, col(24, 28, 50));
    for (int i = 0; i < tn; i += 5)
        box(W - 35 + (int)(tr[i].x / 32), H - 36 + (int)(tr[i].y / 32), 1, 1, col(220, 224, 236));
    static const rgb dot[3] = { { 40, 220, 180, 255 }, { 255, 60, 60, 255 }, { 190, 110, 255, 255 } };
    for (int i = 2; i >= 0; i--) {
        box(W - 37 + (int)(k[i].x / 32), H - 38 + (int)(k[i].y / 32), 4, 4, i ? col(16, 18, 40) : white);
        box(W - 36 + (int)(k[i].x / 32), H - 37 + (int)(k[i].y / 32), 2, 2, dot[k[i].d]);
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
    const int m = atomic_load(&made);
    cstr(91, 1, gold, m == 2 ? drv[me].name : m == 3 ? "not enough memory" : "building the track");
    for (int i = 0; i < 3; i++) {
        str(88, 26 + 18 * i, 1, dim, what[i]);
        for (int j = 0; j < 5; j++)
            box(121 + 6 * j, 29 + 18 * i, 5, 7, j < drv[me].bar[i] ? col(255, 190, 40) : col(40, 50, 90));
    }
    box(0, 106, W, 22, col(16, 18, 40));
    str(88, 77, 1, white, "\1\2");
    str(103, 77, 1, level < 2 ? col(120, 240, 130) : level == 2 ? col(255, 170, 40) : col(255, 90, 80), lev[level].name);
    char c[40];
    snprintf(c, sizeof(c), "coins: %d      %d       4", lev[level].shell, lev[level].light);
    cstr(105, 1, fmod(clk, 6) < 3 ? gold : white, fmod(clk, 6) < 3 ? lev[level].about : fmod(clk, 6) < 4.5 ? "4 6 steer  8 brake" : c);
    cstr(116, 1, white, "2 shell 5 light PTT turbo");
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
    if (!new_lap && rec[level].lap > 0) {
        time_str(t, sizeof(t), rec[level].lap);
        snprintf(s, sizeof(s), "best %s", t);
        str(14 + 6 * 13, 85, 1, dim, s);
    }
    cstr(100, 1, white, "ENT again  ESC leave");
    cstr(112, 1, gold, lev[level].name);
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
    atomic_store(&rs.music, st == R_TITLE || st == R_CHOICE ? 1 : 0); /* none in the race, it was too much */
}

/* ---- for the menu ------------------------------------------------------------------------ */

static void demo_end(void)
{
    demo = false;
    st = R_TITLE;
    me = was_me;
    level = was_level;
}

void racer_start(void)
{
    if (atomic_load(&made) == 0 || atomic_load(&made) == 3) {
        pthread_t t;
        atomic_store(&made, 1);
        if (pthread_create(&t, NULL, make_main, NULL) == 0)
            pthread_detach(t);
        else
            make_main(NULL);
    }
    best_load();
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
        if (p == RP_ENT)
            st = R_CHOICE;
        return p != RP_ESC;
    case R_CHOICE:
        if (p == RP_ESC)
            st = R_TITLE;
        else if (p == RP_ENT && atomic_load(&made) == 2) {
            best_save(); /* the driver and the level, for the next time */
            race_begin();
        }
        else if (p == RP_SHELL || p == RP_DOWN) /* up and down: the level */
            level = (level + (p == RP_DOWN ? 1 : LEVELS - 1)) % LEVELS;
        else if (p == RP_LEFT || p == RP_RIGHT)
            me = (me + (p == RP_RIGHT ? 1 : 2)) % 3;
        return true;
    case R_COUNT:
    case R_RACE:
        if (p == RP_ESC)
            st = R_PAUSE;
        if (st == R_RACE && p == RP_SHELL && !shoot(0) && k[0].coins < lev[level].shell)
            need(lev[level].shell);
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
    if (st == R_TITLE && clk > demo_at && atomic_load(&made) == 2) {
        demo = true;
        was_me = me;
        was_level = level;
        me = demos % 3; /* each time another one */
        level = 1 + demos++ % 3;
        race_begin();
    }
    if (st == R_TITLE) {
        box(0, 0, W, H, col(0, 0, 0));
        sprite(S_TITLE, 0, 0, 0, 0, 1);
        return;
    }
    if (st == R_CHOICE) {
        choice_draw();
        return;
    }
    if (st != R_PAUSE)
        for (rest += dt; rest >= 1 / 90.0; rest -= 1 / 90.0)
            step(h, 1 / 90.0f);
    world_draw();
    fog = 0;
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
        cstr(86, 1, col(200, 210, 235), "2 shell 5 light PTT turbo");
        char c[40];
        snprintf(c, sizeof(c), "coins: %d      %d       4", lev[level].shell, lev[level].light);
        cstr(98, 1, col(200, 210, 235), c);
    }
}
