/* SPDX-License-Identifier: GPL-3.0-or-later */
/* linht-menu: FART, the IP packet network (fartd as linht-fart.service) */
#ifndef LINHT_FART_H
#define LINHT_FART_H

#include <stdbool.h>

#define FART_BIN "/usr/bin/fartd"
#define FART_PROFILES 15 /* that the menu knows, fart.profiles: that fartd has */
#define FART_NB_MAX 32
#define FART_HZ_MIN 430000000L /* what its RF helper allows, with the */
#define FART_HZ_MAX 440000000L /* bandwidth of the profile inside */

struct fart_set {
    long hz;
    int profile; /* 1..FART_PROFILES */
    int level;   /* into fart_level[] */
};

/* the calibrated power levels of FART's configuration, its index and name */
struct fart_lev {
    int index;
    const char *name;
};
#define FART_LEVELS 5
extern const struct fart_lev fart_level[FART_LEVELS];

struct fart_prof {
    const char *name; /* modulation and code rate */
    int khz;          /* channel */
    int kbps;         /* payload of one busy link */
};
extern const struct fart_prof fart_prof[FART_PROFILES + 1]; /* [0] unused */

struct fart_nb {
    char call[12], ip[20];
    float snr;    /* dB, NAN unknown */
    int age;      /* s since it was heard */
};

struct fart_state {
    bool on;      /* started by the menu */
    bool stopping; /* it says goodbye on the air, 3 s */
    bool up;      /* fartd answers */
    bool failed;  /* the service has ended by itself */
    bool tx;      /* the transmitter is allowed */
    bool air;     /* a burst right now */
    bool no_power; /* this radio cannot transmit at the level */
    char inhibit[20], ip[20];
    int profile;
    int profiles; /* 1 to this one, 0 not known yet */
    long hz;
    float rx_kbps, tx_kbps; /* on radio0, since the last poll */
    int n;
    struct fart_nb nb[FART_NB_MAX];
};
extern struct fart_state fart;

/* set s to what the profile allows at the edges of the band */
void fart_clamp(struct fart_set *s);
/* start it, receiving only: the transmitter waits for fart_tx() */
bool fart_start(const char *call, double ppm, const struct fart_set *s);
/* end it: without wait fart_poll() clears fart.on when it has ended */
void fart_stop(bool wait);
/* once a second, more often while it stops */
void fart_poll(void);
bool fart_tx(bool on);
/* new settings while it runs */
bool fart_apply(const char *call, double ppm, const struct fart_set *s);

#endif
