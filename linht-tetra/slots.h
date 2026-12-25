/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * TETRA transmit slots, one at a time: a TMO downlink with speech in
 * timeslot 2, 3 or 4, or a DMO group call (DM-SETUP, speech, DM-TX CEASED,
 * reservation). After tetra_tmo_gen and dmo_scenario of libtetra.
 *
 * DMO can be encrypted (EN 300 396-6, class DM-2-A): with an SCK, the
 * DM-SDU of each message, the fragments of a text message and the speech.
 * The addresses stay clear.
 */
#ifndef SLOTS_H
#define SLOTS_H

#include <stdbool.h>
#include <stdint.h>

#define SLOT_BITS 510
#define SPEECH_BITS 137

/* the next speech frame, 137 values 0/1 */
typedef void (*speech_cb)(void *user, uint8_t bits[SPEECH_BITS]);

struct slots_cfg {
    bool dmo;
    uint16_t mcc, mnc;
    uint8_t cc;        /* TMO colour code */
    uint32_t src, dst; /* DMO: own SSI and group */
    uint32_t freq;     /* TMO: downlink frequency for SYSINFO, Hz */
    /* a text message (SDS) instead of a voice call: to sds_dst, Latin-1 */
    const char *sds;
    uint32_t sds_dst;
    uint8_t tn; /* TMO speech timeslot, 2..4 (TN1 is the control channel), 0: 2 */
    /* DMO encryption, DM-2-A: SCK number 1-30, 0 in clear */
    uint8_t sck_no;
    uint8_t alg;     /* TEA1-TEA3: 1-3 */
    uint8_t sck[10];
    uint32_t tvp0;   /* the first TVP, random */
};

#define SDS_MAX 140 /* characters */
/* DMO: a text message goes out this many times, with the same message
 * reference (receivers take the copies as one). 1: more copies would survive
 * a fade, but take as much more air time, and other radios may show each */
#define SDS_COPIES 1

struct slots {
    struct slots_cfg c;
    speech_cb cb;
    void *user;
    uint8_t tn, fn, mn;
    uint16_t carrier;
    uint8_t band, offset;
    int state;
    unsigned count;
    bool stop;
    /* the message, one bit per byte: TMO the MLE PDU, DMO the layer 3 PDU */
    uint8_t l3[64 + 8 * SDS_MAX + 64];
    unsigned l3_bits, sent, nfrag;
    unsigned copy; /* DMO: the copies of the text message sent */
    uint32_t tvp;    /* DMO encryption: the TVP of this slot */
    uint8_t eck[10]; /* TB6(SCK, carrier number, own SSI) */
};

void slots_init(struct slots *s, const struct slots_cfg *c, speech_cb cb,
                void *user);
/* end the transmission at the next suitable place */
void slots_stop(struct slots *s);
/*
 * The next slot. active: the slot carries a burst (always in TMO). Returns
 * false when the transmission is over, then there is no slot.
 */
bool slots_next(struct slots *s, uint8_t bits[SLOT_BITS], bool *active);

#endif
