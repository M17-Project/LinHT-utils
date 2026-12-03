/* SPDX-License-Identifier: GPL-3.0-or-later */
/* keypad.c: the LinHT keypad (evdev), apart from menu.c because the KEY_
 * names of linux/input.h clash with those of raylib.h. */
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdbool.h>
#include <time.h>
#include <unistd.h>

#include "keypad.h"

#define KEYPAD "/dev/input/keypad"

static double now_s(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int kfd = -1;
static double kfd_retry;

enum key key_read(void)
{
    struct input_event ev;

    if (kfd < 0) {
        if (now_s() < kfd_retry)
            return K_NONE;
        kfd = open(KEYPAD, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (kfd < 0) {
            kfd_retry = now_s() + 1.0;
            return K_NONE;
        }
    }
    while (read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        if (ev.type != EV_KEY)
            continue;
        if (ev.code == KEY_P && ev.value != 2)
            return ev.value ? K_PTT : K_PTT_UP;
        bool rep_ok = ev.code == KEY_UP || ev.code == KEY_DOWN;
        if (!(ev.value == 1 || (ev.value == 2 && rep_ok)))
            continue;
        switch (ev.code) {
        case KEY_UP: return K_UP;
        case KEY_DOWN: return K_DOWN;
        case KEY_LEFT: return K_LEFT;
        case KEY_RIGHT: return K_RIGHT;
        case KEY_ENTER: return K_ENT;
        case KEY_ESC: return K_ESC;
        case KEY_KPASTERISK: return K_STAR;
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
    }
    return K_NONE;
}

