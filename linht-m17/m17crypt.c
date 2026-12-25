/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-m17: M17 stream encryption, see m17crypt.h.
 */
#include "m17crypt.h"

#include <pthread.h>
#include <string.h>

#include "aes.h" /* tinier-aes */

#define M17_ENC_SCRAM 1
#define M17_ENC_AES 2

/* tinier-aes keeps the key size in globals, set at every call: the receiver
 * and the transmitter run in different threads (gr-m17 locks it too) */
static pthread_mutex_t aes_lock = PTHREAD_MUTEX_INITIALIZER;

/* ------------------------------------------------------------------ scrambler */
static inline uint32_t lfsr_bit(uint32_t s, int subtype)
{
    switch (subtype) {
    case 0: return ((s >> 7) ^ (s >> 5) ^ (s >> 4) ^ (s >> 3)) & 1;
    case 1: return ((s >> 15) ^ (s >> 14) ^ (s >> 12) ^ (s >> 3)) & 1;
    default: return ((s >> 23) ^ (s >> 22) ^ (s >> 21) ^ (s >> 16)) & 1;
    }
}

static inline uint32_t lfsr_mask(int subtype)
{
    return subtype == 0 ? 0xFF : subtype == 1 ? 0xFFFF : 0xFFFFFF;
}

uint32_t m17_lfsr_advance(uint32_t s, int subtype, uint32_t steps)
{
    const uint32_t m = lfsr_mask(subtype);

    s &= m;
    while (steps--)
        s = ((s << 1) | lfsr_bit(s, subtype)) & m;
    return s;
}

uint32_t m17_lfsr_frame(uint32_t s, int subtype, uint8_t out[16])
{
    const uint32_t m = lfsr_mask(subtype);

    s &= m;
    memset(out, 0, 16);
    for (int i = 0; i < 128; i++) {
        uint32_t b = lfsr_bit(s, subtype);
        s = ((s << 1) | b) & m;
        out[i >> 3] |= (uint8_t)(b << (7 - (i & 7)));
    }
    return s;
}

/* ------------------------------------------------------------------ streams */
bool m17_crypt_key(struct m17_crypt *c, const struct m17_key *k)
{
    memset(c, 0, sizeof(*c));
    if (!k || !mk_bits_ok(k->aes, k->bits))
        return false;
    c->aes = k->aes;
    c->subtype = mk_subtype(k);
    if (c->aes) {
        memcpy(c->key, k->k, (size_t)k->bits / 8);
    } else {
        c->seed = mk_seed(k);
        if (!c->seed)
            return false;
    }
    c->on = true;
    return true;
}

void m17_crypt_start(struct m17_crypt *c, const uint8_t nonce[14])
{
    if (nonce)
        memcpy(c->nonce, nonce, 14);
    c->state = c->seed;
    c->next_fn = 0;
}

void m17_crypt_frame(struct m17_crypt *c, uint16_t fn, uint8_t payload[16])
{
    if (!c->on)
        return;
    fn &= 0x7FFF; /* the EOT bit is not counted */
    if (c->aes) {
        /* counter: the nonce of META, then the FN (spec: AES Counter Contents) */
        uint8_t iv[16];
        memcpy(iv, c->nonce, 14);
        iv[14] = (uint8_t)(fn >> 8);
        iv[15] = (uint8_t)fn;
        pthread_mutex_lock(&aes_lock);
        aes_ctr_bytewise_payload_crypt(iv, c->key, payload, c->subtype);
        pthread_mutex_unlock(&aes_lock);
    } else {
        uint8_t ks[16];
        /* 128 bits a frame from the seed at FN 0: a gap or a late entry
         * starts again from the seed */
        if (fn != c->next_fn)
            c->state = m17_lfsr_advance(c->seed, c->subtype, 128u * fn);
        c->state = m17_lfsr_frame(c->state, c->subtype, ks);
        c->next_fn = (uint16_t)((fn + 1) & 0x7FFF);
        for (int i = 0; i < 16; i++)
            payload[i] ^= ks[i];
        memset(ks, 0, sizeof(ks));
    }
}

uint16_t m17_crypt_type(const struct m17_crypt *c)
{
    if (!c->on)
        return 0;
    return (uint16_t)((c->aes ? M17_ENC_AES : M17_ENC_SCRAM) << 3 | c->subtype << 5);
}

void m17_crypt_clear(struct m17_crypt *c)
{
    memset(c, 0, sizeof(*c));
}
