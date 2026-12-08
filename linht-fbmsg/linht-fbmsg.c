/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-fbmsg: the screen of a longer job on the LinHT's display, in the
 * menu's 6 x 12 font (../linht-menu/font6x12.h):
 *
 *   linht-fbmsg STEP TOTAL TEXT...
 *
 * "Preparing LinHT!", "Please wait..." and "Rebooting when done!" in the
 * middle (where preparing.png has them), under them TEXT and a bar filled
 * STEP/TOTAL with "STEP/TOTAL" beside it. The whole screen is drawn each
 * time, straight into /dev/fb0 (32 bit XRGB on the LinHT, other depths are
 * refused), so it works without the menu or a display server:
 * linht-first-boot shows its steps with it. Exit status 1 when it cannot
 * draw: callers carry on without it.
 */
#include <fcntl.h>
#include <linux/fb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../linht-menu/font6x12.h"

#define TEXT_Y 95  /* the step */
#define BAR_Y 111
#define BAR_H 10
#define BAR_X 6
#define C_TEXT 0xffffff
#define C_FRAME 0x808080
#define C_FILL 0x33cc33

static const char *const head[3] = { "Preparing LinHT!", "Please wait...", "Rebooting when done!" };
static const int head_y[3] = { 36, 50, 72 };

static uint8_t *fb;
static struct fb_var_screeninfo vi;
static struct fb_fix_screeninfo fi;

static void px(int x, int y, uint32_t rgb)
{
    if (x < 0 || y < 0 || x >= (int)vi.xres || y >= (int)vi.yres)
        return;
    uint32_t r = (rgb >> 16) & 0xff, g = (rgb >> 8) & 0xff, b = rgb & 0xff;
    uint32_t v = (r << vi.red.offset) | (g << vi.green.offset) | (b << vi.blue.offset);
    memcpy(fb + (size_t)y * fi.line_length + (size_t)x * 4, &v, 4);
}

static void rect(int x0, int y0, int x1, int y1, uint32_t c)
{
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++)
            px(x, y, c);
}

static void text(int x, int y, const char *s, uint32_t c)
{
    for (; *s; s++, x += FU_FONT_W) {
        int ch = (unsigned char)*s;
        if (ch < FU_FONT_FIRST || ch >= FU_FONT_FIRST + FU_FONT_COUNT)
            ch = '?';
        for (int r = 0; r < FU_FONT_H; r++)
            for (int b = 0; b < FU_FONT_W; b++)
                if (fu_font6x12[ch - FU_FONT_FIRST][r] & (0x80 >> b))
                    px(x + b, y + r, c);
    }
}

/* s centred on the screen at row y */
static void centred(int y, const char *s, uint32_t c)
{
    text(((int)vi.xres - (int)strlen(s) * FU_FONT_W) / 2, y, s, c);
}

int main(int argc, char **argv)
{
    char msg[64] = "", num[32];
    int fd, step, total;

    if (argc < 4) {
        fprintf(stderr, "usage: %s STEP TOTAL TEXT...\n", argv[0]);
        return 2;
    }
    step = atoi(argv[1]);
    total = atoi(argv[2]);
    if (total < 1)
        total = 1;
    step = step < 0 ? 0 : step > total ? total : step;
    for (int i = 3; i < argc; i++) {
        if (i > 3)
            strncat(msg, " ", sizeof(msg) - strlen(msg) - 1);
        strncat(msg, argv[i], sizeof(msg) - strlen(msg) - 1);
    }
    fd = open("/dev/fb0", O_RDWR);
    if (fd < 0 || ioctl(fd, FBIOGET_VSCREENINFO, &vi) || ioctl(fd, FBIOGET_FSCREENINFO, &fi) ||
        vi.bits_per_pixel != 32) {
        fprintf(stderr, "%s: no 32 bit /dev/fb0\n", argv[0]);
        return 1;
    }
    fb = mmap(NULL, fi.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fb == MAP_FAILED)
        return 1;

    int w = (int)vi.xres, maxc = w / FU_FONT_W;
    if ((int)strlen(msg) > maxc)
        msg[maxc] = '\0';
    snprintf(num, sizeof(num), "%d/%d", step, total);
    int nw = (int)strlen(num) * FU_FONT_W;
    int bar_x1 = w - BAR_X - nw - 4; /* the bar's right edge, the number after it */

    rect(0, 0, w - 1, (int)vi.yres - 1, 0);
    for (int i = 0; i < 3; i++)
        centred(head_y[i], head[i], C_TEXT);
    centred(TEXT_Y, msg, C_TEXT);
    rect(BAR_X, BAR_Y, bar_x1, BAR_Y, C_FRAME);
    rect(BAR_X, BAR_Y + BAR_H - 1, bar_x1, BAR_Y + BAR_H - 1, C_FRAME);
    rect(BAR_X, BAR_Y, BAR_X, BAR_Y + BAR_H - 1, C_FRAME);
    rect(bar_x1, BAR_Y, bar_x1, BAR_Y + BAR_H - 1, C_FRAME);
    int fill = (bar_x1 - BAR_X - 3) * step / total;
    if (fill > 0)
        rect(BAR_X + 2, BAR_Y + 2, BAR_X + 1 + fill, BAR_Y + BAR_H - 3, C_FILL);
    text(bar_x1 + 4, BAR_Y - 1, num, C_TEXT);
    msync(fb, fi.smem_len, MS_SYNC);
    munmap(fb, fi.smem_len);
    close(fd);
    return 0;
}
