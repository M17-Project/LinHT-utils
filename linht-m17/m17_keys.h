/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The M17 encryption keys of the LinHT (M17 spec, Encryption Types): AES
 * keys of 128, 192 or 256 bits and scrambler seeds of 8, 16 or 24 bits.
 * Written by linht-menu (M17 SET, Cipher keys), read by linht-m17 at each
 * call and transmission. The key in use is the one whose name is in
 * settings.yaml, channels.vfo_0.extra.encr_key (null: no encryption), for both
 * directions: M17 sends no key identifier. Header only.
 *
 * /var/lib/linht/m17-cipher-keys, mode 0600 (kept across system updates), one key
 * a line, '#' starts a comment:
 *   aes128 NAME KEY    KEY 32 hexadecimal digits (48 for aes192, 64 aes256)
 *   scr8 NAME SEED     SEED 2 hexadecimal digits (4 for scr16, 6 scr24),
 *                      not all zero
 * NAME is up to 12 letters, digits, '-' or '_'.
 *
 * Encrypted transmissions may be illegal where you are, for example on the
 * amateur radio bands of many countries. The user is responsible for
 * checking the local rules.
 */
#ifndef M17_KEYS_H
#define M17_KEYS_H

#include <ctype.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define M17_KEYS_FILE "/var/lib/linht/m17-cipher-keys"
#define MK_MAX 32
#define MK_NAME 12

struct m17_key {
    char name[MK_NAME + 1];
    bool aes;     /* else the scrambler */
    int bits;     /* AES 128, 192, 256, scrambler 8, 16, 24 */
    uint8_t k[32];
};

static inline bool mk_bits_ok(bool aes, int bits)
{
    return aes ? bits == 128 || bits == 192 || bits == 256 : bits == 8 || bits == 16 || bits == 24;
}

/* the M17 encryption subtype of the key: 0, 1, 2 */
static inline int mk_subtype(const struct m17_key *k)
{
    return k->aes ? (k->bits - 128) / 64 : k->bits / 8 - 1;
}

static inline bool mk_name_ok(const char *s)
{
    size_t n = strlen(s);

    if (n == 0 || n > MK_NAME)
        return false;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]) && s[i] != '-' && s[i] != '_')
            return false;
    return true;
}

/* bits / 4 hex digits to bytes, false if not exactly that (or an all-zero seed) */
static inline bool mk_from_hex(const char *s, bool aes, int bits, uint8_t k[32])
{
    int n = bits / 4, any = 0;

    if ((int)strlen(s) != n || !mk_bits_ok(aes, bits))
        return false;
    memset(k, 0, 32);
    for (int i = 0; i < n; i++) {
        int c = toupper((unsigned char)s[i]), v;
        if (c >= '0' && c <= '9')
            v = c - '0';
        else if (c >= 'A' && c <= 'F')
            v = c - 'A' + 10;
        else
            return false;
        k[i / 2] |= (uint8_t)(i & 1 ? v : v << 4);
        any |= v;
    }
    return aes || any; /* an all-zero seed does not scramble */
}

static inline void mk_to_hex(const struct m17_key *k, char s[65])
{
    for (int i = 0; i < k->bits / 8; i++)
        snprintf(s + 2 * i, 3, "%02X", k->k[i]);
}

/* the scrambler seed as a number, MSB first */
static inline uint32_t mk_seed(const struct m17_key *k)
{
    uint32_t s = 0;

    for (int i = 0; i < k->bits / 8; i++)
        s = s << 8 | k->k[i];
    return s;
}

/* one line, false for an empty, a comment or a wrong one */
static inline bool mk_parse(const char *line, struct m17_key *t)
{
    char type[8], name[32], hex[80];

    memset(t, 0, sizeof(*t));
    if (sscanf(line, "%7s %31s %79s", type, name, hex) != 3 || type[0] == '#')
        return false;
    if (!strncmp(type, "aes", 3))
        t->aes = true;
    else if (strncmp(type, "scr", 3))
        return false;
    t->bits = atoi(type + 3);
    if (!mk_name_ok(name) || !mk_from_hex(hex, t->aes, t->bits, t->k))
        return false;
    snprintf(t->name, sizeof(t->name), "%s", name);
    return true;
}

/* the keys of the file, their number (0 without a file) */
static inline int mk_load(const char *path, struct m17_key *keys, int max)
{
    FILE *f = fopen(path, "r");
    char line[160];
    int n = 0;

    if (!f)
        return 0;
    while (n < max && fgets(line, sizeof(line), f))
        if (mk_parse(line, &keys[n]))
            n++;
    memset(line, 0, sizeof(line));
    fclose(f);
    return n;
}

/* the key of this name, false if there is none */
static inline bool mk_find(const char *path, const char *name, struct m17_key *out)
{
    struct m17_key k[MK_MAX];
    int n = name && name[0] ? mk_load(path, k, MK_MAX) : 0;
    bool ok = false;

    for (int i = 0; i < n && !ok; i++)
        if (!strcmp(k[i].name, name)) {
            *out = k[i];
            ok = true;
        }
    memset(k, 0, sizeof(k));
    return ok;
}

/* the file, written anew and readable by root only */
static inline bool mk_save(const char *path, const struct m17_key *keys, int n)
{
    char tmp[256], hex[65];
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
    fprintf(f, "# M17 encryption keys (linht-menu: M17 SET, Cipher keys)\n");
    for (int i = 0; i < n; i++) {
        mk_to_hex(&keys[i], hex);
        fprintf(f, "%s%d %s %s\n", keys[i].aes ? "aes" : "scr", keys[i].bits, keys[i].name, hex);
    }
    memset(hex, 0, sizeof(hex));
    ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok &= fclose(f) == 0;
    return ok && rename(tmp, path) == 0;
}

#endif
