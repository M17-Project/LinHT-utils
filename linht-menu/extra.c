/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * extra.c: see extra.h. No raylib in here: everything is drawn into fb, the
 * menu shows it as one texture, as the demo does it. The games keep their
 * best scores in SCORES.
 *
 * Keys of both games: the arrows, or the digits like a joypad (2 up, 4 left,
 * 6 right, 8 down, 5 turn). ESC pauses, ESC again leaves.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "extra.h"
#include "font6x12.h"
#include "racer.h"
#include "render3d.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DW R3_W
#define DH 128
#define SCORES "/var/lib/linht/extra-scores"
#define COREMARK "/usr/bin/linht-coremark"
#define EMMC "/dev/mmcblk0" /* only read */

typedef struct r3_rgb rgb;
static rgb fb[DH][DW];

static const rgb BLACK3 = { 0, 0, 0, 255 }, BAR = { 0, 30, 90, 255 }, TXT = { 255, 255, 255, 255 },
                 DIM = { 180, 180, 180, 255 }, VAL = { 80, 230, 255, 255 }, OK = { 60, 255, 60, 255 },
                 WARN = { 255, 200, 0, 255 }, BAD = { 255, 60, 50, 255 }, LINE = { 70, 70, 70, 255 };

static enum extra_app app;

static double mono_s(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void box(int x, int y, int w, int h, rgb c)
{
    for (int j = y < 0 ? 0 : y; j < y + h && j < DH; j++)
        for (int i = x < 0 ? 0 : x; i < x + w && i < DW; i++)
            fb[j][i] = c;
}

static void str(int x, int y, int scale, rgb c, const char *s)
{
    for (; *s; s++, x += FU_FONT_W * scale) {
        int ch = (unsigned char)*s;
        if (ch < FU_FONT_FIRST || ch >= FU_FONT_FIRST + FU_FONT_COUNT)
            ch = '?';
        for (int r = 0; r < FU_FONT_H; r++)
            for (int col = 0; col < FU_FONT_W; col++)
                if (fu_font6x12[ch - FU_FONT_FIRST][r] & (0x80 >> col))
                    box(x + col * scale, y + r * scale, scale, scale, c);
    }
}

static void rstr(int xr, int y, rgb c, const char *s)
{
    str(xr - FU_FONT_W * (int)strlen(s), y, 1, c, s);
}

static void cstr(int y, int scale, rgb c, const char *s)
{
    str((DW - FU_FONT_W * scale * (int)strlen(s)) / 2, y, scale, c, s);
}

static rgb mix(rgb a, rgb b, float f)
{
    return (rgb){ (uint8_t)(a.r + (b.r - a.r) * f), (uint8_t)(a.g + (b.g - a.g) * f),
                  (uint8_t)(a.b + (b.b - a.b) * f), 255 };
}

/* a block with a light and a dark edge */
static void tile(int x, int y, int s, rgb c)
{
    box(x, y, s, s, mix(c, BLACK3, 0.45f));
    box(x, y, s - 1, s - 1, mix(c, TXT, 0.45f));
    box(x + 1, y + 1, s - 2, s - 2, c);
}

/* ---- scores and the frame around both games --------------------------- */

static uint32_t rnd_state = 1;

static unsigned rnd(unsigned n)
{
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 17;
    rnd_state ^= rnd_state << 5;
    return rnd_state % n;
}

static int best[2]; /* Blocks, Snake */

static void scores_load(void)
{
    FILE *f = fopen(SCORES, "r");

    best[0] = best[1] = 0;
    if (!f)
        return;
    if (fscanf(f, "blocks %d snake %d", &best[0], &best[1]) != 2)
        best[0] = best[1] = 0;
    fclose(f);
}

static void score_save(int game, int v)
{
    if (v <= best[game])
        return;
    best[game] = v;
    FILE *f = fopen(SCORES ".tmp", "w");
    if (!f)
        return;
    bool ok = fprintf(f, "blocks %d\nsnake %d\n", best[0], best[1]) > 0;
    if (fclose(f) == 0 && ok)
        rename(SCORES ".tmp", SCORES);
}

static enum { G_RUN, G_PAUSE, G_OVER } game;
static double next_t;
static bool new_best;

static void game_over(int which, int score)
{
    game = G_OVER;
    new_best = score > best[which] && score > 0;
    score_save(which, score);
}

static void banner(void)
{
    if (game == G_RUN)
        return;
    box(14, 40, 132, 50, BLACK3);
    box(14, 40, 132, 1, WARN);
    box(14, 89, 132, 1, WARN);
    cstr(43, 2, game == G_OVER ? BAD : WARN, game == G_OVER ? "GAME OVER" : "PAUSE");
    if (game == G_OVER)
        cstr(66, 1, OK, new_best ? "new best score" : "");
    cstr(77, 1, DIM, game == G_OVER ? "ENT again   ESC leave" : "ENT go on   ESC leave");
}

/* the digits as a joypad */
static enum key pad(enum key k)
{
    switch (k) {
    case K_2: return K_UP;
    case K_4: return K_LEFT;
    case K_6: return K_RIGHT;
    case K_8: return K_DOWN;
    default: return k;
    }
}

/* ---- Blocks ----------------------------------------------------------- */

#define BW 10
#define BH 20
#define BS 6  /* pixels of a block */
#define BX 4
#define BY 4

static const rgb bcol[8] = { { 0, 0, 0, 255 },     { 0, 220, 230, 255 }, { 240, 210, 0, 255 }, { 170, 60, 230, 255 },
                             { 40, 210, 60, 255 }, { 235, 50, 50, 255 }, { 50, 90, 250, 255 }, { 245, 140, 20, 255 } };
/* four turns of seven pieces, 4 x 4 bits each, the top row in the high bits */
static const uint16_t piece[7][4] = {
    { 0x0f00, 0x2222, 0x00f0, 0x4444 }, { 0x6600, 0x6600, 0x6600, 0x6600 }, { 0x4e00, 0x4640, 0x0e40, 0x4c40 },
    { 0x6c00, 0x4620, 0x06c0, 0x8c40 }, { 0xc600, 0x2640, 0x0c60, 0x4c80 }, { 0x8e00, 0x6440, 0x0e20, 0x44c0 },
    { 0x2e00, 0x4460, 0x0e80, 0xc440 },
};
static struct {
    uint8_t well[BH][BW];
    int p, turn, x, y, next;
    uint8_t bag[7];
    int left; /* in the bag */
    int score, lines;
    double flash_until;
    uint32_t full; /* rows that go away, bit per row */
} B;

static bool bit(int p, int turn, int x, int y)
{
    return piece[p][turn] & (0x8000 >> (y * 4 + x));
}

static bool fits(int p, int turn, int px, int py)
{
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++) {
            if (!bit(p, turn, x, y))
                continue;
            int wx = px + x, wy = py + y;
            if (wx < 0 || wx >= BW || wy >= BH || (wy >= 0 && B.well[wy][wx]))
                return false;
        }
    return true;
}

