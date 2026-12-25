/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The TETRA air interface keys of the LinHT, for receiving encrypted
 * signalling, SDS and speech (TEA1, TEA2, TEA3). Written by linht-menu
 * (TETRA SET, Cipher keys), read by linht-tetra at its start. Header only.
 *
 * /var/lib/linht/tetra-keys, mode 0600 (kept across system updates), one key
 * a line, '#' starts a comment:
 *   sck N teaA KEY            static cipher key number N (1-32)
 *   cck MCC MNC ID teaA KEY   common cipher key of a network, ID the CCK
 *                             identifier of the cell or - for any
 * A is 1, 2 or 3, KEY the 80 bits as 20 hexadecimal digits.
 */
#ifndef TETRA_KEYS_H
#define TETRA_KEYS_H

#include <ctype.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TETRA_KEYS_FILE "/var/lib/linht/tetra-keys"
#define TK_MAX 40
#define TK_BYTES 10 /* 80 bits */

enum { TK_SCK, TK_CCK };

struct tetra_key {
    int type;      /* TK_SCK, TK_CCK */
    int num;       /* SCK: 1-32 */
    int mcc, mnc;  /* CCK */
    int cck_id;    /* CCK: its identifier, -1 any */
    int alg;       /* 1-3: TEA1-TEA3 */
    uint8_t k[TK_BYTES];
};

/* 20 hex digits to 10 bytes, false if not exactly that */
static inline bool tk_from_hex(const char *s, uint8_t k[TK_BYTES])
{
    if (strlen(s) != 2 * TK_BYTES)
        return false;
    for (int i = 0; i < 2 * TK_BYTES; i++) {
        int c = toupper((unsigned char)s[i]), v;
        if (c >= '0' && c <= '9')
            v = c - '0';
        else if (c >= 'A' && c <= 'F')
            v = c - 'A' + 10;
        else
            return false;
        if (i & 1)
            k[i / 2] |= (uint8_t)v;
        else
            k[i / 2] = (uint8_t)(v << 4);
    }
    return true;
}

static inline void tk_to_hex(const uint8_t k[TK_BYTES], char s[2 * TK_BYTES + 1])
{
    for (int i = 0; i < TK_BYTES; i++)
        snprintf(s + 2 * i, 3, "%02X", k[i]);
}

/* one line, false for an empty, a comment or a wrong one */
static inline bool tk_parse(const char *line, struct tetra_key *t)
{
    char type[8], a[8], b[8], c[8], d[8], hex[64];
    int n;

    memset(t, 0, sizeof(*t));
    n = sscanf(line, "%7s %7s %7s %7s %7s %63s", type, a, b, c, d, hex);
    if (n >= 1 && type[0] == '#')
        return false;
    if (n >= 1 && !strcmp(type, "sck")) {
        /* sck N teaA KEY: the key is the fourth field, read it whole */
        if (sscanf(line, "%7s %7s %7s %63s", type, a, b, hex) != 4)
            return false;
        t->type = TK_SCK;
        t->num = atoi(a);
        if (t->num < 1 || t->num > 32 || strncmp(b, "tea", 3) || !tk_from_hex(hex, t->k))
            return false;
        t->alg = atoi(b + 3);
    } else if (n >= 6 && !strcmp(type, "cck")) {
        t->type = TK_CCK;
        t->mcc = atoi(a);
        t->mnc = atoi(b);
        t->cck_id = !strcmp(c, "-") ? -1 : atoi(c);
        if (t->mcc < 0 || t->mcc > 1023 || t->mnc < 0 || t->mnc > 16383 || strncmp(d, "tea", 3) ||
            !tk_from_hex(hex, t->k))
            return false;
        t->alg = atoi(d + 3);
    } else {
        return false;
    }
    return t->alg >= 1 && t->alg <= 3;
}

/* the keys of the file, their number (0 without a file) */
static inline int tk_load(const char *path, struct tetra_key *keys, int max)
{
    FILE *f = fopen(path, "r");
    char line[160];
    int n = 0;

    if (!f)
        return 0;
    while (n < max && fgets(line, sizeof(line), f))
        if (tk_parse(line, &keys[n]))
            n++;
    fclose(f);
    return n;
}

/* the file, written anew and readable by root only */
static inline bool tk_save(const char *path, const struct tetra_key *keys, int n)
{
    char tmp[256], hex[2 * TK_BYTES + 1];
    int fd;
    FILE *f;
    bool ok;

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return false;
    fchmod(fd, 0600);
    if (!(f = fdopen(fd, "w"))) {
        close(fd);
        return false;
    }
    fprintf(f, "# TETRA air interface keys (linht-menu: TETRA SET, Cipher keys)\n");
    for (int i = 0; i < n; i++) {
        tk_to_hex(keys[i].k, hex);
        if (keys[i].type == TK_SCK)
            fprintf(f, "sck %d tea%d %s\n", keys[i].num, keys[i].alg, hex);
        else if (keys[i].cck_id < 0)
            fprintf(f, "cck %d %d - tea%d %s\n", keys[i].mcc, keys[i].mnc, keys[i].alg, hex);
        else
            fprintf(f, "cck %d %d %d tea%d %s\n", keys[i].mcc, keys[i].mnc, keys[i].cck_id, keys[i].alg, hex);
    }
    memset(hex, 0, sizeof(hex));
    ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok &= fclose(f) == 0;
    return ok && rename(tmp, path) == 0;
}

#endif
