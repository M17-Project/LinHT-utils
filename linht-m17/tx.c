/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-m17: the M17 transmitter.
 *
 * Symbols at 4800 Hz go through one polyphase interpolator straight to
 * 125 kS/s (625 up, 24 down) whose filter is the RRC pulse shape, with a
 * DC gain of 1: a symbol of 3 is 2.4 kHz. Then FM at half scale and the
 * DC correction of the SX1255, as the flowgraph did.
 */
#include "tx.h"

#include <math.h>
#include <string.h>
#include <time.h>

#include "uECC.h"

#define DEV_HZ 800.0 /* per symbol unit */

int m17_tx_init(struct m17_tx *tx, float complex dc)
{
    static float rrc[625 * 8 + 1];

    memset(tx, 0, sizeof(*tx));
    tx->dc = dc;
    tx->scale = 1;
    dsp_rrc(rrc, 625 * 8 + 1, 625, 0.5f, 625);
    return dsp_rs_init(&tx->rs, 625, 24, rrc, 625 * 8 + 1);
}

static void latch_meta(struct m17_tx *tx)
{
    if (tx->meta_new) {
        memcpy(tx->lsf.meta, tx->meta_next, 14);
        tx->meta_new = false;
    } else if (tx->meta_n > 1) {
        tx->meta_idx = (tx->meta_idx + 1) % tx->meta_n;
        memcpy(tx->lsf.meta, tx->meta[tx->meta_idx], 14);
    } else
        return;
    update_LSF_CRC(&tx->lsf);
}

int m17_tx_stream(struct m17_tx *tx, const lsf_t *lsf, const uint8_t meta[][14], int n,
                  float *sym)
{
    uint32_t cnt = 0;

    tx->lsf = *lsf;
    tx->meta_n = n < 0 ? 0 : n > META_BLOCKS ? META_BLOCKS : n;
    for (int i = 0; i < tx->meta_n; i++)
        memcpy(tx->meta[i], meta[i], 14);
    tx->meta_idx = 0;
    tx->meta_new = false;
    if (tx->meta_n)
        memcpy(tx->lsf.meta, tx->meta[0], 14);
    /* signed only with a key: else the bit goes */
    tx->sign = tx->key_ok && (tx->lsf.type[0] & (M17_TYPE_SIGNED >> 8));
    if (!tx->key_ok)
        tx->lsf.type[0] &= (uint8_t)~(M17_TYPE_SIGNED >> 8);
    if (tx->sign)
        m17sig_init(&tx->sig);
    if (tx->enc.on) { /* META is the nonce (AES) or unused: it stays */
        tx->meta_n = 0;
        m17_crypt_start(&tx->enc, tx->lsf.meta);
    }
    update_LSF_CRC(&tx->lsf);
    tx->fn = 0;
    tx->lich_cnt = 0;

    gen_preamble(sym, &cnt, PREAM_LSF);
    gen_frame(sym + cnt, NULL, FRAME_LSF, &tx->lsf, 0, 0);
    return (int)cnt + SYM_PER_FRA;
}

void m17_tx_crypt(struct m17_tx *tx, const struct m17_key *k)
{
    if (!k || !m17_crypt_key(&tx->enc, k))
        m17_crypt_clear(&tx->enc);
}

void m17_tx_meta(struct m17_tx *tx, const uint8_t meta[14])
{
    if (tx->enc.on) /* the META holds the nonce */
        return;
    memcpy(tx->meta_next, meta, 14);
    memcpy(tx->meta[0], meta, 14); /* it replaces the blocks */
    tx->meta_n = 1;
    tx->meta_idx = 0;
    tx->meta_new = true;
}

int m17_tx_key(struct m17_tx *tx, const uint8_t key[32], const char *signer)
{
    tx->key_ok = false;
    if (!key)
        return 0;
    if (encode_callsign_bytes(tx->signer, signer) != 0)
        return -1;
    memcpy(tx->key, key, 32);
    tx->key_ok = true;
    return 0;
}

bool m17_tx_full(const struct m17_tx *tx)
{
    return tx->sign && tx->fn >= TX_SIGN_FN_LAST;
}

/* one stream frame with this FN and payload, the LICH counter advancing */
static void str_frame(struct m17_tx *tx, const uint8_t pld[16], uint16_t fn, float *sym)
{
    gen_frame(sym, pld, FRAME_STR, &tx->lsf, tx->lich_cnt, fn);
    tx->lich_cnt = (tx->lich_cnt + 1) % 6;
    if (tx->lich_cnt == 0) /* a new superframe: the next META */
        latch_meta(tx);
}

/*
 * The end of a signed stream: the Authentication Frame (signer, the DST as
 * sent, the time), hashed, then the signature r || s in 4 frames, the last
 * one with the EOT bit. None of them is encrypted. Returns the symbols.
 */
