/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-menu: satellite passes and Doppler.
 *
 * The satellites and their frequencies come from /usr/share/linht/sats.yaml
 * (a list of name, norad, downlink, uplink, mode), the orbits from TLEs in
 * /var/lib/linht/tle.txt (three lines each, as CelesTrak gives them; copied
 * there, or fetched by linht-tle-fetch). A satellite is matched to its TLE
 * by the NORAD number.
 */
#include "sats.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

struct sat sats[SATS_MAX];
int sats_n;

/*
 * libpredict's time: days since 1979-12-31 00:00 UTC. Its own conversions
 * (predict_to_julian, predict_from_julian, 3.0.0) go through mktime() and
 * the local time zone, an hour off in zones whose offset changed since
 * 1979, so they are done here.
 */
#define JULIAN_START 315446400.0

static predict_julian_date_t to_julian(time_t t)
{
    return (predict_julian_date_t)((t - JULIAN_START) / 86400.0);
}

static time_t from_julian(predict_julian_date_t j)
{
    return (time_t)llround(j * 86400.0 + JULIAN_START);
}

static void trim(char *s)
{
    size_t n;
    char *h = strchr(s, '#');

    /* a comment, outside quotes */
    if (h && !(strchr(s, '"') && strchr(s, '"') < h && strchr(strchr(s, '"') + 1, '"') > h))
        *h = '\0';
    n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == '\t'))
        s[--n] = '\0';
    if (n >= 2 && (s[0] == '"' || s[0] == '\'') && s[n - 1] == s[0]) {
        memmove(s, s + 1, n - 2);
        s[n - 2] = '\0';
    }
}

/* "  - name: ISS" starts an entry, "    key: value" lines fill it */
static int load_list(void)
{
    FILE *f = fopen(SATS_LIST, "r");
    char line[160];
    struct sat *s = NULL;

    if (!f)
        return -1;
    sats_n = 0;
    while (fgets(line, sizeof(line), f)) {
        char *k = line, *v;

        while (*k == ' ')
            k++;
        if (*k == '-') {
            if (sats_n == SATS_MAX)
                break;
            s = &sats[sats_n++];
            memset(s, 0, sizeof(*s));
            snprintf(s->mode, sizeof(s->mode), "FM");
            k++;
            while (*k == ' ')
                k++;
        }
        v = strchr(k, ':');
        if (!s || !v || *k == '#')
            continue;
        *v++ = '\0';
        while (*v == ' ')
            v++;
        trim(v);
        if (!strcmp(k, "name"))
            snprintf(s->name, sizeof(s->name), "%.15s", v);
        else if (!strcmp(k, "norad"))
            s->norad = atoi(v);
        else if (!strcmp(k, "downlink"))
            s->down = atol(v);
        else if (!strcmp(k, "uplink"))
            s->up = atol(v);
        else if (!strcmp(k, "mode"))
            snprintf(s->mode, sizeof(s->mode), "%.7s", v);
    }
    fclose(f);
    return sats_n;
}

/* Unix time of a TLE epoch: two digit year, day of the year with fraction */
static double epoch_unix(int yy, double day)
{
    int y = yy < 57 ? 2000 + yy : 1900 + yy;
    long days = 0;

    for (int i = 1970; i < y; i++)
        days += (i % 4 == 0 && (i % 100 || i % 400 == 0)) ? 366 : 365;
    return (days + day - 1) * 86400.0;
}

static void load_tle(void)
{
    FILE *f = fopen(SATS_TLE, "r");
    char a[96] = "", b[96] = "", c[96] = "";

    if (!f)
        return;
    /* name, line 1, line 2: line 1 starts with "1 ", line 2 with "2 " */
    while (fgets(c, sizeof(c), f)) {
        trim(c);
        if (c[0] == '2' && c[1] == ' ' && b[0] == '1' && b[1] == ' ') {
            int norad = atoi(b + 2);
            for (int i = 0; i < sats_n; i++) {
                if (sats[i].norad != norad || sats[i].el)
                    continue;
                sats[i].el = predict_parse_tle(b, c);
                if (sats[i].el)
                    sats[i].epoch = epoch_unix(sats[i].el->epoch_year, sats[i].el->epoch_day);
            }
        }
        memcpy(a, b, sizeof(a));
        memcpy(b, c, sizeof(b));
    }
    (void)a;
    fclose(f);
}

