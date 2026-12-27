/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * TETRA TMO cell roaming for linht-tetra: keeps the receiver on a cell of
 * the network it listens to, the way a TETRA radio reselects cells. Every
 * cell has its own main carrier and broadcasts the main carriers of its
 * neighbours (D-NWRK-BROADCAST). Header only, independent of the radio and
 * of libtetra, so that it can be tested on its own.
 *
 * - Lost: no lock for ROAM_LOST_MS, or locked but no good block for
 *   ROAM_DEAF_MS. Every known carrier (the neighbours, the last cell, the
 *   configured frequency) is measured, then tried from the strongest down,
 *   ROAM_TRY_MS each, until one locks. After the whole list it waits
 *   ROAM_PAUSE_MS on the configured frequency and starts again.
 * - Weak (only with a threshold, roam_weak_db): while the serving cell's
 *   averaged level is below it, the neighbours are measured every
 *   ROAM_CHECK_MS, and a neighbour ROAM_MARGIN_DB stronger in two checks in
 *   a row is moved to. Not during a call.
 * - On a carrier that is not its cell's main carrier: to the main carrier,
 *   not during a call.
 *
 * The caller does the steps roam_tick() returns: ROAM_PROBE, a short visit
 * to a frequency to measure its level (then back, roam_probed()), and
 * ROAM_TUNE, a move to another cell: for "lost" and "stronger" the caller
 * resets the receiver, which then synchronises again ("main" is the same
 * cell, its timing stays). Times are milliseconds of a monotonic clock.
 */
#ifndef TETRA_ROAM_H
#define TETRA_ROAM_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define ROAM_MAX 16          /* carriers kept: neighbours and the cells seen */
#define ROAM_LOST_MS 2500    /* no lock this long: search */
#define ROAM_DEAF_MS 1000    /* locked, no good block this long: search */
#define ROAM_TRY_MS 3000     /* a candidate's time to lock */
#define ROAM_PAUSE_MS 10000  /* after a whole list without a lock */
#define ROAM_CHECK_MS 3000   /* neighbours measured this often while weak */
#define ROAM_MARGIN_DB 6.0f  /* a neighbour this much stronger is moved to */
#define ROAM_AVERAGE_MS 2000 /* time constant of the serving level */
#define ROAM_SAME_HZ 12500u  /* closer than this: the same carrier */

enum roam_what { ROAM_NONE, ROAM_PROBE, ROAM_TUNE };

struct roam_step {
    enum roam_what what;
    uint32_t hz;
    const char *why; /* ROAM_TUNE: "lost", "stronger" or "main" */
};

struct roam {
    uint32_t home_hz;     /* configured: the last resort */
    uint32_t serving_hz;  /* the main carrier of the cell listened to */
    uint32_t rx_hz;       /* where the radio listens now */
    float weak_db;        /* NAN: no measuring while locked */
    uint16_t mcc, mnc;    /* the network, once a cell was seen */
    bool have_net;
    uint32_t nb[ROAM_MAX]; /* neighbours of the serving cell */
    int nnb;
    float avg_db;
    bool have_avg;
    int64_t last_lock, last_good, last_level, last_check;
    uint32_t better_hz; /* stronger in the last check, 0 none */
    /* a search: the candidates, strongest first */
    enum { R_WATCH, R_MEASURE, R_TRY, R_PAUSE } state;
    uint32_t cand[ROAM_MAX + 2];
    float cand_db[ROAM_MAX + 2];
    int ncand, next;
    bool check; /* R_MEASURE for a weak check, not a search */
    int64_t until;
};

static inline bool roam_same(uint32_t a, uint32_t b)
{
    return (a > b ? a - b : b - a) < ROAM_SAME_HZ;
}

static inline void roam_init(struct roam *r, uint32_t home_hz, float weak_db, int64_t now)
{
    memset(r, 0, sizeof(*r));
    r->home_hz = r->serving_hz = r->rx_hz = home_hz;
    r->weak_db = weak_db;
    r->last_lock = r->last_good = r->last_check = now;
    r->state = R_WATCH;
}

/* the serving cell's network (SYNC/SYSINFO), and its main carrier, 0 unknown */
static inline void roam_cell(struct roam *r, uint16_t mcc, uint16_t mnc, uint32_t main_hz)
{
    if (r->have_net && (r->mcc != mcc || r->mnc != mnc))
        r->nnb = 0; /* another network: its neighbours are not ours */
    r->mcc = mcc;
    r->mnc = mnc;
    r->have_net = true;
    if (main_hz)
        r->serving_hz = main_hz;
}

/* the neighbours of the serving cell from D-NWRK-BROADCAST: their
 * frequencies, 0 for one whose band is not known */
static inline void roam_neighbours(struct roam *r, const uint32_t *hz, int n)
{
    r->nnb = 0;
    for (int i = 0; i < n && r->nnb < ROAM_MAX; i++)
        if (hz[i] && !roam_same(hz[i], r->serving_hz))
            r->nb[r->nnb++] = hz[i];
}

