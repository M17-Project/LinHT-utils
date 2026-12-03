/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "slots.h"

#include <string.h>
#include <tetra/tetra_coding.h>
#include <tetra/tetra_tx.h>

#define TCH_TN 2 /* TMO traffic timeslot */
#define USAGE 4  /* TMO usage marker */

enum { ST_SETUP, ST_TALK, ST_CEASED, ST_RESERVE, ST_DONE };
/* DMO message types */
enum { DM_RESERVED = 0, DM_SETUP = 8, DM_OCCUPIED = 13, DM_TX_CEASED = 15 };

static void put(uint8_t *b, unsigned *pos, uint32_t v, unsigned n)
{
    while (n--)
        b[(*pos)++] = (v >> n) & 1;
}

void slots_init(struct slots *s, const struct slots_cfg *c, speech_cb cb,
                void *user)
{
    /* offset field: 0, +6.25, -6.25, +12.5 kHz */
    static const int off[4] = { 0, 6250, -6250, 12500 };
    long best = 1000000;

    memset(s, 0, sizeof(*s));
    s->c = *c;
    s->cb = cb;
    s->user = user;
    s->tn = s->fn = s->mn = 1;
    /* TMO starts with the sync burst of frame 18 */
    if (!c->dmo)
        s->fn = 18;
    s->state = ST_SETUP;
    s->band = (uint8_t)(c->freq / 100000000);
    for (unsigned i = 0; i < 4; i++) {
        long rel = (long)(c->freq % 100000000) - off[i];
        long n = (rel + 12500) / 25000;
        long err = rel - n * 25000;

        if (err < 0)
            err = -err;
        if (n >= 0 && n < 4096 && err < best) {
            best = err;
            s->carrier = (uint16_t)n;
            s->offset = (uint8_t)i;
        }
    }
}

void slots_stop(struct slots *s)
{
    s->stop = true;
}

static void speech_slot(struct slots *s, uint8_t t4[432])
{
    uint8_t a[SPEECH_BITS], b[SPEECH_BITS];

    s->cb(s->user, a);
    s->cb(s->user, b);
    tetra_speech_encode_slot(a, b, t4);
}

/* ---- TMO downlink ---------------------------------------------------- */

static void null_block(uint8_t t1[124])
{
    unsigned pos = 0;

    memset(t1, 0, 124);
    put(t1, &pos, 0, 2); /* MAC-RESOURCE */
    put(t1, &pos, 1, 1); /* fill bits */
    put(t1, &pos, 0, 4);
    put(t1, &pos, 2, 6); /* length: 2 octets */
    put(t1, &pos, 0, 3); /* null PDU */
    put(t1, &pos, 1, 1); /* fill bit */
}

static void tmo_slot(struct slots *s, uint8_t slot[SLOT_BITS])
{
    const struct slots_cfg *c = &s->c;
    const uint32_t sc =
        tetra_scramb_init(tetra_tmo_colour_code(c->mcc, c->mnc, c->cc));
    const bool tch = s->tn == TCH_TN && s->fn != 18;
    uint8_t bb[30], b1[216], b2[216], t5[432], t1[124];

    tetra_encode_aach(tch ? (uint16_t)((1u << 12) | (USAGE << 6)) : 0, sc, bb);
    if (s->fn == 18 && (s->mn + s->tn) % 4 == 3) {
        uint8_t y[60], sb[120];
        unsigned pos = 0;

        put(y, &pos, 1, 4); /* system code */
        put(y, &pos, c->cc, 6);
        put(y, &pos, s->tn - 1u, 2);
        put(y, &pos, s->fn, 5);
        put(y, &pos, s->mn, 6);
        put(y, &pos, 0, 2 + 3 + 1 + 1 + 1);
        put(y, &pos, c->mcc, 10);
        put(y, &pos, c->mnc, 14);
        put(y, &pos, 0, 5);
        tetra_encode_sch(TETRA_SCH_S, y, tetra_scramb_init(0), sb);

        memset(t1, 0, sizeof(t1));
        pos = 0;
        put(t1, &pos, 2, 2); /* broadcast */
        put(t1, &pos, 0, 2); /* SYSINFO */
        put(t1, &pos, s->carrier, 12);
        put(t1, &pos, s->band, 4);
        put(t1, &pos, s->offset, 2);
        put(t1, &pos, 0, 3 + 1 + 2 + 3 + 4 + 4 + 4);
        put(t1, &pos, 0, 1);  /* no CCK */
        put(t1, &pos, 0, 16); /* hyperframe */
        put(t1, &pos, 2, 2);
        put(t1, &pos, 0, 20);
        put(t1, &pos, 1, 14); /* location area */
        put(t1, &pos, 0xffff, 16);
        put(t1, &pos, 0xd70, 12);
        tetra_encode_sch(TETRA_SCH_H, t1, sc, b2);
        tetra_tmo_build_sb(slot, sb, bb, b2);
    } else if (tch) {
        speech_slot(s, t5);
        tetra_scramble(t5, 432, sc);
        tetra_tmo_build_ndb(slot, t5, bb, t5 + 216, false);
    } else {
        null_block(t1);
        tetra_encode_sch(TETRA_SCH_H, t1, sc, b1);
        tetra_encode_sch(TETRA_SCH_H, t1, sc, b2);
        tetra_tmo_build_ndb(slot, b1, bb, b2, true);
    }
}