/* every piece once before one comes again */
static int from_bag(void)
{
    if (!B.left) {
        for (int i = 0; i < 7; i++)
            B.bag[i] = (uint8_t)i;
        B.left = 7;
    }
    int i = (int)rnd((unsigned)B.left), p = B.bag[i];
    B.bag[i] = B.bag[--B.left];
    return p;
}

static double fall_s(void)
{
    int level = B.lines / 10;
    return level > 12 ? 0.05 : 0.8 * pow(0.79, level);
}

static void new_piece(void)
{
    B.p = B.next;
    B.next = from_bag();
    B.turn = 0;
    B.x = 3;
    B.y = B.p == 0 ? -1 : 0;
    next_t = mono_s() + fall_s();
    if (!fits(B.p, B.turn, B.x, B.y))
        game_over(0, B.score);
}

static void blocks_start(void)
{
    memset(&B, 0, sizeof(B));
    B.next = from_bag();
    game = G_RUN;
    new_piece();
}

static void land(void)
{
    static const int worth[5] = { 0, 40, 100, 300, 1200 };
    int n = 0;

    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++)
            if (bit(B.p, B.turn, x, y) && B.y + y >= 0)
                B.well[B.y + y][B.x + x] = (uint8_t)(B.p + 1);
    B.full = 0;
    for (int y = 0; y < BH; y++) {
        bool all = true;
        for (int x = 0; x < BW; x++)
            all &= B.well[y][x] != 0;
        if (all) {
            B.full |= 1u << y;
            n++;
        }
    }
    B.score += worth[n] * (B.lines / 10 + 1);
    B.lines += n;
    if (n)
        B.flash_until = mono_s() + 0.25;
    else
        new_piece();
}

static void blocks_step(void)
{
    double t = mono_s();

    if (game != G_RUN)
        return;
    if (B.full) {
        if (t < B.flash_until)
            return;
        for (int y = 0; y < BH; y++)
            if (B.full >> y & 1) {
                memmove(B.well[1], B.well[0], (size_t)y * BW);
                memset(B.well[0], 0, BW);
            }
        B.full = 0;
        new_piece();
        return;
    }
    if (t < next_t)
        return;
    next_t = t + fall_s();
    if (fits(B.p, B.turn, B.x, B.y + 1))
        B.y++;
    else
        land();
}

static void blocks_key(enum key k)
{
    static const int8_t kick[4][2] = { { 0, 0 }, { -1, 0 }, { 1, 0 }, { 0, -1 } };

    if (B.full)
        return;
    switch (pad(k)) {
    case K_LEFT:
        if (fits(B.p, B.turn, B.x - 1, B.y))
            B.x--;
        break;
    case K_RIGHT:
        if (fits(B.p, B.turn, B.x + 1, B.y))
            B.x++;
        break;
    case K_DOWN:
        if (fits(B.p, B.turn, B.x, B.y + 1)) {
            B.y++;
            B.score++;
            next_t = mono_s() + fall_s();
        } else {
            land();
        }
        break;
    case K_UP:
    case K_5:
        for (int i = 0; i < 4; i++) /* next to a wall it moves aside */
            if (fits(B.p, (B.turn + 1) % 4, B.x + kick[i][0], B.y + kick[i][1])) {
                B.turn = (B.turn + 1) % 4;
                B.x += kick[i][0];
                B.y += kick[i][1];
                break;
            }
        break;
    case K_ENT:
    case K_0:
    case K_PTT:
        while (fits(B.p, B.turn, B.x, B.y + 1)) {
            B.y++;
            B.score += 2;
        }
        land();
        break;
    default:
        break;
    }
}

static void side(int y, const char *label, int v)
{
    char s[16];

    str(74, y, 1, DIM, label);
    snprintf(s, sizeof(s), "%d", v);
    rstr(156, y, VAL, s);
}