/* the level of the carrier listened to, dB, every 100 ms or so */
static inline void roam_level(struct roam *r, float db, int64_t now)
{
    if (!r->have_avg) {
        r->avg_db = db;
        r->have_avg = true;
    } else {
        float a = (float)(now - r->last_level) / ROAM_AVERAGE_MS;
        r->avg_db += (a > 1 ? 1 : a) * (db - r->avg_db);
    }
    r->last_level = now;
}

/* the radio now listens to hz (a move of the caller's own, a call followed) */
static inline void roam_tuned(struct roam *r, uint32_t hz)
{
    r->rx_hz = hz;
}

static inline void roam_add(struct roam *r, uint32_t hz)
{
    if (!hz || r->ncand >= ROAM_MAX + 2)
        return;
    for (int i = 0; i < r->ncand; i++)
        if (roam_same(r->cand[i], hz))
            return;
    r->cand[r->ncand] = hz;
    r->cand_db[r->ncand++] = -INFINITY;
}

/* start measuring: the neighbours, for a search also the last cell and home */
static inline void roam_measure(struct roam *r, bool check)
{
    r->ncand = r->next = 0;
    r->check = check;
    for (int i = 0; i < r->nnb; i++)
        roam_add(r, r->nb[i]);
    if (!check) {
        roam_add(r, r->serving_hz);
        roam_add(r, r->home_hz);
    }
    r->state = R_MEASURE;
}

static inline struct roam_step roam_tune(struct roam *r, uint32_t hz, const char *why)
{
    r->rx_hz = hz;
    return (struct roam_step){ ROAM_TUNE, hz, why };
}

/*
 * Once per block of samples. locked: the receiver is synchronised, good: a
 * block passed its CRC since the last call, busy: a call is on (followed or
 * heard). Returns what the caller does now.
 */
static inline struct roam_step roam_tick(struct roam *r, int64_t now, bool locked, bool good,
                                         bool busy)
{
    const struct roam_step none = { ROAM_NONE, 0, NULL };

    if (locked)
        r->last_lock = now;
    if (good)
        r->last_good = now;
    switch (r->state) {
    case R_WATCH:
        if (busy) {
            r->last_check = now;
            return none;
        }
        if (now - r->last_lock >= ROAM_LOST_MS ||
            (locked && now - r->last_good >= ROAM_DEAF_MS)) {
            roam_measure(r, false);
            break;
        }
        if (locked && !roam_same(r->rx_hz, r->serving_hz))
            return roam_tune(r, r->serving_hz, "main");
        if (locked && r->have_avg && !isnan(r->weak_db) && r->avg_db < r->weak_db &&
            r->nnb && now - r->last_check >= ROAM_CHECK_MS) {
            r->last_check = now;
            roam_measure(r, true);
            break;
        }
        if (!r->have_avg || isnan(r->weak_db) || r->avg_db >= r->weak_db)
            r->better_hz = 0;
        return none;
    case R_TRY:
        if (locked && good) { /* the caller reset the receiver at the move */
            /* this one: its SYSINFO names the main carrier (roam_cell) */
            r->serving_hz = r->rx_hz;
            r->state = R_WATCH;
            r->last_check = now;
            return none;
        }
        if (now < r->until)
            return none;
        if (r->next < r->ncand && r->cand_db[r->next] > -INFINITY) {
            r->until = now + ROAM_TRY_MS;
            return roam_tune(r, r->cand[r->next++], "lost");
        }
        r->state = R_PAUSE;
        r->until = now + ROAM_PAUSE_MS;
        return roam_tune(r, r->home_hz, "lost");
    case R_PAUSE:
        if (locked && good) {
            r->serving_hz = r->rx_hz;
            r->state = R_WATCH;
            return none;
        }
        if (now >= r->until) {
            r->last_lock = r->last_good = now - ROAM_LOST_MS; /* search again */
            r->state = R_WATCH;
        }
        return none;
    case R_MEASURE:
        break;
    }
    /* R_MEASURE: the next carrier to visit, then the decision */
    if (r->next < r->ncand)
        return (struct roam_step){ ROAM_PROBE, r->cand[r->next++], NULL };
    /* strongest first (a few entries: insertion sort) */
    for (int i = 1; i < r->ncand; i++)
        for (int j = i; j > 0 && r->cand_db[j] > r->cand_db[j - 1]; j--) {
            uint32_t h = r->cand[j];
            float d = r->cand_db[j];
            r->cand[j] = r->cand[j - 1];
            r->cand_db[j] = r->cand_db[j - 1];
            r->cand[j - 1] = h;
            r->cand_db[j - 1] = d;
        }
    if (r->check) {
        uint32_t best = r->ncand && r->cand_db[0] >= r->avg_db + ROAM_MARGIN_DB ? r->cand[0] : 0;
        r->state = R_WATCH;
        if (best && roam_same(best, r->better_hz)) {
            r->better_hz = 0;
            r->serving_hz = best;
            r->have_avg = false;
            return roam_tune(r, best, "stronger");
        }
        r->better_hz = best;
        return none;
    }
    r->next = 0;
    r->until = now;
    r->state = R_TRY;
    return none;
}

/* the level measured at hz on a ROAM_PROBE, dB as roam_level() */
static inline void roam_probed(struct roam *r, uint32_t hz, float db)
{
    for (int i = 0; i < r->ncand; i++)
        if (r->cand[i] == hz)
            r->cand_db[i] = db;
}

#endif
