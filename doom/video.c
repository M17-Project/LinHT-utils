/* SPDX-License-Identifier: GPL-2.0-or-later */
/* video.c: Doom's 320 x 200 on the 160 x 128 of the LinHT. Its pixels are
 * higher than wide (4:3 on a monitor of 1993), so it becomes 160 x 120, each
 * pixel the mean of the area below it. */
#include "port.h"
#include "../tests/gui_test/lcd_backlight.h"

#include <raylib.h>

#define W 160
#define H 120
#define TOP 4

static Color px[H][W];
static Texture2D tex;
static bool lit;

bool video_open(void)
{
    SetTraceLogLevel(LOG_WARNING);
    InitWindow(W, 128, "linht-doom");
    if (!IsWindowReady())
        return false;
    Image im = GenImageColor(W, H, BLACK);
    tex = LoadTextureFromImage(im);
    UnloadImage(im);
    SetTextureFilter(tex, TEXTURE_FILTER_POINT);
    return true;
}

static void scale(const uint32_t *in)
{
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            unsigned r = 0, g = 0, b = 0;
            /* 5 lines make 3: a line here is 5 thirds high */
            for (int at = 5 * y, left = 5; left > 0;) {
                int n = 3 - at % 3;
                n = n > left ? left : n;
                const uint32_t *p = &in[at / 3 * DOOM_W + 2 * x];
                for (int i = 0; i < 2; i++) {
                    r += (unsigned)n * (p[i] >> 16 & 255);
                    g += (unsigned)n * (p[i] >> 8 & 255);
                    b += (unsigned)n * (p[i] & 255);
                }
                at += n;
                left -= n;
            }
            px[y][x] = (Color){ (unsigned char)(r / 10), (unsigned char)(g / 10), (unsigned char)(b / 10), 255 };
        }
}

void video_frame(const uint32_t *xrgb)
{
    scale(xrgb);
    UpdateTexture(tex, px);
    BeginDrawing();
    ClearBackground(BLACK);
    DrawTexture(tex, 0, TOP, WHITE);
    EndDrawing();
    if (!lit) /* the menu leaves it dark */
        lcd_backlight(true);
    lit = true;
}

void video_shot(const char *png)
{
    Image im = { px, W, H, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 };

    ExportImage(im, png);
}

void video_close(void)
{
    lcd_backlight(false); /* the menu lights it with its first picture */
    CloseWindow();
}
