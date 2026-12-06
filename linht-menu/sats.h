/* SPDX-License-Identifier: GPL-3.0-or-later */
/* linht-menu: satellite passes and Doppler, with libpredict */
#ifndef LINHT_SATS_H
#define LINHT_SATS_H

#include <stdbool.h>
#include <time.h>
#include <predict/predict.h>

#define SATS_LIST "/usr/share/linht/sats.yaml"
#define SATS_TLE "/var/lib/linht/tle.txt"
#define SATS_MAX 32

struct sat {
    char name[16];
    int norad;
    long down, up;  /* Hz, 0 when there is none */
    char mode[8];   /* of the downlink: FM, USB, LSB */
    predict_orbital_elements_t *el; /* NULL without a TLE */
    double epoch;   /* of the TLE, Unix time */
    /* the next pass, or the one going on */
    time_t aos, los;
    double max_el;  /* degrees */
    bool pass;      /* a pass was found within two days */
};

struct sat_look {
    double az, el;     /* degrees */
    double range;      /* km */
    double rate;       /* km/s, positive when it goes away */
    double doppler;    /* Hz, add it to the downlink */
};

extern struct sat sats[SATS_MAX];
extern int sats_n;

/* the list and the TLEs; returns the satellites read, -1 without a list */
int sats_load(void);
void sats_free(void);
/* the next pass of each from now on, order[] by AOS, returns how many */
int sats_passes(double lat, double lon, double alt_m, time_t now, int order[SATS_MAX]);
/* the Sun (moon false) or the Moon at now, azimuth and elevation in degrees */
bool sats_body(double lat, double lon, double alt_m, time_t now, bool moon, double *az, double *el);
/* where it is now, seen from there */
bool sats_look(int i, double lat, double lon, double alt_m, time_t now, struct sat_look *l);

#endif