static int sign_tail(struct m17_tx *tx, float *sym)
{
    static const uint16_t sig_fn[4] = { 0x7FFC, 0x7FFD, 0x7FFE, 0xFFFF };
    uint8_t auth[16], hash[32], sig[64];
    long ts = (long)time(NULL) - M17SIG_EPOCH;

    m17sig_auth_build(auth, tx->signer, tx->lsf.dst, (uint32_t)(ts < 0 ? 0 : ts));
    str_frame(tx, auth, M17SIG_FN_AUTH, sym);
    m17sig_frame(&tx->sig, M17SIG_FN_AUTH, auth);
    m17sig_final(&tx->sig, hash);
    if (!uECC_sign(tx->key, hash, sizeof(hash), sig, uECC_secp256r1()))
        memset(sig, 0, sizeof(sig)); /* no RNG: a signature that fails */
    for (int i = 0; i < 4; i++)
        str_frame(tx, sig + 16 * i, sig_fn[i], sym + SYM_PER_FRA * (1 + i));
    return 5 * SYM_PER_FRA;
}

int m17_tx_frame(struct m17_tx *tx, const uint8_t c2[16], bool last, float *sym)
{
    /* signed: the EOT bit goes on the last signature frame instead */
    uint16_t fn = last && !tx->sign ? (tx->fn | 0x8000) : tx->fn;
    int n = SYM_PER_FRA;
    uint8_t pld[16];

    /* encrypted: the hash is of the payload as sent (spec, Digital Signatures) */
    memcpy(pld, c2, 16);
    m17_crypt_frame(&tx->enc, fn, pld);
    str_frame(tx, pld, fn, sym);
    if (tx->sign)
        m17sig_frame(&tx->sig, fn, pld);
    tx->fn = (tx->fn + 1) & 0x7FFF;
    if (last && tx->sign)
        n += sign_tail(tx, sym + n);
    if (last) {
        uint32_t cnt = 0;
        gen_eot(sym + n, &cnt);
        n += (int)cnt;
    }
    return n;
}

int m17_tx_sms(struct m17_tx *tx, const lsf_t *lsf, const char *text, float *sym)
{
    uint8_t data[33 * 25];
    size_t len = strlen(text);
    uint32_t cnt = 0;
    int n, frames;

    if (len > sizeof(data) - 4)
        len = sizeof(data) - 4;
    data[0] = 0x05; /* SMS, null-terminated UTF-8 */
    memcpy(&data[1], text, len);
    data[1 + len] = 0;
    uint16_t crc = CRC_M17(data, (uint16_t)(len + 2));
    data[len + 2] = crc >> 8;
    data[len + 3] = crc & 0xFF;
    n = (int)len + 4;
    frames = (n + 24) / 25;

    tx->lsf = *lsf;
    update_LSF_CRC(&tx->lsf);
    gen_preamble(sym, &cnt, PREAM_LSF);
    gen_frame(sym + cnt, NULL, FRAME_LSF, &tx->lsf, 0, 0);
    cnt += SYM_PER_FRA;
    for (int k = 0; k < frames; k++) {
        uint8_t pld[26] = { 0 };
        int rem = n - k * 25, take = rem < 25 ? rem : 25;

        memcpy(pld, &data[k * 25], take);
        pld[25] = rem > 25 ? (uint8_t)((k & 0x1F) << 2) : (uint8_t)(0x80 | ((take & 0x1F) << 2));
        gen_frame(sym + cnt, pld, FRAME_PKT, &tx->lsf, 0, 0);
        cnt += SYM_PER_FRA;
    }
    uint32_t e = 0;
    gen_eot(sym + cnt, &e);
    return (int)(cnt + e);
}

/* the carrier at the phase of the moment: its IQ correction (Setup >
 * Calibration, the modulator's imbalance), then the LO leakage */
static float complex tx_out(const struct m17_tx *tx)
{
    float complex x = 0.5f * tx->scale * cexpf(I * (float)tx->ph);

    return x - tx->iq * conjf(x) + tx->dc;
}

static int32_t full(float v)
{
    double x = (double)v * 2147483648.0;

    return x >= 2147483647.0 ? INT32_MAX : x <= -2147483648.0 ? INT32_MIN : (int32_t)x;
}

int m17_tx_iq(struct m17_tx *tx, const float *sym, int n, int32_t *iq)
{
    const double k = 2 * M_PI * DEV_HZ / TX_RATE;
    float f[32];
    int out = 0;

    for (int s = 0; s < n; s++) {
        int m = dsp_rs_push(&tx->rs, sym[s], f);

        for (int j = 0; j < m; j++) {
            tx->ph += k * f[j];
            if (tx->ph > M_PI)
                tx->ph -= 2 * M_PI;
            else if (tx->ph < -M_PI)
                tx->ph += 2 * M_PI;
            float complex x = tx_out(tx);
            iq[2 * out] = full(crealf(x));
            iq[2 * out + 1] = full(cimagf(x));
            out++;
        }
    }
    return out;
}

void m17_tx_rest(const struct m17_tx *tx, int32_t iq[2])
{
    float complex x = tx_out(tx);
    iq[0] = full(crealf(x));
    iq[1] = full(cimagf(x));
}