static void blocks_draw(void)
{
    const bool flash = B.full && (int)(mono_s() * 16) % 2;

    blocks_step();
    box(0, 0, DW, DH, BLACK3);
    box(BX - 2, BY - 2, BW * BS + 4, BH * BS + 4, LINE);
    box(BX - 1, BY - 1, BW * BS + 2, BH * BS + 2, BLACK3);
    for (int y = 0; y < BH; y++)
        for (int x = 0; x < BW; x++) {
            if (B.well[y][x])
                tile(BX + x * BS, BY + y * BS, BS, flash && (B.full >> y & 1) ? TXT : bcol[B.well[y][x]]);
            else
                box(BX + x * BS + BS / 2, BY + y * BS + BS / 2, 1, 1, (rgb){ 35, 35, 35, 255 });
        }
    if (!B.full) {
        int gy = B.y;
        while (game != G_OVER && fits(B.p, B.turn, B.x, gy + 1))
            gy++;
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++) {
                if (!bit(B.p, B.turn, x, y))
                    continue;
                if (gy != B.y && gy + y >= 0) /* where it lands */
                    box(BX + (B.x + x) * BS + 1, BY + (gy + y) * BS + 1, BS - 2, BS - 2,
                        mix(bcol[B.p + 1], BLACK3, 0.7f));
            }
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++)
                if (bit(B.p, B.turn, x, y) && B.y + y >= 0)
                    tile(BX + (B.x + x) * BS, BY + (B.y + y) * BS, BS, bcol[B.p + 1]);
    }
    str(74, 4, 1, DIM, "NEXT");
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++)
            if (bit(B.next, 0, x, y))
                tile(112 + x * 8, 6 + y * 8, 8, bcol[B.next + 1]);
    side(40, "SCORE", B.score);
    side(54, "LINES", B.lines);
    side(68, "LEVEL", B.lines / 10 + 1);
    side(82, "BEST", B.score > best[0] ? B.score : best[0]);
    for (int i = 0; i < 4; i++) /* an arrow up */
        box(76 - i, 105 + i, 2 * i + 1, 1, LINE);
    str(86, 102, 1, LINE, "turn");
    str(74, 114, 1, LINE, "ENT drop");
    banner();
}

/* ---- Snake ------------------------------------------------------------ */

#define SW 20
#define SH 14
#define SS 8
#define SY 14

static struct {
    int16_t at[SW * SH]; /* cells, the head first */
    int len, grow, score;
    int dx, dy;
    int8_t want[3][2]; /* turns pressed ahead */
    int n_want, food;
} N;

static bool on_snake(int c)
{
    for (int i = 0; i < N.len; i++)
        if (N.at[i] == c)
            return true;
    return false;
}

static void feed(void)
{
    if (N.len >= SW * SH)
        return;
    do
        N.food = (int)rnd(SW * SH);
    while (on_snake(N.food));
}

static void snake_start(void)
{
    memset(&N, 0, sizeof(N));
    N.len = 4;
    for (int i = 0; i < N.len; i++)
        N.at[i] = (int16_t)(SH / 2 * SW + 6 - i);
    N.dx = 1;
    feed();
    game = G_RUN;
    next_t = mono_s() + 0.6;
}

static void snake_key(enum key k)
{
    int dx = 0, dy = 0, lx = N.dx, ly = N.dy;

    switch (pad(k)) {
    case K_UP: dy = -1; break;
    case K_DOWN: dy = 1; break;
    case K_LEFT: dx = -1; break;
    case K_RIGHT: dx = 1; break;
    default: return;
    }
    if (N.n_want) {
        lx = N.want[N.n_want - 1][0];
        ly = N.want[N.n_want - 1][1];
    }
    if (N.n_want == 3 || (dx != 0) == (lx != 0) || (dy != 0) == (ly != 0))
        return; /* straight on or back */
    N.want[N.n_want][0] = (int8_t)dx;
    N.want[N.n_want++][1] = (int8_t)dy;
}

static void snake_step(void)
{
    double t = mono_s();

    if (game != G_RUN || t < next_t)
        return;
    next_t = t + fmax(0.07, 0.2 - 0.004 * N.score);
    if (N.n_want) {
        N.dx = N.want[0][0];
        N.dy = N.want[0][1];
        memmove(N.want[0], N.want[1], sizeof(N.want) - sizeof(N.want[0]));
        N.n_want--;
    }
    int x = N.at[0] % SW + N.dx, y = N.at[0] / SW + N.dy, c = y * SW + x;
    int tail = N.at[N.len - 1];
    if (x < 0 || x >= SW || y < 0 || y >= SH || (on_snake(c) && (c != tail || N.grow))) {
        game_over(1, N.score);
        return;
    }
    if (N.grow) {
        N.grow--;
        N.len++;
    }
    memmove(&N.at[1], &N.at[0], (size_t)(N.len - 1) * sizeof(N.at[0]));
    N.at[0] = (int16_t)c;
    if (c == N.food) {
        N.score++;
        N.grow += 2;
        if (N.len + N.grow > SW * SH)
            N.grow = SW * SH - N.len;
        feed();
    }
}

static void snake_draw(void)
{
    char s[24];

    snake_step();
    box(0, 0, DW, DH, BLACK3);
    box(0, 0, DW, 12, BAR);
    snprintf(s, sizeof(s), "SNAKE  %d", N.score);
    str(2, 0, 1, TXT, s);
    snprintf(s, sizeof(s), "best %d", N.score > best[1] ? N.score : best[1]);
    rstr(158, 0, DIM, s);
    for (int y = 0; y < SH; y++)
        for (int x = 0; x < SW; x++)
            if ((x + y) % 2)
                box(x * SS, SY + y * SS, SS, SS, (rgb){ 12, 22, 12, 255 });
    box(0, SY - 1, DW, 1, LINE);
    box(0, SY + SH * SS, DW, 1, LINE);
    tile(N.food % SW * SS + 1, SY + N.food / SW * SS + 1, SS - 2, BAD);
    for (int i = N.len - 1; i >= 0; i--) {
        int x = N.at[i] % SW * SS, y = SY + N.at[i] / SW * SS;
        rgb c = i ? mix((rgb){ 60, 230, 70, 255 }, (rgb){ 0, 110, 60, 255 }, (float)i / (float)N.len) : WARN;
        tile(x, y, SS, c);
        if (!i) {
            box(x + 2 + N.dx, y + 2 + N.dy, 1, 2, BLACK3);
            box(x + 5 + N.dx, y + 2 + N.dy, 1, 2, BLACK3);
        }
    }
    banner();
}

