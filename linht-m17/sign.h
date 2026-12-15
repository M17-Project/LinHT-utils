/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-m17: the keys of M17 stream signatures (M17 spec 2.2.0, Digital
 * Signatures), ECDSA over secp256r1 with micro-ecc.
 *
 *   /var/lib/linht/m17-sign.key  the private key d, 64 hex characters,
 *                                root only (0600)
 *   /var/lib/linht/m17-keys      the public keys this radio trusts, a line
 *                                each: CALLSIGN X||Y (128 hex characters),
 *                                # starts a comment. linht-m17 -K adds its
 *                                own, the others are put there by hand.
 */
#ifndef LINHT_M17_SIGN_H
#define LINHT_M17_SIGN_H

#include <stdbool.h>
#include <stdint.h>

#define SIGN_KEY  "/var/lib/linht/m17-sign.key"
#define SIGN_KEYS "/var/lib/linht/m17-keys"

/* the private key: 0, or -1 (no file, not 64 hex characters, not a key) */
int sign_key_load(uint8_t key[32]);
/* the public key of a callsign from SIGN_KEYS: 0, or -1 when none */
int sign_pub_find(const char *call, uint8_t pub[64]);
/* a new key pair: the private key into SIGN_KEY (0600, replacing it), the
 * public one into SIGN_KEYS under call (replacing an older line of it).
 * pubhex gets X||Y in hex. 0, or -1 with errno or a message on stderr. */
int sign_keygen(const char *call, char pubhex[129]);
/* a public key (X||Y in hex) into SIGN_KEYS under call, replacing call's
 * older line and the line of the same key under another callsign: 0 or -1 */
int sign_pub_put(const char *call, const char *pubhex);
/* the public key of the private one in SIGN_KEY, in hex: 0 or -1 */
int sign_pub_own(char pubhex[129]);
/* ECDSA verification of the stream hash: true when the signature is good */
bool sign_verify(const uint8_t pub[64], const uint8_t hash[32], const uint8_t sig[64]);

#endif
