/* SPDX-License-Identifier: GPL-2.0-or-later */
/* keypad.c: the keys of the LinHT, presses and releases */
#include "port.h"

#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int fd = -1;

bool keypad_open(void)
{
    for (int i = 0; i < 16; i++) {
        char p[32], name[64] = "";

        snprintf(p, sizeof(p), "/dev/input/event%d", i);
        fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) > 0 && !strcmp(name, "matrix-keypad"))
            return true;
        close(fd);
    }
    fd = -1;
    return false;
}

enum pad keypad_read(bool *down)
{
    struct input_event ev;

    while (fd >= 0 && read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        if (ev.type != EV_KEY || ev.value == 2)
            continue;
        *down = ev.value;
        switch (ev.code) {
        case KEY_UP: return P_UP;
        case KEY_DOWN: return P_DOWN;
        case KEY_LEFT: return P_LEFT;
        case KEY_RIGHT: return P_RIGHT;
        case KEY_P: return P_PTT;
        case KEY_O: return P_SIDE;
        case KEY_ENTER: return P_ENT;
        case KEY_ESC: return P_ESC;
        case KEY_KPASTERISK: return P_STAR;
        case KEY_BACKSLASH: return P_HASH;
        case KEY_0: return P_0;
        case KEY_1: case KEY_2: case KEY_3: case KEY_4: case KEY_5:
        case KEY_6: case KEY_7: case KEY_8: case KEY_9:
            return (enum pad)(P_0 + 1 + (ev.code - KEY_1));
        default: break;
        }
    }
    return P_NONE;
}
