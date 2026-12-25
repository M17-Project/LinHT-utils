/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-m17: M17 stream encryption (M17 spec, Encryption Types), AES-CTR
 * and the scrambler, as gr-m17 does them: AES is tinier-aes (submodule,
 * public domain, the commit gr-m17 uses), the LFSR has gr-m17's taps.
 */
#ifndef LINHT_M17_CRYPT_H
#define LINHT_M17_CRYPT_H

#include <stdbool.h>
#include <stdint.h>

#include "m17_keys.h"

/* the scrambler: Fibonacci LFSR of 8, 16 or 24 bits (subtype 0, 1, 2) */
uint32_t m17_lfsr_advance(uint32_t state, int subtype, uint32_t steps);
uint32_t m17_lfsr_frame(uint32_t state, int subtype, uint8_t out[16]); /* the next state */

/* one direction of one stream */
struct m17_crypt {
    bool on;
    bool aes;
    int subtype;
    uint8_t key[32];   /* AES */
    uint8_t nonce[14]; /* AES: the META of the stream */
    uint32_t seed;     /* scrambler */
    uint32_t state;
    uint16_t next_fn;  /* the FN state belongs to */
};

/* the key for a stream, false: none (or a wrong one) */
bool m17_crypt_key(struct m17_crypt *c, const struct m17_key *k);
/* the stream starts, AES with this nonce (the META of its LSF) */
void m17_crypt_start(struct m17_crypt *c, const uint8_t nonce[14]);
/* XOR the keystream of frame fn (EOT bit ignored) into the payload. The
 * scrambler follows from the seed for any FN: late entry, lost frames */
void m17_crypt_frame(struct m17_crypt *c, uint16_t fn, uint8_t payload[16]);
/* the TYPE bits of the key: encryption type << 3 | subtype << 5 */
uint16_t m17_crypt_type(const struct m17_crypt *c);
void m17_crypt_clear(struct m17_crypt *c);

#endif