/* ---- DMO group call -------------------------------------------------- */

static uint32_t mni(const struct slots *s)
{
    return ((uint32_t)s->c.mcc << 14) | s->c.mnc;
}

static uint32_t dcc(const struct slots *s)
{
    return tetra_scramb_init(tetra_dmo_colour_code(mni(s), s->c.src));
}

static void place(uint8_t slot[SLOT_BITS], const uint8_t burst[470])
{
    memset(slot, 0, SLOT_BITS);
    memcpy(slot + 34, burst, 470);
}

/* fill bits: 1, then zeros */
static bool fill(uint8_t *b, unsigned pos, unsigned cap)
{
    if (pos >= cap)
        return false;
    memset(b + pos, 0, cap - pos);
    b[pos] = 1;
    return true;
}

static void put_addr(const struct slots *s, uint8_t *b, unsigned *pos)
{
    put(b, pos, 0, 2); /* true SSI */
    put(b, pos, s->c.dst, 24);
    put(b, pos, 0, 2);
    put(b, pos, s->c.src, 24);
    put(b, pos, mni(s), 24);
}

/* layer 3 elements of DM-SETUP and DM-OCCUPIED */
static unsigned l3_setup(uint8_t *b)
{
    unsigned pos = 0;

    put(b, &pos, 0, 11);
    put(b, &pos, 0, 4); /* speech */
    put(b, &pos, 0, 4);
    put(b, &pos, 1, 2); /* priority */
    put(b, &pos, 0, 1); /* clear */
    put(b, &pos, 1, 1); /* group */
    put(b, &pos, 0, 3);
    return pos;
}

static unsigned l3_ceased(uint8_t *b)
{
    unsigned pos = 0;

    put(b, &pos, 10, 6); /* reservation time remaining */
    put(b, &pos, 0, 7);
    put(b, &pos, 1, 4); /* cause */
    return pos;
}

static unsigned l3_reserved(uint8_t *b, unsigned remaining)
{
    unsigned pos = 0;

    put(b, &pos, 0, 1);
    put(b, &pos, remaining, 6);
    put(b, &pos, 0, 3 + 3 + 1 + 2);
    return pos;
}

/* DM synchronisation burst with a DMAC-SYNC */
static void dsb(struct slots *s, unsigned type, unsigned countdown,
                const uint8_t *l3, unsigned n, uint8_t slot[SLOT_BITS])
{
    uint8_t b[184], sb[120], b2[216], burst[470];
    const uint32_t zero = tetra_scramb_init(0);
    unsigned pos = 0, fillpos;

    put(b, &pos, 0xd, 4); /* system code */
    put(b, &pos, 0, 2);   /* DMAC-SYNC */
    put(b, &pos, 0, 2);   /* direct MS-MS */
    put(b, &pos, 0, 1 + 1 + 2);
    put(b, &pos, s->tn - 1u, 2);
    put(b, &pos, s->fn, 5);
    put(b, &pos, 0, 2); /* clear */
    put(b, &pos, 0, 32);
    put(b, &pos, 0, 7);
    put(b, &pos, 0, 10); /* SCH/H from here */
    fillpos = pos;
    put(b, &pos, 0, 1);
    put(b, &pos, 0, 1); /* not fragmented */
    put(b, &pos, countdown, 2);
    put_addr(s, b, &pos);
    put(b, &pos, type, 5);
    memcpy(b + pos, l3, n);
    pos += n;
    b[fillpos] = fill(b, pos, 184);
    tetra_encode_sch(TETRA_SCH_S, b, zero, sb);
    tetra_encode_sch(TETRA_SCH_H, b + 60, zero, b2);
    tetra_dmo_build_dsb(burst, sb, b2);
    place(slot, burst);
}

