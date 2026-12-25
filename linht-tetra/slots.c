/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "slots.h"

#include <string.h>
#include <tetra/tetra_coding.h>
#include <tetra/tetra_crypto.h>
#include <tetra/tetra_tx.h>

#define USAGE 4  /* TMO usage marker */

enum { ST_SETUP, ST_TALK, ST_CEASED, ST_RESERVE, ST_DONE, ST_SDS_SETUP, ST_SDS_FRAG, ST_SDS_NEXT };

/* the SDS-TL message reference: a new one for each message, the copies of
 * one keep it (it was 1 for all, so receivers could not tell a copy from a
 * new message) */
static uint8_t msg_ref;
/* DMO message types */
enum { DM_RESERVED = 0, DM_SETUP = 8, DM_OCCUPIED = 13, DM_TX_CEASED = 15, DM_SDS_UDATA = 22 };

static void put(uint8_t *b, unsigned *pos, uint32_t v, unsigned n)
{
    while (n--)
        b[(*pos)++] = (v >> n) & 1;
}

static void sds_build(struct slots *s);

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
    if (c->sds && c->sds[0]) {
        msg_ref = (uint8_t)(msg_ref % 255 + 1); /* 1..255 */
        sds_build(s);
        s->state = ST_SDS_SETUP;
    }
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
#if TETRA_ENABLE_CRYPTO
    /* the key of this transmission: carrier number, own SSI */
    if (c->dmo && c->sck_no &&
        !tetra_tb6(c->sck, (uint16_t)(s->carrier % 4000), c->src & 0xffffff, s->eck))
        s->c.sck_no = 0;
    s->tvp = c->tvp0 & 0x1fffffff;
#else
    s->c.sck_no = 0;
#endif
}

/* encryption: XOR KSS(kss ..) of this slot's TVP into n bits, one per byte */
static void cipher(const struct slots *s, uint8_t *b, unsigned n, unsigned kss)
{
#if TETRA_ENABLE_CRYPTO
    uint8_t ks[432];

    if (!s->c.sck_no || !n || kss + n > sizeof(ks) ||
        !tetra_tea_keystream_bits((enum tetra_tea_algorithm)s->c.alg, s->tvp, s->eck, kss + n, ks))
        return;
    for (unsigned i = 0; i < n; i++)
        b[i] ^= ks[kss + i];
    memset(ks, 0, sizeof(ks));
#else
    (void)s; (void)b; (void)n; (void)kss;
#endif
}

/* SDS-TL text (EN 300 392-2 clause 29), ISO 8859-1 */
static unsigned sdstl_text(uint8_t *b, unsigned pos, const char *t, unsigned n)
{
    put(b, &pos, 0x82, 8); /* text messaging, SDS-TL */
    put(b, &pos, 0, 4);    /* SDS-TRANSFER */
    put(b, &pos, 0, 2);    /* no delivery report */
    put(b, &pos, 0, 1);
    put(b, &pos, 0, 1);    /* no storage */
    put(b, &pos, msg_ref, 8); /* message reference */
    put(b, &pos, 0, 1);    /* no time stamp */
    put(b, &pos, 1, 7);    /* ISO 8859-1 */
    for (unsigned i = 0; i < n; i++)
        put(b, &pos, (uint8_t)t[i], 8);
    return pos;
}

