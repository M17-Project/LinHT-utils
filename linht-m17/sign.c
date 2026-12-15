/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-m17: the keys of M17 stream signatures, see sign.h.
 */
#include "sign.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "uECC.h"

static int unhex(const char *s, uint8_t *out, int n)
{
    for (int i = 0; i < n; i++) {
        unsigned v;
        if (!isxdigit((unsigned char)s[2 * i]) || !isxdigit((unsigned char)s[2 * i + 1]) ||
            sscanf(s + 2 * i, "%2x", &v) != 1)
            return -1;
        out[i] = (uint8_t)v;
    }
    return isxdigit((unsigned char)s[2 * n]) ? -1 : 0;
}

static void tohex(const uint8_t *in, int n, char *out)
{
    for (int i = 0; i < n; i++)
        sprintf(out + 2 * i, "%02X", in[i]);
}

int sign_key_load(uint8_t key[32])
{
    char line[160];
    FILE *f = fopen(SIGN_KEY, "r");
    int r = -1;

    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (isspace((unsigned char)*p))
            p++;
        if (!*p || *p == '#')
            continue;
        r = unhex(p, key, 32);
        break;
    }
    fclose(f);
    memset(line, 0, sizeof(line));
    if (r == 0) { /* d in [1, n-1]: it has a public key */
        uint8_t pub[64];
        if (!uECC_compute_public_key(key, pub, uECC_secp256r1()))
            r = -1;
    }
    return r;
}

int sign_pub_find(const char *call, uint8_t pub[64])
{
    char line[256], c[16], h[160];
    FILE *f = fopen(SIGN_KEYS, "r");
    int r = -1;

    if (!f)
        return -1;
    while (r && fgets(line, sizeof(line), f)) {
        char *hash = strchr(line, '#');
        if (hash)
            *hash = 0;
        if (sscanf(line, "%15s %159s", c, h) != 2 || strcasecmp(c, call) || strlen(h) != 128)
            continue;
        if (unhex(h, pub, 64) == 0 && uECC_valid_public_key(pub, uECC_secp256r1()))
            r = 0;
    }
    fclose(f);
    return r;
}

/* the lines of call and of the same key under another callsign go, then
 * call's new one */
int sign_pub_put(const char *call, const char *pubhex)
{
    char tmp[] = SIGN_KEYS ".tmp", line[256], c[16], h[160];
    FILE *in = fopen(SIGN_KEYS, "r"), *out = fopen(tmp, "w");

    if (!out) {
        if (in)
            fclose(in);
        return -1;
    }
    if (!in)
        fputs("# M17 public keys this radio trusts: CALLSIGN X||Y (128 hex characters)\n", out);
    while (in && fgets(line, sizeof(line), in)) {
        int n = sscanf(line, "%15s %159s", c, h);
        if (n >= 1 && c[0] != '#' &&
            (!strcasecmp(c, call) || (n == 2 && !strncasecmp(h, pubhex, 128))))
            continue;
        fputs(line, out);
    }
    if (in)
        fclose(in);
    fprintf(out, "%s %s\n", call, pubhex);
    if (fflush(out) || fsync(fileno(out)) || fclose(out))
        return -1;
    return rename(tmp, SIGN_KEYS);
}

int sign_keygen(const char *call, char pubhex[129])
{
    uint8_t key[32], pub[64];
    char hex[65], tmp[] = SIGN_KEY ".tmp";
    int fd;

    if (!uECC_make_key(pub, key, uECC_secp256r1())) {
        fprintf(stderr, "linht-m17: no random numbers for a key\n");
        return -1;
    }
    tohex(key, 32, hex);
    memset(key, 0, sizeof(key));
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return -1;
    if (write(fd, hex, 64) != 64 || write(fd, "\n", 1) != 1 || fsync(fd) || close(fd)) {
        unlink(tmp);
        return -1;
    }
    memset(hex, 0, sizeof(hex));
    if (rename(tmp, SIGN_KEY))
        return -1;
    tohex(pub, 64, pubhex);
    return sign_pub_put(call, pubhex);
}

int sign_pub_own(char pubhex[129])
{
    uint8_t key[32], pub[64];
    int r = -1;

    if (sign_key_load(key) == 0 && uECC_compute_public_key(key, pub, uECC_secp256r1())) {
        tohex(pub, 64, pubhex);
        r = 0;
    }
    memset(key, 0, sizeof(key));
    return r;
}

bool sign_verify(const uint8_t pub[64], const uint8_t hash[32], const uint8_t sig[64])
{
    return uECC_verify(pub, hash, 32, sig, uECC_secp256r1()) == 1;
}
