/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * render3d.h: a small software renderer for the stress test of EXTRA, the
 * i.MX93 has no GPU. Seven scenes, from a wireframe to ray marching. Both
 * cores draw, each one half of the lines, and two threads of the lowest
 * priority use up what is left of them.
 */
#ifndef LINHT_MENU_RENDER3D_H
#define LINHT_MENU_RENDER3D_H

#include <stdbool.h>
#include <stdint.h>

#define R3_W 160
#define R3_H 94
#define R3_SCENES 7

struct r3_rgb {
    uint8_t r, g, b, a;
};

bool r3_start(void);
void r3_stop(void);
const char *r3_name(int scene);
/* one picture of R3_W x R3_H at t seconds, smooth: with antialiasing (4 points
 * a pixel), returns the ms it took */
double r3_draw(int scene, bool smooth, double t, struct r3_rgb *out);

#endif