/* ---- CPU: CoreMark in a program of its own ---------------------------- */

#define CM_S 22.0 /* about that long for one run */

static struct {
    int stage; /* 0 and 1: running on 1 and on 2 cores, 2: done, 3: failed */
    pid_t pid;
    int out;
    double t0, res[2];
    char buf[4096];
    size_t len;
} C = { .pid = 0, .out = -1 };

static void cm_kill(void)
{
    if (C.pid > 0) {
        kill(C.pid, SIGKILL);
        waitpid(C.pid, NULL, 0);
        C.pid = 0;
    }
    if (C.out >= 0)
        close(C.out);
    C.out = -1;
}

static void cm_run(int stage)
{
    int p[2];

    cm_kill();
    C.stage = stage;
    C.len = 0;
    C.t0 = mono_s();
    if (access(COREMARK, X_OK) != 0 || pipe2(p, O_CLOEXEC) != 0) {
        C.stage = 3;
        return;
    }
    C.pid = fork();
    if (C.pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        dup2(p[1], STDOUT_FILENO);
        /* the seeds of a performance run, 0: it finds the iterations for
         * 10 s by itself, 7: all of its three algorithms */
        execl(COREMARK, "linht-coremark", stage ? "M2" : "M1", "0x0", "0x0", "0x66", "0", "7", "1", "2000",
              (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    C.out = p[0];
    fcntl(C.out, F_SETFL, O_NONBLOCK);
    if (C.pid < 0) {
        C.pid = 0;
        cm_kill();
        C.stage = 3;
    }
}

static void cm_poll(void)
{
    ssize_t n;

    if (C.stage > 1)
        return;
    for (;;) {
        char t[256];
        n = read(C.out, t, sizeof(t));
        if (n <= 0)
            break;
        if (C.len + (size_t)n < sizeof(C.buf)) { /* it writes about 1 KB */
            memcpy(C.buf + C.len, t, (size_t)n);
            C.len += (size_t)n;
        }
    }
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    C.buf[C.len] = '\0';
    /* "CoreMark 1.0 : 12345.678901 / GCC..." only when the run was valid */
    const char *r = strstr(C.buf, "CoreMark 1.0 : ");
    int stage = C.stage;
    cm_kill();
    if (!r || sscanf(r + 15, "%lf", &C.res[stage]) != 1)
        C.stage = 3;
    else if (stage == 0)
        cm_run(1);
    else
        C.stage = 2;
}

static void cpu_start(void)
{
    C.res[0] = C.res[1] = 0;
    cm_run(0);
}

static void cpu_draw(void)
{
    char s[32];

    cm_poll();
    box(0, 0, DW, DH, BLACK3);
    box(0, 0, DW, 12, BAR);
    str(2, 0, 1, TXT, "CPU A55");
    rstr(158, 0, DIM, "CoreMark");
    for (int i = 0; i < 2; i++) {
        int y = 18 + 40 * i;
        str(4, y, 1, DIM, i ? "both cores" : "1 core");
        if (C.res[i] > 0) {
            snprintf(s, sizeof(s), "%.0f", C.res[i]);
            str(4, y + 11, 2, VAL, s);
        } else if (C.stage == i) {
            double f = (mono_s() - C.t0) / CM_S;
            box(4, y + 15, 152, 12, LINE);
            box(5, y + 16, (int)(150 * (f > 1 ? 1 : f)), 10, WARN);
        } else {
            str(4, y + 11, 2, LINE, "--");
        }
    }
    if (C.stage == 2) {
        snprintf(s, sizeof(s), "2nd core: +%.0f %%", (C.res[1] / C.res[0] - 1) * 100);
        str(4, 98, 1, TXT, s);
    } else if (C.stage == 3) {
        str(4, 98, 1, BAD, access(COREMARK, X_OK) ? "CoreMark is missing" : "the test failed");
    } else {
        str(4, 98, 1, DIM, "each run 15 to 25 s");
    }
    box(0, 116, DW, 12, BAR);
    str(2, 116, 1, DIM, C.stage < 2 ? "ESC stop" : "ENT again  ESC back");
}

/* ---- the Cortex-M33: CoreMark as its firmware (../coremark-m33) -------- */

#define RPROC "/sys/class/remoteproc/remoteproc0/"
#define TRACE "/sys/kernel/debug/remoteproc/remoteproc0/trace0"
#define M33_FW "linht-coremark-m33.fw"
#define M33_S 17.0 /* about that long at 250 MHz */

static struct {
    pthread_t thr;
    bool on; /* the thread has to be joined */
    atomic_bool stop, done;
    double t0, res, mhz;
    const char *why; /* no result. Written before done */
} K;

static bool sys_put(const char *path, const char *s)
{
    int f = open(path, O_WRONLY | O_CLOEXEC);
    const bool ok = f >= 0 && write(f, s, strlen(s)) == (ssize_t)strlen(s);

    if (f >= 0)
        close(f);
    return ok;
}

/* one read() from the start: the memory of the M33 wants aligned access */
static bool sys_get(const char *path, char *s, size_t n)
{
    int f = open(path, O_RDONLY | O_CLOEXEC);
    const ssize_t k = f >= 0 ? read(f, s, n - 1) : -1;

    if (f >= 0)
        close(f);
    s[k > 0 ? k : 0] = '\0';
    return k > 0;
}

/*
 * The clock of the M33 (root 3 of the CCM) is 67 MHz here: the DMA of the SX1255
 * samples runs on it too, and more takes more from the battery (see &edma1 in
 * the device tree). For the test it gets what NXP gives it in each power mode
 * (imx93-lpm), 250 or 200 MHz, then its old setting again. Returns that one,
 * 0: nothing was changed. Bits 8 and 9: the source, 0 to 7: the divider - 1.
 */
static uint32_t m33_clock(uint32_t set)
{
    char mode[64];
    uint32_t old = 0;
    int f = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    volatile uint32_t *p = f < 0 ? MAP_FAILED : mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0x44450000);

    if (f >= 0)
        close(f);
    if (p == MAP_FAILED)
        return 0;
    volatile uint32_t *r = p + 0x180 / 4; /* [8]: the state, bit 28 busy */
    if (!set && sys_get("/sys/devices/platform/imx93-lpm/mode", mode, sizeof(mode)))
        set = strstr(mode, "in OD mode") ? 0x101 /* 500 MHz / 2 */ : strstr(mode, "in ND mode") ? 0x201 /* 400 / 2 */ : 0;
    if (set && *r != set) {
        old = *r;
        /* the larger divider in between: never faster than both */
        const uint32_t d = (old & 0xff) > (set & 0xff) ? old & 0xff : set & 0xff;
        const uint32_t step[3] = { (old & ~0xffu) | d, (set & ~0xffu) | d, set };
        for (int i = 0; i < 3; i++) {
            *r = step[i];
            for (int k = 0; k < 100000 && (r[8] & 1u << 28); k++)
                ;
        }
    }
    munmap((void *)p, 4096);
    return old;
}

/* Linux waits 0.5 s in the start, so all of it is in a thread */
static void *m33_main(void *arg)
{
    static char t[4096];
    const char *r, *why = NULL;
    uint32_t clk = 0;

    (void)arg;
    if (!sys_get(RPROC "state", t, sizeof(t))) {
        why = "no access to the M33";
    } else if (strncmp(t, "offline", 7)) {
        /* FART can use it too. Ours is left over from a menu that ended */
        sys_get(RPROC "firmware", t, sizeof(t));
        if (strncmp(t, M33_FW, strlen(M33_FW)))
            why = "the M33 is in use";
        else
            sys_put(RPROC "state", "stop");
    }
    if (!why && access("/lib/firmware/" M33_FW, R_OK))
        why = "the firmware is missing";
    if (!why)
        clk = m33_clock(0);
    if (!why && (!sys_put(RPROC "firmware", M33_FW) || !sys_put(RPROC "state", "start")))
        why = "the M33 did not start";
    if (!why) {
        const double t0 = mono_s();
        for (;;) {
            sys_get(TRACE, t, sizeof(t));
            if (strstr(t, "\nEnd") || strstr(t, "FAULT") || mono_s() - t0 > 90 || atomic_load(&K.stop))
                break;
            usleep(200000);
        }
        sys_put(RPROC "state", "stop");
        /* "CoreMark 1.0 : 697.832998 / GCC..." only when the run was valid */
        if ((r = strstr(t, "Clock kHz")) && (r = strchr(r, ':')))
            K.mhz = atof(r + 1) / 1000;
        if ((r = strstr(t, "CoreMark 1.0 : ")))
            K.res = atof(r + 15);
        else
            why = "the test failed";
    }
    if (clk)
        m33_clock(clk);
    K.why = why;
    atomic_store(&K.done, true);
    return NULL;
}

static void m33_stop(void)
{
    if (K.on) {
        atomic_store(&K.stop, true);
        pthread_join(K.thr, NULL);
    }
    K.on = false;
}

static void m33_start(void)
{
    m33_stop();
    K.res = K.mhz = 0;
    K.why = NULL;
    K.t0 = mono_s();
    atomic_store(&K.stop, false);
    atomic_store(&K.done, false);
    K.on = pthread_create(&K.thr, NULL, m33_main, NULL) == 0;
    if (!K.on) {
        K.why = "the test failed";
        atomic_store(&K.done, true);
    }
}

static void m33_draw(void)
{
    const bool done = atomic_load(&K.done);
    char s[32];

    box(0, 0, DW, DH, BLACK3);
    box(0, 0, DW, 12, BAR);
    str(2, 0, 1, TXT, "CPU M33");
    rstr(158, 0, DIM, "CoreMark");
    str(4, 18, 1, DIM, "Cortex-M33, 1 core");
    if (!done) {
        const double f = (mono_s() - K.t0) / M33_S;
        box(4, 33, 152, 12, LINE);
        box(5, 34, (int)(150 * (f > 1 ? 1 : f)), 10, WARN);
        str(4, 98, 1, DIM, "about 20 s");
    } else if (K.why) {
        str(4, 29, 2, LINE, "--");
        str(4, 98, 1, BAD, K.why);
    } else {
        snprintf(s, sizeof(s), "%.0f", K.res);
        str(4, 29, 2, VAL, s);
        snprintf(s, sizeof(s), "at %.0f MHz", K.mhz);
        str(4, 62, 1, TXT, s);
        if (K.mhz > 0) {
            snprintf(s, sizeof(s), "%.2f per MHz", K.res / K.mhz);
            str(4, 76, 1, TXT, s);
        }
    }
    box(0, 116, DW, 12, BAR);
    str(2, 116, 1, DIM, done ? "ENT again  ESC back" : "ESC stop");
}

/* ---- RAM and eMMC ------------------------------------------------------ */

#define MB (1 << 20)
#define RAM_BUF (64 * MB)   /* far more than the caches */
#define CHASE (32 * MB)
#define TEST_S 1.5
#define IO_BUF (1 * MB)

enum { M_READ, M_WRITE, M_COPY, M_LAT, M_SEQ, M_RAND, M_N };
static struct {
    pthread_t thr;
    bool on;             /* the thread has to be joined */
    atomic_bool stop;
    atomic_int at;       /* the test that runs, M_N: done */
    double v[M_N];       /* MB/s, ns for M_LAT. Written before at goes on */
    const char *why;     /* the eMMC could not be read */
} M;

typedef uint64_t u64x2 __attribute__((vector_size(16)));

/* sums the whole buffer, so that nothing can be left out */
static uint64_t read_all(const void *p, size_t n)
{
    const u64x2 *a = p;
    u64x2 s = { 0 }, t = { 0 }, u = { 0 }, v = { 0 };

    for (size_t i = 0; i < n / sizeof(*a); i += 4) {
        s += a[i];
        t += a[i + 1];
        u += a[i + 2];
        v += a[i + 3];
    }
    s += t + u + v;
    return s[0] + s[1];
}

static double ram_speed(int test, char *a, char *b)
{
    volatile uint64_t sink = 0;
    double t0 = mono_s(), t;
    size_t done = 0;

    do {
        for (size_t i = 0; i < RAM_BUF && !atomic_load(&M.stop); i += 4 * MB) {
            if (test == M_READ)
                sink += read_all(a + i, 4 * MB);
            else if (test == M_WRITE)
                memset(b + i, (int)(done >> 20) | 1, 4 * MB); /* not 0, that has a short cut */
            else
                memcpy(b + i, a + i, 4 * MB);
            done += 4 * MB;
        }
        t = mono_s() - t0;
    } while (t < TEST_S && !atomic_load(&M.stop));
    (void)sink;
    return (double)done / 1e6 / t;
}

/* every read waits for the one before it and goes to another place */
static double ram_latency(void **p)
{
    const size_t n = CHASE / 64, step = 64 / sizeof(void *);
    uint32_t *order = malloc(n * sizeof(*order));
    double t0;
    size_t k = 0;

    if (!order)
        return 0;
    for (size_t i = 0; i < n; i++)
        order[i] = (uint32_t)i;
    for (size_t i = n - 1; i > 0; i--) { /* one ring through all of them */
        size_t j = (size_t)(((uint64_t)rnd(1u << 31) * i) >> 31);
        uint32_t x = order[i];
        order[i] = order[j];
        order[j] = x;
    }
    for (size_t i = 0; i < n; i++)
        p[order[i] * step] = &p[order[(i + 1) % n] * step];
    free(order);
    void **q = p;
    t0 = mono_s();
    while (mono_s() - t0 < TEST_S && !atomic_load(&M.stop))
        for (int i = 0; i < 10000; i++, k++)
            q = *q;
    double t = mono_s() - t0;
    return q && k ? t * 1e9 / (double)k : 0;
}

static double emmc_speed(int test, char *buf)
{
    int fd = open(EMMC, O_RDONLY | O_DIRECT | O_CLOEXEC);
    off_t size = fd < 0 ? 0 : lseek(fd, 0, SEEK_END), at = 512 * (off_t)MB;
    const size_t n = test == M_SEQ ? IO_BUF : 4096;
    double t0 = mono_s(), done = 0;

    if (fd < 0 || size < 2048 * (off_t)MB) {
        M.why = "cannot read the eMMC";
        if (fd >= 0)
            close(fd);
        return 0;
    }
    while (mono_s() - t0 < 2 && !atomic_load(&M.stop)) {
        if (test == M_RAND)
            at = (off_t)rnd((unsigned)(size / 4096)) * 4096;
        if (pread(fd, buf, n, at) != (ssize_t)n) {
            M.why = strerror(errno);
            break;
        }
        at += (off_t)n;
        if (at + (off_t)n > size)
            at = 0;
        done += (double)n;
    }
    close(fd);
    return done / 1e6 / (mono_s() - t0);
}

static void *mem_run(void *arg)
{
    char *a = mmap(NULL, 2 * RAM_BUF, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);

    (void)arg;
    if (a == MAP_FAILED) {
        M.why = "not enough memory";
        atomic_store(&M.at, M_N);
        return NULL;
    }
    memset(a, 0x5a, 2 * RAM_BUF);
    for (int i = 0; i < M_N && !atomic_load(&M.stop); i++) {
        M.v[i] = i < M_LAT ? ram_speed(i, a, a + RAM_BUF) : i == M_LAT ? ram_latency((void **)a) : emmc_speed(i, a);
        atomic_store(&M.at, i + 1);
    }
    munmap(a, 2 * RAM_BUF);
    return NULL;
}

static void mem_stop(void)
{
    if (!M.on)
        return;
    atomic_store(&M.stop, true);
    pthread_join(M.thr, NULL);
    M.on = false;
}

static void mem_start(void)
{
    mem_stop();
    M.why = NULL;
    atomic_store(&M.stop, false);
    atomic_store(&M.at, 0);
    M.on = pthread_create(&M.thr, NULL, mem_run, NULL) == 0;
    if (!M.on) {
        M.why = "no thread";
        atomic_store(&M.at, M_N);
    }
}

static void mem_draw(void)
{
    static const char *const name[M_N] = { "read", "write", "copy", "access", "in a row", "4 KB, random" };
    const int at = atomic_load(&M.at);
    char s[24];

    box(0, 0, DW, DH, BLACK3);
    box(0, 0, DW, 12, BAR);
    str(2, 0, 1, TXT, "RAM AND eMMC");
    str(2, 14, 1, WARN, "RAM, 1 core");
    str(2, 78, 1, WARN, "eMMC, reading");
    for (int i = 0; i < M_N; i++) {
        int y = i < M_SEQ ? 26 + 12 * i : 90 + 12 * (i - M_SEQ);
        str(8, y, 1, i == at ? TXT : DIM, name[i]);
        if (i == at) {
            snprintf(s, sizeof(s), "%.*s", 1 + (int)(mono_s() * 3) % 3, "...");
            str(110, y, 1, WARN, s);
        } else if (i < at && (i < M_SEQ || !M.why)) {
            snprintf(s, sizeof(s), i == M_LAT ? "%.0f ns" : M.v[i] < 100 ? "%.1f MB/s" : "%.0f MB/s", M.v[i]);
            rstr(158, y, VAL, s);
        }
    }
    box(0, 116, DW, 12, BAR);
    if (M.why && at == M_N)
        str(2, 116, 1, BAD, M.why);
    else
        str(2, 116, 1, DIM, at < M_N ? "ESC stop" : "ENT again  ESC back");
}

/* ---- stress test: both cores busy, with 3D pictures ------------------- */

#define HOT 90.0      /* C: it stops, the kernel itself acts at 95 */
#define SOC_MIN 10.0  /* %, without USB power the battery goes down quickly */
#define SCENE_S 12.0
#define SCENES (2 * R3_SCENES) /* all of them, then again with antialiasing */
#define VH R3_H       /* the 3D picture */
#define HIST DW

static struct {
    bool on, fixed; /* fixed: the scene was chosen, it does not go on */
    int scene;
    double t0, scene_t, temp, watt, soc;
    double ms;      /* to render one frame, a running mean */
    double fps, fps_t;
    int frames;
    float ht[HIST], hw[HIST]; /* a value a second */
    int n;
    const char *why;
} T;

static void stress_start(void)
{
    const double temp = T.temp, watt = T.watt, soc = T.soc;

    memset(&T, 0, sizeof(T));
    T.temp = temp;
    T.watt = watt;
    T.soc = soc;
    T.t0 = T.scene_t = T.fps_t = mono_s();
    T.on = r3_start();
    if (!T.on)
        T.why = "no threads";
}

static void stress_end(const char *why)
{
    if (T.on)
        r3_stop();
    T.on = false;
    T.why = why;
}

void extra_power(double temp, double watt, double soc)
{
    T.temp = temp;
    T.watt = watt;
    T.soc = soc;
    if (app != X_STRESS || !T.on)
        return;
    if (T.n == HIST) {
        memmove(T.ht, T.ht + 1, sizeof(T.ht) - sizeof(T.ht[0]));
        memmove(T.hw, T.hw + 1, sizeof(T.hw) - sizeof(T.hw[0]));
        T.n--;
    }
    T.ht[T.n] = (float)temp;
    T.hw[T.n++] = (float)watt;
    if (temp >= HOT)
        stress_end("too hot, stopped");
    else if (soc < SOC_MIN)
        stress_end("battery low, stopped");
}

static void curve(const float *h, float lo, float hi, rgb c)
{
    int prev = -1;

    for (int i = 0; i < T.n; i++) {
        if (isnan(h[i])) {
            prev = -1;
            continue;
        }
        float f = (h[i] - lo) / (hi - lo);
        int y = 127 - (int)(19 * (f < 0 ? 0 : f > 1 ? 1 : f));
        int a = prev < 0 ? y : prev < y ? prev : y, b = prev < 0 ? y : prev > y ? prev : y;
        box(i, a, 1, b - a + 1, c);
        prev = y;
    }
}

static void stress_draw(void)
{
    char s[40];
    double t = mono_s();

    if (T.on) {
        if (!T.fixed && t - T.scene_t > SCENE_S) {
            T.scene = (T.scene + 1) % SCENES;
            T.scene_t = t;
            T.ms = 0;
        }
        double ms = r3_draw(T.scene % R3_SCENES, T.scene >= R3_SCENES, t - T.t0, &fb[12][0]);
        T.ms = T.ms > 0 ? 0.9 * T.ms + 0.1 * ms : ms;
        T.frames++;
        if (t - T.fps_t >= 1) {
            T.fps = T.frames / (t - T.fps_t);
            T.frames = 0;
            T.fps_t = t;
        }
    }
    box(0, 0, DW, 12, BAR);
    snprintf(s, sizeof(s), "%d %s%s", T.scene % R3_SCENES + 1, r3_name(T.scene % R3_SCENES),
             T.scene >= R3_SCENES ? " AA" : "");
    str(2, 0, 1, TXT, s);
    snprintf(s, sizeof(s), "%.*fms %.0ffps", T.ms < 100, T.ms, T.fps);
    rstr(158, 0, VAL, s);
    box(0, 12 + VH, DW, DH - 12 - VH, BLACK3);
    box(0, 12 + VH, DW, 1, LINE);
    curve(T.ht, 30, 95, (rgb){ 120, 60, 0, 255 });
    curve(T.hw, 0, 8, (rgb){ 0, 60, 120, 255 });
    snprintf(s, sizeof(s), "%.0f C", T.temp);
    str(2, 13 + VH, 1, T.temp > 80 ? BAD : T.temp > 65 ? WARN : (rgb){ 255, 150, 60, 255 }, isnan(T.temp) ? "-- C" : s);
    snprintf(s, sizeof(s), "%.1f W", T.watt);
    str(50, 13 + VH, 1, VAL, isnan(T.watt) ? "-- W" : s);
    snprintf(s, sizeof(s), "%d:%02d", (int)(t - T.t0) / 60, (int)(t - T.t0) % 60);
    if (T.on)
        rstr(158, 13 + VH, DIM, s);
    if (!T.on) {
        box(6, 44, 148, 34, BLACK3);
        cstr(48, 1, BAD, T.why ? T.why : "stopped");
        cstr(62, 1, DIM, "ENT again  ESC back");
    }
}

/* ---- the outside ------------------------------------------------------- */

void extra_start(enum extra_app a)
{
    app = a;
    rnd_state = (uint32_t)(mono_s() * 1e6) | 1;
    scores_load();
    switch (a) {
    case X_BLOCKS: blocks_start(); break;
    case X_SNAKE: snake_start(); break;
    case X_CPU: cpu_start(); break;
    case X_M33: m33_start(); break;
    case X_RACER: racer_start(); break;
    case X_MEM: mem_start(); break;
    case X_STRESS: stress_start(); break;
    }
}

void extra_stop(void)
{
    if (app == X_BLOCKS && game != G_OVER)
        score_save(0, B.score);
    if (app == X_SNAKE && game != G_OVER)
        score_save(1, N.score);
    racer_stop();
    cm_kill();
    m33_stop();
    mem_stop();
    stress_end(NULL);
}

bool extra_key(enum key k)
{
    if (app == X_BLOCKS || app == X_SNAKE) {
        if (game == G_RUN) {
            if (k == K_ESC)
                game = G_PAUSE;
            else if (app == X_BLOCKS)
                blocks_key(k);
            else
                snake_key(k);
        } else if (k == K_ESC) {
            return false;
        } else if (k == K_ENT && game == G_PAUSE) {
            game = G_RUN;
            next_t = mono_s() + 0.5;
        } else if (k == K_ENT) {
            extra_start(app);
        }
        return true;
    }
    if (app == X_RACER) /* steering and PTT are read as held keys */
        return k == K_HASH ? racer_press(RP_MUSIC) : k == K_2 || k == K_UP ? racer_press(RP_SHELL)
               : k == K_5 ? racer_press(RP_LIGHT) : k == K_0 ? racer_press(RP_OIL) : k == K_8 || k == K_DOWN ? racer_press(RP_DOWN) : k == K_ENT ? racer_press(RP_ENT) : k == K_ESC ? racer_press(RP_ESC)
               : k == K_LEFT || k == K_4 ? racer_press(RP_LEFT) : k == K_RIGHT || k == K_6 ? racer_press(RP_RIGHT) : true;
    if (k == K_ESC)
        return false;
    if (app == X_CPU) {
        if (k == K_ENT && C.stage > 1)
            cpu_start();
        return true;
    }
    if (app == X_M33) {
        if (k == K_ENT && atomic_load(&K.done))
            m33_start();
        return true;
    }
    if (app == X_MEM) {
        if (k == K_ENT && atomic_load(&M.at) == M_N)
            mem_start();
        return true;
    }
    if (!T.on) {
        if (k == K_ENT)
            stress_start();
        return true;
    }
    int go = k == K_RIGHT || k == K_DOWN ? 1 : k == K_LEFT || k == K_UP ? SCENES - 1 : 0;
    if (go)
        T.scene = (T.scene + go) % SCENES;
    else if (k >= K_1 && k < K_1 + R3_SCENES)
        T.scene = (T.scene >= R3_SCENES ? R3_SCENES : 0) + (int)(k - K_1);
    else if (k == K_HASH) /* with and without antialiasing */
        T.scene = (T.scene + R3_SCENES) % SCENES;
    else if (k != K_ENT)
        return true;
    T.fixed = k != K_ENT; /* ENT: all of them in turn again */
    T.scene_t = mono_s();
    T.ms = 0;
    return true;
}

const void *extra_frame(void)
{
    switch (app) {
    case X_BLOCKS: blocks_draw(); break;
    case X_SNAKE: snake_draw(); break;
    case X_CPU: cpu_draw(); break;
    case X_M33: m33_draw(); break;
    case X_RACER: {
        static double last;
        const double t = mono_s();
        const struct racer_held h = { key_held(K_LEFT) || key_held(K_4), key_held(K_RIGHT) || key_held(K_6),
                                      key_held(K_DOWN) || key_held(K_8), key_held(K_PTT) };
        racer_frame(t - last, &h, &fb[0][0]);
        last = t;
        break;
    }
    case X_MEM: mem_draw(); break;
    case X_STRESS: stress_draw(); break;
    }
    return fb;
}

int extra_fps(void)
{
    return app == X_CPU || app == X_MEM || app == X_M33 ? 4 : app == X_STRESS ? 60 : 30;
}

bool extra_awake(void)
{
    return app == X_CPU ? C.stage < 2 : app == X_M33 ? !atomic_load(&K.done) : app == X_RACER ? racer_awake() : app == X_MEM ? atomic_load(&M.at) < M_N : app == X_STRESS ? T.on : game == G_RUN;
}
