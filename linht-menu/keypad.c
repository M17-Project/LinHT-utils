/* SPDX-License-Identifier: GPL-3.0-or-later */
/* keypad.c: the LinHT keypad (evdev), apart from menu.c because the KEY_
 * names of linux/input.h clash with those of raylib.h. */
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "keypad.h"

#define KEYPAD_NAME "matrix-keypad"

static double now_s(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int kfd = -1;
static bool side_down;
static double kfd_retry;

/*
 * The keypad (matrix-keypad) has no autorepeat of its own: an arrow held
 * down is repeated here, after HOLD_DELAY every HOLD_PERIOD, faster the
 * longer it is held (1.5 times after 2 s, 2 after 4 s, 3 after 7 s). A slow frame
 * of the menu catches up, but by 0.2 s at most: no burst of steps.
 */
#define HOLD_DELAY 0.4
#define HOLD_PERIOD 0.1
static int held = -1; /* the code of the arrow held down, -1 none */
static enum key held_key;
static double next_rep, held_since;

static bool down[256];
static bool locked; /* key_lock() */

/* * acts when it is let go, or once after STAR_LONG_S held (K_STAR_LONG) */
#define STAR_LONG_S 1.5
static double star_since; /* 0: * is up */
static bool star_long;    /* K_STAR_LONG was sent for this press */

void key_lock(bool on)
{
    locked = on;
}

static enum key arrow(int code)
{
    switch (code) {
    case KEY_UP: return K_UP;
    case KEY_DOWN: return K_DOWN;
    case KEY_LEFT: return K_LEFT;
    case KEY_RIGHT: return K_RIGHT;
    default: return K_NONE;
    }
}

/* By the name of the device, not by /dev/input/keypad: at boot udev makes
 * that link about 1.2 s after the driver is there, and the menu is on the
 * screen before it. */
bool key_open(void)
{
    if (kfd >= 0)
        return true;
    if (now_s() < kfd_retry)
        return false;
    kfd_retry = now_s() + 0.1;
    for (int i = 0; i < 16; i++) {
        char p[32], name[64] = "";

        snprintf(p, sizeof(p), "/dev/input/event%d", i);
        int fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) > 0 && !strcmp(name, KEYPAD_NAME)) {
            kfd = fd;
            return true;
        }
        close(fd);
    }
    return false;
}

bool key_held(enum key k)
{
    if (locked)
        return false;
    switch (k) {
    case K_UP: return down[KEY_UP];
    case K_DOWN: return down[KEY_DOWN];
    case K_LEFT: return down[KEY_LEFT];
    case K_RIGHT: return down[KEY_RIGHT];
    case K_PTT: return down[KEY_P];
    case K_ENT: return down[KEY_ENTER];
    default: return k >= K_1 && k <= K_9 && down[KEY_1 + (k - K_1)];
    }
}

enum key key_read(void)
{
    struct input_event ev;

    if (!key_open())
        return K_NONE;
    while (read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        if (ev.type != EV_KEY)
            continue;
        if (ev.code < 256 && ev.value != 2)
            down[ev.code] = ev.value;
        if (ev.code == KEY_P && ev.value != 2)
            return ev.value ? K_PTT : K_PTT_UP;
        if (ev.code == KEY_O && ev.value != 2) { /* the button below PTT */
            side_down = ev.value;
            return ev.value ? K_SIDE : K_SIDE_UP;
        }
        if (ev.code == KEY_UP && side_down) {
            if (ev.value == 1) {
                held = -1;
                return K_SHOT;
            }
            continue;
        }
        if (ev.value == 0 && ev.code == held)
            held = -1;
        if (ev.code == KEY_KPASTERISK) {
            if (ev.value == 1) {
                held = -1; /* another key ends the repeat */
                star_since = now_s();
                star_long = false;
            } else if (ev.value == 0 && star_since > 0) {
                const bool short_press = !star_long;
                star_since = 0;
                if (short_press)
                    return K_STAR;
            }
            continue;
        }
        if (ev.value == 0 && ev.code == KEY_BACKSLASH)
            return K_HASH_UP;
        if (ev.value != 1)
            continue;
        if (arrow(ev.code) != K_NONE) {
            held = ev.code;
            held_key = arrow(ev.code);
            held_since = now_s();
            next_rep = held_since + HOLD_DELAY;
            return held_key;
        }
        held = -1; /* another key ends the repeat */
        switch (ev.code) {
        case KEY_ENTER: return K_ENT;
        case KEY_ESC: return K_ESC;
        case KEY_BACKSLASH: return K_HASH;
        case KEY_0: return K_0;
        case KEY_1: case KEY_2: case KEY_3: case KEY_4: case KEY_5:
        case KEY_6: case KEY_7: case KEY_8: case KEY_9:
            return (enum key)(K_1 + (ev.code - KEY_1));
        default:
            break;
        }
    }
    if (errno != EAGAIN && errno != EINTR) {
        close(kfd);
        kfd = -1;
        memset(down, 0, sizeof(down));
        held = -1;
        side_down = false;
        return K_NONE;
    }
    if (star_since > 0 && !star_long && now_s() - star_since >= STAR_LONG_S) {
        star_long = true;
        return K_STAR_LONG;
    }
    if (held >= 0 && now_s() >= next_rep) {
        double t = now_s(), for_s = t - held_since;
        if (t - next_rep > 0.2)
            next_rep = t - 0.2;
        next_rep += for_s > 7 ? HOLD_PERIOD / 3 : for_s > 4 ? HOLD_PERIOD / 2
                  : for_s > 2 ? HOLD_PERIOD / 1.5 : HOLD_PERIOD;
        return held_key;
    }
    return K_NONE;
}

