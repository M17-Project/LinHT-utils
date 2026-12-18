/* SPDX-License-Identifier: GPL-3.0-or-later */
/* linht-menu: FART, the IP packet network, with its own screen */
#ifndef LINHT_FART_H
#define LINHT_FART_H

#include <stdbool.h>

#define FART_BIN "/usr/bin/fartd"
#define FART_UI_BIN "/usr/bin/fart-field-ui"
#define FART_PROFILES 15
#define FART_HZ_MIN 430000000L /* what its RF helper allows, with the */
#define FART_HZ_MAX 440000000L /* bandwidth of the profile inside */
#define FART_LEVELS 5

struct fart_set {
    long hz;
    int profile; /* 1..FART_PROFILES */
    int level;   /* 0..FART_LEVELS - 1: 50, 100, 500 mW, 1, 2 W */
};

/* Write the configuration and start FART's field UI. systemd then ends the
 * menu, and starts it again after the UI. first: for the first start, later
 * the settings are those of the UI. False: not started, why says why. */
bool fart_start(const char *call, double ppm, const struct fart_set *first, const char **why);

#endif