static void sds_build(struct slots *s)
{
    const char *t = s->c.sds;
    unsigned n = (unsigned)strlen(t), pos = 0, len_at, data;

    if (n > SDS_MAX)
        n = SDS_MAX;
    if (!s->c.dmo) {
        /* MLE: CMCE, D-SDS-DATA (clause 14.7.1.11), sent in BL-UDATA */
        put(s->l3, &pos, 2, 4);  /* LLC: BL-UDATA, no FCS */
        put(s->l3, &pos, 2, 3);  /* MLE: CMCE */
        put(s->l3, &pos, 15, 5); /* D-SDS-DATA */
        put(s->l3, &pos, 1, 2);  /* calling party: SSI */
        put(s->l3, &pos, s->c.src, 24);
    } else {
        /* DM-SDS UDATA (EN 300 396-3): SDS message dependent elements */
        put(s->l3, &pos, 0, 4); /* SDS time remaining */
        put(s->l3, &pos, 0, 1); /* stand-alone */
        put(s->l3, &pos, 0, 2); /* priority */
        put(s->l3, &pos, 0, 1); /* no FCS */
        put(s->l3, &pos, 0, 1); /* no additional addressing */
    }
    put(s->l3, &pos, 3, s->c.dmo ? 4 : 2); /* user defined data 4 */
    len_at = pos;
    put(s->l3, &pos, 0, 11);
    data = pos;
    pos = sdstl_text(s->l3, pos, t, n);
    {
        unsigned p = len_at;

        put(s->l3, &p, pos - data, 11);
    }
    if (!s->c.dmo)
        put(s->l3, &pos, 0, 1); /* no type 3 elements */
    s->l3_bits = pos;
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
#if TETRA_ENABLE_CRYPTO
    if (s->c.dmo && s->c.sck_no) {
        uint8_t ks[353];

        if (tetra_tea_keystream_bits((enum tetra_tea_algorithm)s->c.alg, s->tvp, s->eck,
                                     sizeof(ks), ks)) {
            tetra_speech_encode_slot_cipher(a, b, ks, t4);
            memset(ks, 0, sizeof(ks));
            return;
        }
        memset(t4, 0, 432); /* never in clear */
        return;
    }
#endif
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

/*
 * The next SCH/F block of a TMO SDS (268 bits): MAC-RESOURCE, alone or as
 * the first fragment, then MAC-FRAG and MAC-END (clause 21.4.3). The rest of
 * the block is a null PDU. Returns false when nothing is left to send.
 */
static bool tmo_sds_block(struct slots *s, uint8_t t1[268])
{
    const unsigned left = s->l3_bits - s->sent;
    unsigned pos = 0, li_at, n, start;
    bool first = s->sent == 0, last;

    if (!first && left == 0)
        return false;
    memset(t1, 0, 268);
    start = pos;
    if (first) {
        put(t1, &pos, 0, 2); /* MAC-RESOURCE */
        put(t1, &pos, 0, 1); /* fill bits, set below */
        put(t1, &pos, 0, 1); /* position of grant */
        put(t1, &pos, 0, 2); /* not encrypted */
        put(t1, &pos, 0, 1); /* random access flag */
        li_at = pos;
        put(t1, &pos, 0, 6);
        put(t1, &pos, 1, 3); /* address: SSI */
        put(t1, &pos, s->c.sds_dst, 24);
        put(t1, &pos, 0, 3); /* no power control, slot granting, channel */
        last = left + pos <= 268 && (left + pos + 7) / 8 <= 0x3a;
        if (!last) {
            /* first fragment: the SDU fills the block, no fill bits */
            unsigned p = li_at;

            put(t1, &p, 0x3f, 6);
            n = 268 - pos;
            memcpy(t1 + pos, s->l3, n);
            s->sent = n;
            return true;
        }
    } else {
        last = left + 13 <= 268;
        put(t1, &pos, 1, 2); /* MAC-FRAG or MAC-END */
        put(t1, &pos, last, 1);
        put(t1, &pos, 0, 1); /* fill bits, set below */
        if (!last) {
            n = 268 - pos < left ? 268 - pos : left;
            memcpy(t1 + pos, s->l3 + s->sent, n);
            s->sent += n;
            pos += n;
            if (pos < 268) { /* the end of the message: fill bits */
                t1[3] = 1;
                t1[pos] = 1;
            }
            return true;
        }
        put(t1, &pos, 0, 1); /* position of grant */
        li_at = pos;
        put(t1, &pos, 0, 6);
        put(t1, &pos, 0, 2); /* no slot granting, channel allocation */
    }
    memcpy(t1 + pos, s->l3 + s->sent, left);
    s->sent = s->l3_bits;
    pos += left;
    {
        unsigned li = (pos - start + 7) / 8, p = li_at;

        if (pos - start < li * 8) { /* fill bits up to the octet */
            t1[first ? 2 : 3] = 1;
            t1[pos] = 1;
        }
        put(t1, &p, li, 6);
        pos = start + li * 8;
    }
    /* null PDU */
    if (pos + 16 <= 268) {
        unsigned p = pos;

        put(t1, &p, 0, 2);
        put(t1, &p, 1, 1);
        put(t1, &p, 0, 4);
        put(t1, &p, 2, 6);
        put(t1, &p, 0, 3);
        put(t1, &p, 1, 1);
    }
    return true;
}

static void tmo_slot(struct slots *s, uint8_t slot[SLOT_BITS])
{
    const struct slots_cfg *c = &s->c;
    const uint32_t sc =
        tetra_scramb_init(tetra_tmo_colour_code(c->mcc, c->mnc, c->cc));
    const uint8_t tch_tn = c->tn >= 2 && c->tn <= 4 ? c->tn : 2;
    /* speech only in a call: an SDS ends mid-frame (ST_DONE), the rest of
     * that frame must not carry a traffic slot */
    const bool call = !(c->sds && c->sds[0]);
    const bool tch = call && s->tn == tch_tn && s->fn != 18;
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
    } else if (s->state == ST_SDS_SETUP && s->tn == 1 && s->fn != 18 &&
               s->count >= 18 && tmo_sds_block(s, t5)) {
        uint8_t f[432];

        tetra_encode_sch(TETRA_SCH_F, t5, sc, f);
        tetra_tmo_build_ndb(slot, f, bb, f + 216, false);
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

/* DMO addresses: a text message goes to its own destination (an ISSI or a
 * group), a call to the group of -g */
static void put_addr(const struct slots *s, uint8_t *b, unsigned *pos)
{
    put(b, pos, 0, 2); /* true SSI */
    put(b, pos, s->c.sds && s->c.sds[0] ? s->c.sds_dst : s->c.dst, 24);
    put(b, pos, 0, 2);
    put(b, pos, s->c.src, 24);
    put(b, pos, mni(s), 24);
}

/* where the DM-SDU starts after the message type, the part that is
 * encrypted (EN 300 396-3 clause 9.4), -1: none */
static int sdu_off(unsigned type)
{
    switch (type) {
    case DM_SETUP:
    case DM_OCCUPIED:
        return 21;
    case DM_SDS_UDATA:
        return 8;
    case DM_TX_CEASED:
        return 13;
    default:
        return -1;
    }
}

/* the encryption elements of SCH/S */
static void put_aie(const struct slots *s, uint8_t *b, unsigned *pos)
{
    if (!s->c.sck_no) {
        put(b, pos, 0, 2 + 29 + 1 + 4 + 5); /* clear */
        return;
    }
    put(b, pos, 2, 2); /* DM-2-A */
    put(b, pos, s->tvp, 29);
    put(b, pos, 0, 1);
    put(b, pos, s->c.alg - 1u, 4);   /* KSG number */
    put(b, pos, s->c.sck_no - 1u, 5); /* key number */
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

/* DM synchronisation burst with a DMAC-SYNC; nfrag > 0: the first of a
 * fragmented message, then n is what is left and the bits taken are
 * returned */
static unsigned dsb_frag(struct slots *s, unsigned type, unsigned countdown,
                         const uint8_t *l3, unsigned n, unsigned nfrag,
                         uint8_t slot[SLOT_BITS]);

static void dsb(struct slots *s, unsigned type, unsigned countdown,
                const uint8_t *l3, unsigned n, uint8_t slot[SLOT_BITS])
{
    dsb_frag(s, type, countdown, l3, n, 0, slot);
}

static unsigned dsb_frag(struct slots *s, unsigned type, unsigned countdown,
                         const uint8_t *l3, unsigned n, unsigned nfrag,
                         uint8_t slot[SLOT_BITS])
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
    put_aie(s, b, &pos);
    put(b, &pos, 0, 10); /* SCH/H from here */
    fillpos = pos;
    put(b, &pos, 0, 1);
    put(b, &pos, nfrag > 0, 1); /* fragmented */
    if (nfrag)
        put(b, &pos, nfrag, 4);
    put(b, &pos, countdown, 2);
    put_addr(s, b, &pos);
    put(b, &pos, type, 5);
    if (n > 184 - pos)
        n = 184 - pos;
    memcpy(b + pos, l3, n);
    if (sdu_off(type) >= 0 && n > (unsigned)sdu_off(type))
        cipher(s, b + pos + sdu_off(type), n - (unsigned)sdu_off(type), 0);
    pos += n;
    b[fillpos] = fill(b, pos, 184);
    tetra_encode_sch(TETRA_SCH_S, b, zero, sb);
    tetra_encode_sch(TETRA_SCH_H, b + 60, zero, b2);
    tetra_dmo_build_dsb(burst, sb, b2);
    place(slot, burst);
    return n;
}

/* SCH/F with DMAC-FRAG, or DMAC-END for the last part */
static void dnb_frag(struct slots *s, uint8_t slot[SLOT_BITS])
{
    uint8_t b[268], t5[432], burst[470];
    unsigned pos = 0, n = s->l3_bits - s->sent;
    bool end = n <= 264;

    if (!end)
        n = 264;
    put(b, &pos, 1, 2);
    put(b, &pos, end, 1);
    put(b, &pos, 0, 1); /* fill, set below */
    memcpy(b + pos, s->l3 + s->sent, n);
    cipher(s, b + pos, n, 0); /* all but the header, not the fill bits */
    pos += n;
    s->sent += n;
    b[3] = fill(b, pos, 268);
    tetra_encode_sch(TETRA_SCH_F, b, dcc(s), t5);
    tetra_dmo_build_dnb(burst, t5, t5 + 216, false);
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
                      const uint8_t *l3, unsigned n, bool half2, unsigned kss,
                      uint8_t out[216])
{
    uint8_t b[124];
    unsigned pos = 0;

    put(b, &pos, 0, 2);
    put(b, &pos, 0, 1); /* fill, set below */
    put(b, &pos, half2, 1);
    put(b, &pos, 0, 2);
    put(b, &pos, countdown, 2);
    put(b, &pos, s->c.sck_no ? 2 : 0, 2); /* encryption: DM-2-A or clear */
    put_addr(s, b, &pos);
    put(b, &pos, type, 5);
    memcpy(b + pos, l3, n);
    if (sdu_off(type) >= 0 && n > (unsigned)sdu_off(type))
        cipher(s, b + pos + sdu_off(type), n - (unsigned)sdu_off(type), kss);
    pos += n;
    b[2] = fill(b, pos, 124);
    tetra_encode_sch(TETRA_SCH_H, b, dcc(s), out);
}

/* both halves stolen for the same message */
static void dnb_stch(struct slots *s, unsigned type, unsigned countdown,
                     const uint8_t *l3, unsigned n, uint8_t slot[SLOT_BITS])
{
    uint8_t b1[216], b2[216], burst[470];

    data_half(s, type, countdown, l3, n, true, 0, b1);    /* KSS(0..) */
    data_half(s, type, countdown, l3, n, false, 216, b2); /* KSS(216..) */
    tetra_dmo_build_dnb(burst, b1, b2, true);
    place(slot, burst);
}

/* a copy of the text message is out: the next one, or the end */
static int sds_copy_done(struct slots *s)
{
    if (++s->copy >= SDS_COPIES)
        return ST_DONE;
    s->count = 0;
    s->sent = 0;
    s->nfrag = 0;
    return ST_SDS_NEXT;
}

static bool dmo_slot(struct slots *s, uint8_t slot[SLOT_BITS])
{
    uint8_t l3[64];
    const bool first = s->tn == 1;

    memset(slot, 0, SLOT_BITS);
    switch (s->state) {
    case ST_SDS_SETUP: { /* slots 1 and 3 of two frames, as a call set-up */
        unsigned head;

        if (s->tn % 2) {
            if (s->nfrag == 0 && s->count == 0 && s->tn == 1) {
                /* what does not fit in the DSB goes in SCH/F fragments */
                head = 184 - (60 + 10 + 1 + 1 + 4 + 2 + 2 + 24 + 2 + 24 + 24 + 5);
                s->nfrag = s->l3_bits > head ? (s->l3_bits - head + 263) / 264 : 0;
            }
            head = dsb_frag(s, DM_SDS_UDATA, 1 - s->count, s->l3, s->l3_bits,
                            s->nfrag, slot);
            if (s->tn == 1 && s->count == 0)
                s->sent = head;
            return true;
        }
        if (s->tn == 4 && ++s->count == 2)
            s->state = s->sent < s->l3_bits ? ST_SDS_FRAG : sds_copy_done(s);
        return false;
    }
    case ST_SDS_FRAG: /* slot 1 of the next frames, not frame 18 */
        if (!first || s->fn == 18)
            return false;
        dnb_frag(s, slot);
        if (s->sent >= s->l3_bits)
            s->state = sds_copy_done(s);
        return true;
    case ST_SDS_NEXT: /* the next copy starts with a frame */
        if (!first)
            return false;
        s->state = ST_SDS_SETUP;
        return dmo_slot(s, slot);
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
        /* the TVP counts the slots, but stays over the repetitions of
         * DM-SETUP: slot 1 of the frame after them has TVPS + 1 */
        if (s->state != ST_SETUP)
            s->tvp = (s->tvp + 1) & 0x1fffffff;
    } else {
        if (s->tn == 1 && (s->stop || s->state == ST_DONE))
            return false;
        tmo_slot(s, bits);
        /* the cell alone for one multiframe, so that receivers are locked
         * when the message comes */
        if (s->state == ST_SDS_SETUP && s->tn == 4)
            s->count++;
        if (s->state == ST_SDS_SETUP && s->sent >= s->l3_bits && s->l3_bits)
            s->state = ST_DONE; /* the frame ends, then the transmission */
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
