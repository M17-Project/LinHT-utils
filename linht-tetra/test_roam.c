/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_roam: tetra_roam.h against a simulated network. Cells are carriers
 * with a level; the simulated radio is locked and decodes where a cell is
 * above LOCK_DB, needs LOCK_TICKS blocks after a move to lock, and measures
 * the level of the carrier it visits. Made-up frequencies.
 */
#include <stdio.h>

#include "tetra_roam.h"

#define TICK_MS 8 /* a block of samples */
#define LOCK_DB -110.0f
#define LOCK_TICKS 40
#define NOISE_DB -125.0f

struct cell {
    uint32_t hz, main_hz; /* main_hz: of its cell (a secondary carrier: another) */
    float db;
};

static struct cell cells[8];
static int ncells;
static int fails;

static const struct cell *at(uint32_t hz)
{
    for (int i = 0; i < ncells; i++)
        if (roam_same(cells[i].hz, hz))
            return &cells[i];
    return NULL;
}

static float level(uint32_t hz)
{
    const struct cell *c = at(hz);
    return c ? c->db : NOISE_DB;
}

struct run {
    struct roam r;
    int64_t now;
    int since_move;  /* ticks since the last move */
    int probes, tunes;
    const char *why; /* of the last move */
};

/* ms of the simulated radio, busy: a call is on */
static void sim(struct run *u, int ms, bool busy)
{
    for (int t = 0; t < ms; t += TICK_MS) {
        const struct cell *c = at(u->r.rx_hz);
        bool locked = c && c->db > LOCK_DB && u->since_move >= LOCK_TICKS;
        struct roam_step s;

        u->now += TICK_MS;
        u->since_move++;
        if (locked)
            roam_cell(&u->r, 901, 99, c->main_hz);
        if (u->now % 100 < TICK_MS)
            roam_level(&u->r, level(u->r.rx_hz), u->now);
        s = roam_tick(&u->r, u->now, locked, locked, busy);
        if (s.what == ROAM_PROBE) {
            u->probes++;
            roam_probed(&u->r, s.hz, level(s.hz));
        } else if (s.what == ROAM_TUNE) {
            u->tunes++;
            u->why = s.why;
            if (strcmp(s.why, "main") != 0)
                u->since_move = 0; /* reset receiver: synchronise again */
        }
    }
}

static void start(struct run *u, uint32_t home, float weak)
{
    memset(u, 0, sizeof(*u));
    u->now = 1000;
    u->since_move = LOCK_TICKS;
    roam_init(&u->r, home, weak, u->now);
}

static void check(bool ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fails += !ok;
}

static void set(int n, const struct cell *c)
{
    ncells = n;
    memcpy(cells, c, sizeof(cells[0]) * (size_t)n);
}

int main(void)
{
    struct run u;
    const uint32_t A = 391012500u, B = 391512500u, C = 392012500u, A2 = 391112500u;
    uint32_t nb[3] = { B, C, 0 };

    /* 1. the serving cell disappears: to the neighbour that is there */
    set(3, (struct cell[]){ { A, A, -80 }, { B, B, -95 }, { C, C, -130 } });
    start(&u, A, NAN);
    sim(&u, 2000, false);
    roam_neighbours(&u.r, nb, 3);
    sim(&u, 2000, false);
    check(u.probes == 0 && u.tunes == 0, "locked and strong: no probe, no move");
    cells[0].db = -140; /* A gone */
    sim(&u, 8000, false);
    check(u.r.rx_hz == B && u.r.serving_hz == B && u.r.state == R_WATCH, "A lost: on B");
    check(u.why && !strcmp(u.why, "lost"), "the move says lost");

    /* 2. nothing anywhere: through the list, then home, again later */
    set(1, (struct cell[]){ { A, A, -140 } });
    start(&u, A, NAN);
    roam_cell(&u.r, 901, 99, A);
    roam_neighbours(&u.r, nb, 2);
    sim(&u, 20000, false);
    check(u.r.rx_hz == A && u.probes >= 3, "nothing found: measured, back on the configured one");
    cells[0].db = -90; /* A back */
    sim(&u, 15000, false);
    check(u.r.rx_hz == A && u.r.state == R_WATCH, "A back: locked on it again");

    /* 3. weak with a threshold: a neighbour 12 dB stronger, two checks */
    set(2, (struct cell[]){ { A, A, -100 }, { B, B, -88 } });
    start(&u, A, -95);
    roam_cell(&u.r, 901, 99, A);
    roam_neighbours(&u.r, nb, 1);
    sim(&u, ROAM_CHECK_MS + 500, false);
    check(u.r.rx_hz == A && u.probes >= 1, "weak: the first check does not move yet");
    sim(&u, ROAM_CHECK_MS + 500, false);
    check(u.r.rx_hz == B && u.why && !strcmp(u.why, "stronger"), "second check: moved to B");

    /* 4. a neighbour only 3 dB stronger: stay */
    set(2, (struct cell[]){ { A, A, -100 }, { B, B, -97 } });
    start(&u, A, -95);
    roam_cell(&u.r, 901, 99, A);
    roam_neighbours(&u.r, nb, 1);
    sim(&u, 4 * ROAM_CHECK_MS, false);
    check(u.r.rx_hz == A && u.tunes == 0 && u.probes >= 3, "3 dB stronger: no move");

    /* 5. weak during a call: no probe at all */
    set(2, (struct cell[]){ { A, A, -100 }, { B, B, -80 } });
    start(&u, A, -95);
    roam_cell(&u.r, 901, 99, A);
    roam_neighbours(&u.r, nb, 1);
    sim(&u, 4 * ROAM_CHECK_MS, true);
    check(u.probes == 0 && u.tunes == 0, "during a call: no probe, no move");

    /* 6. no threshold: no probe while locked, however weak */
    start(&u, A, NAN);
    roam_cell(&u.r, 901, 99, A);
    roam_neighbours(&u.r, nb, 1);
    sim(&u, 4 * ROAM_CHECK_MS, false);
    check(u.probes == 0 && u.tunes == 0, "no threshold: no probe while locked");

    /* 7. locked on a secondary carrier of the cell: to its main carrier */
    set(2, (struct cell[]){ { A2, A, -85 }, { A, A, -85 } });
    start(&u, A2, NAN);
    sim(&u, 1000, false);
    check(u.r.rx_hz == A && u.why && !strcmp(u.why, "main"), "secondary carrier: to the main one");

    /* 8. another network's neighbours are dropped */
    start(&u, A, NAN);
    roam_cell(&u.r, 901, 99, A);
    roam_neighbours(&u.r, nb, 2);
    roam_cell(&u.r, 901, 98, A);
    check(u.r.nnb == 0, "another network: its old neighbours are dropped");

    printf("%s\n", fails ? "FAILED" : "all right");
    return fails != 0;
}