void sats_free(void)
{
    for (int i = 0; i < sats_n; i++)
        if (sats[i].el)
            predict_destroy_orbital_elements(sats[i].el);
    sats_n = 0;
}

int sats_load(void)
{
    sats_free();
    if (load_list() < 0)
        return -1;
    load_tle();
    return sats_n;
}

static predict_observer_t *observer(double lat, double lon, double alt_m)
{
    return predict_create_observer("LinHT", lat * M_PI / 180, lon * M_PI / 180, alt_m);
}

/* the elevation of a satellite at t, radians */
static double elev(predict_observer_t *o, predict_orbital_elements_t *el, predict_julian_date_t t)
{
    struct predict_position p;
    struct predict_observation ob;

    predict_orbit(el, &p, t);
    predict_observe_orbit(o, &p, &ob);
    return ob.elevation;
}

/* the AOS of a pass going on at t: back in 10 s steps to below the
 * horizon (an hour at most), then halved down to a second */
static predict_julian_date_t aos_before(predict_observer_t *o, predict_orbital_elements_t *el,
                                        predict_julian_date_t t)
{
    const double s10 = 10.0 / 86400, s1 = 1.0 / 86400;
    predict_julian_date_t up = t, down = t;

    for (int i = 0; i < 360; i++) {
        down = up - s10;
        if (elev(o, el, down) <= 0)
            break;
        up = down;
    }
    while (up - down > s1) {
        predict_julian_date_t m = (up + down) / 2;
        if (elev(o, el, m) > 0)
            up = m;
        else
            down = m;
    }
    return up;
}

bool sats_body(double lat, double lon, double alt_m, time_t now, bool moon, double *az, double *el)
{
    predict_observer_t *o = observer(lat, lon, alt_m);
    struct predict_observation ob;

    if (!o)
        return false;
    if (moon)
        predict_observe_moon(o, to_julian(now), &ob);
    else
        predict_observe_sun(o, to_julian(now), &ob);
    predict_destroy_observer(o);
    *az = ob.azimuth * 180 / M_PI;
    *el = ob.elevation * 180 / M_PI;
    return true;
}

int sats_passes(double lat, double lon, double alt_m, time_t now, int order[SATS_MAX])
{
    predict_observer_t *o = observer(lat, lon, alt_m);
    predict_julian_date_t t = to_julian(now);
    int n = 0;

    if (!o)
        return 0;
    for (int i = 0; i < sats_n; i++) {
        struct sat *s = &sats[i];
        struct predict_position p;
        struct predict_observation ob, aos, los, top;

        s->pass = false;
        if (!s->el || predict_is_geosynchronous(s->el) || !predict_aos_happens(s->el, o->latitude))
            continue;
        predict_orbit(s->el, &p, t);
        predict_observe_orbit(o, &p, &ob);
        if (ob.elevation > 0) { /* going on: from its real AOS to its LOS */
            aos.time = aos_before(o, s->el, t);
            los = predict_next_los(o, s->el, t);
        } else {
            aos = predict_next_aos(o, s->el, t);
            los = predict_next_los(o, s->el, aos.time);
        }
        if (aos.time - t > 2.0) /* more than two days ahead */
            continue;
        top = predict_at_max_elevation(o, s->el, aos.time);
        s->aos = from_julian(aos.time);
        s->los = from_julian(los.time);
        s->max_el = top.elevation * 180 / M_PI;
        s->pass = true;
        order[n++] = i;
    }
    predict_destroy_observer(o);
    /* by AOS */
    for (int a = 1; a < n; a++)
        for (int b = a; b > 0 && sats[order[b]].aos < sats[order[b - 1]].aos; b--) {
            int x = order[b];
            order[b] = order[b - 1];
            order[b - 1] = x;
        }
    return n;
}

bool sats_look(int i, double lat, double lon, double alt_m, time_t now, struct sat_look *l)
{
    predict_observer_t *o;
    struct predict_position p;
    struct predict_observation ob;

    if (i < 0 || i >= sats_n || !sats[i].el || !(o = observer(lat, lon, alt_m)))
        return false;
    predict_orbit(sats[i].el, &p, to_julian(now));
    predict_observe_orbit(o, &p, &ob);
    l->az = ob.azimuth * 180 / M_PI;
    l->el = ob.elevation * 180 / M_PI;
    l->range = ob.range;
    l->rate = ob.range_rate;
    l->doppler = sats[i].down ? predict_doppler_shift(&ob, (double)sats[i].down) : 0;
    predict_destroy_observer(o);
    return true;
}