/* DM normal burst with speech */
static void dnb_speech(struct slots *s, uint8_t slot[SLOT_BITS])
{
    uint8_t t[432], burst[470];

    speech_slot(s, t);
    tetra_scramble(t, 432, dcc(s));
    tetra_dmo_build_dnb(burst, t, t + 216, false);
    place(slot, burst);
}

static void data_half(struct slots *s, unsigned type, unsigned countdown,
                      const uint8_t *l3, unsigned n, bool half2,
                      uint8_t out[216])
{
    uint8_t b[124];
    unsigned pos = 0;

    put(b, &pos, 0, 2);
    put(b, &pos, 0, 1); /* fill, set below */
    put(b, &pos, half2, 1);
    put(b, &pos, 0, 2);
    put(b, &pos, countdown, 2);
    put(b, &pos, 0, 2);
    put_addr(s, b, &pos);
    put(b, &pos, type, 5);
    memcpy(b + pos, l3, n);
    pos += n;
    b[2] = fill(b, pos, 124);
    tetra_encode_sch(TETRA_SCH_H, b, dcc(s), out);
}

/* both halves stolen for the same message */
static void dnb_stch(struct slots *s, unsigned type, unsigned countdown,
                     const uint8_t *l3, unsigned n, uint8_t slot[SLOT_BITS])
{
    uint8_t b1[216], b2[216], burst[470];

    data_half(s, type, countdown, l3, n, true, b1);
    data_half(s, type, countdown, l3, n, false, b2);
    tetra_dmo_build_dnb(burst, b1, b2, true);
    place(slot, burst);
}

static bool dmo_slot(struct slots *s, uint8_t slot[SLOT_BITS])
{
    uint8_t l3[64];
    const bool first = s->tn == 1;

    memset(slot, 0, SLOT_BITS);
    switch (s->state) {
    case ST_SETUP: /* slots 1 and 3 of two frames */
        if (s->tn % 2) {
            dsb(s, DM_SETUP, 1 - s->count, l3, l3_setup(l3), slot);
            return true;
        }
        if (s->tn == 4 && ++s->count == 2) {
            s->state = ST_TALK;
            s->count = 0;
        }
        return false;
    case ST_TALK:
        if (first && s->stop && s->fn != 18) {
            s->state = ST_CEASED;
            s->count = 0;
            return dmo_slot(s, slot);
        }
        if (first && s->fn != 18) {
            dnb_speech(s, slot);
            return true;
        }
        if ((s->tn == 3 && s->fn % 6 == 0) || (first && s->fn == 18)) {
            dsb(s, DM_OCCUPIED, 0, l3, l3_setup(l3), slot);
            return true;
        }
        return false;
    case ST_CEASED: /* two frames, not frame 18 */
        if (!first || s->fn == 18)
            return false;
        if (s->count == 2) {
            s->state = ST_RESERVE;
            s->count = 2;
            return dmo_slot(s, slot);
        }
        dnb_stch(s, DM_TX_CEASED, 1 - s->count, l3, l3_ceased(l3), slot);
        s->count++;
        return true;
    case ST_RESERVE: /* frames 6, 12 and 18, down to nothing remaining */
        if (!first || s->fn % 6)
            return false;
        dsb(s, DM_RESERVED, 0, l3, l3_reserved(l3, s->count), slot);
        if (s->count-- == 0)
            s->state = ST_DONE;
        return true;
    default:
        return false;
    }
}

bool slots_next(struct slots *s, uint8_t bits[SLOT_BITS], bool *active)
{
    if (s->c.dmo) {
        if (s->state == ST_DONE)
            return false;
        *active = dmo_slot(s, bits);
    } else {
        if (s->stop && s->tn == 1)
            return false;
        tmo_slot(s, bits);
        *active = true;
    }
    if (++s->tn > 4) {
        s->tn = 1;
        if (++s->fn > 18) {
            s->fn = 1;
            if (++s->mn > 60)
                s->mn = 1;
        }
    }
    return true;
}
