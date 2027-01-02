/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-menu: FART, the IP packet network.
 *
 * FART has its own screen, fart-field-ui. Two programs cannot share the
 * display, so linht-fart-ui.service (meta-linht-software, recipe fart)
 * conflicts with the menu: its start ends the menu, its end starts the
 * menu again, also after a crash. fartd (linht-fart.service) runs only as
 * long as the UI does and starts with the transmitter off.
 *
 * The files in /var/lib/linht-fart, read by fartd in this order:
 *   fartd.ini   the one of the package with the callsign of the LinHT. The
 *               node address and the signing mode set in the UI stay.
 *   linht.ini   what the LinHT needs, written at every start
 *   radio.ini   frequency, profile and PA lock, written by the UI. The menu
 *               only puts the frequency correction of the LinHT in.
 */
#include "fart.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define UNIT "linht-fart-ui.service"
#define DIR_VAR "/var/lib/linht-fart"
#define INI DIR_VAR "/fartd.ini"
#define LINHT_INI DIR_VAR "/linht.ini"
#define RADIO_INI DIR_VAR "/radio.ini"
#define LEVEL_FILE DIR_VAR "/txpower-level"
#define INI_PKG "/usr/share/linht-fart/fartd.ini"
#define OLD_MARK "# written by linht-menu" /* a radio.ini of older menus */

static const struct {
    int index, dbm; /* of the power levels of FART's configuration */
    const char *name;
} level[FART_LEVELS] = { { 2, 17, "50mW" }, { 3, 20, "100mW" }, { 4, 27, "500mW" }, { 5, 30, "1W" }, { 6, 33, "2W" } };

/* a line "key = value" of an ini file: the key, and the value without a
 * comment. A section line changes sec. */
static bool ini_line(const char *line, char sec[32], char key[48], char *val, size_t n)
{
    const char *p = line + strspn(line, " \t");

    if (*p == '[') {
        sscanf(p, "[%31[^]]", sec);
        return false;
    }
    size_t k = strcspn(p, " \t=#;\n");
    const char *v = p + k + strspn(p + k, " \t");
    if (k == 0 || k > 47 || *v != '=')
        return false;
    snprintf(key, 48, "%.*s", (int)k, p);
    v += 1 + strspn(v + 1, " \t");
    size_t l = strcspn(v, "\n");
    for (size_t i = 1; i < l; i++)
        if ((v[i] == '#' || v[i] == ';') && (v[i - 1] == ' ' || v[i - 1] == '\t'))
            l = i;
    while (l > 0 && (v[l - 1] == ' ' || v[l - 1] == '\t'))
        l--;
    snprintf(val, n, "%.*s", (int)l, v);
    return true;
}

/* the last value of a key, false without it */
static bool ini_get(const char *path, const char *section, const char *name, char *out, size_t n)
{
    FILE *f = fopen(path, "r");
    char line[1024], sec[32] = "", key[48], val[1024];
    bool got = false;

    if (!f)
        return false;
    while (fgets(line, sizeof(line), f)) {
        if (ini_line(line, sec, key, val, sizeof(val)) && !strcmp(sec, section) && !strcmp(key, name)) {
            snprintf(out, n, "%s", val);
            got = true;
        }
    }
    fclose(f);
    return got;
}

struct change {
    const char *section, *key, *val;
};

/* a copy of an ini file with other values of some keys */
static bool ini_copy(const char *from, const char *to, const struct change *c, int nc)
{
    char tmp[128], line[1024], sec[32] = "", key[48], val[1024];
    FILE *in = fopen(from, "r"), *out;
    bool ok = true;

    if (!in)
        return false;
    snprintf(tmp, sizeof(tmp), "%s.tmp", to);
    out = fopen(tmp, "w");
    if (!out) {
        fclose(in);
        return false;
    }
    while (fgets(line, sizeof(line), in)) {
        int i = nc;
        if (ini_line(line, sec, key, val, sizeof(val)))
            for (i = 0; i < nc && (strcmp(sec, c[i].section) || strcmp(key, c[i].key)); i++)
                ;
        if (i < nc)
            ok &= fprintf(out, "%s = %s\n", c[i].key, c[i].val) > 0;
        else
            ok &= fputs(line, out) >= 0;
    }
    ok &= !ferror(in);
    fclose(in);
    ok &= fflush(out) == 0 && fsync(fileno(out)) == 0;
    ok &= fclose(out) == 0;
    return ok && rename(tmp, to) == 0;
}

static void clamp(struct fart_set *s)
{
    if (s->profile < 1 || s->profile > FART_PROFILES)
        s->profile = 1;
    if (s->level < 0 || s->level >= FART_LEVELS)
        s->level = 0;
    /* the channel inside the band: 25, 110 or 350 kHz */
    long half = (s->profile < 7 ? 25 : s->profile < 14 ? 110 : 350) * 500L + 500;
    if (s->hz < FART_HZ_MIN + half)
        s->hz = FART_HZ_MIN + half;
    if (s->hz > FART_HZ_MAX - half)
        s->hz = FART_HZ_MAX - half;
}

static bool done(FILE *f, const char *tmp, const char *to)
{
    bool ok = fflush(f) == 0 && fsync(fileno(f)) == 0;

    ok &= fclose(f) == 0;
    return ok && rename(tmp, to) == 0;
}

/* The first radio.ini, as the UI writes it. The level goes to the file in
 * which fartd keeps it, an index in radio.ini would win over the UI's. */
static bool first_radio(struct fart_set s)
{
    int rate = s.profile < 7 ? 125000 : s.profile < 14 ? 250000 : 500000;
    char cmd[1024], *q, *e;
    FILE *f;

    clamp(&s);
    if (!ini_get(INI_PKG, "radio", "ctl_cmd", cmd, sizeof(cmd)) || !(q = strstr(cmd, "--rate ")))
        return false;
    q += strlen("--rate ");
    strtol(q, &e, 10);
    f = fopen(RADIO_INI ".tmp", "w");
    if (!f)
        return false;
    fprintf(f, "# Radio settings of the field UI (fart-field-ui, SET screen).\n"
               "[radio]\ncenter_hz = %ld\nfreq_corr_hz = 0\n", s.hz);
    if (rate != 125000) /* the rate of fartd.ini */
        fprintf(f, "radio_rate = %d\nblock_len = 256\nctl_cmd = %.*s%d%s\n", rate, (int)(q - cmd), cmd,
                rate / 1000, e);
    fprintf(f, "[phy]\nprofile = %d\n[txpower]\npa_allow = yes\n", s.profile);
    if (!done(f, RADIO_INI ".tmp", RADIO_INI))
        return false;
    f = fopen(LEVEL_FILE ".tmp", "w");
    if (!f)
        return false;
    /* fartd looks for the name, then for the dBm: a number alone is not enough */
    fprintf(f, "index=%d\nname=%s\ndbm=%d\n", level[s.level].index, level[s.level].name,
            level[s.level].dbm);
    return done(f, LEVEL_FILE ".tmp", LEVEL_FILE);
}

static bool old_radio(void)
{
    FILE *f = fopen(RADIO_INI, "r");
    char line[128] = OLD_MARK;

    if (f) {
        if (!fgets(line, sizeof(line), f))
            snprintf(line, sizeof(line), OLD_MARK); /* empty */
        fclose(f);
    }
    return !strncmp(line, OLD_MARK, strlen(OLD_MARK));
}

static bool write_linht(int profile)
{
    FILE *f = fopen(LINHT_INI ".tmp", "w");

    if (!f)
        return false;
    fprintf(f, "# written by linht-menu at every start of FART, do not edit\n"
               "# the receiver also runs with the transmitter off, the charger quiet\n"
               "[radio]\nactive = always\nrx_sleep = no\n"
               "# a spur of the radio itself, 15 to 24 dB, is no foreign carrier:\n"
               "# with the default of FART it stopped the transmitter for up to 10 s\n"
               "[busy]\ncarrier_db = 30\nshare_pct = 60\nclear_pct = 40\n"
               "# the UI switches the transmitter on with the link\n"
               "[safety]\ntx_enable = no\n"
               "# a newer TCP ACK takes the place of a waiting one: 3 to 4 %% faster\n"
               "# downloads on the profiles 11, 14 and 15 (FART 140c342 and later)\n"
               "[mac]\nack_filter = yes\n");
    if (profile >= 14)
        fprintf(f, "# 1 Mbit/s needs more than the default queue of 32 packets, it is\n"
                   "# about 10 %% faster with 128\n"
                   "queue_limit = 128\nqos_target_ms = 300\n");
    return done(f, LINHT_INI ".tmp", LINHT_INI);
}

static bool configure(const char *call, double ppm, const struct fart_set *first)
{
    char addr[64], mode[64], v[64], corr[24];
    struct change c[3] = { { "station", "callsign", call } };
    int n = 1;

    if (system("mkdir -p -m 700 " DIR_VAR) != 0)
        return false;
    if (ini_get(INI, "station", "address", addr, sizeof(addr)) && addr[0])
        c[n++] = (struct change){ "station", "address", addr };
    if (ini_get(INI, "auth", "mode", mode, sizeof(mode)) && mode[0])
        c[n++] = (struct change){ "auth", "mode", mode };
    if (!ini_copy(INI_PKG, INI, c, n))
        return false;
    if (old_radio() && !first_radio(*first))
        return false;
    if (!ini_get(RADIO_INI, "radio", "center_hz", v, sizeof(v)))
        return false;
    snprintf(corr, sizeof(corr), "%ld", lround(ppm * 1e-6 * atof(v)));
    c[0] = (struct change){ "radio", "freq_corr_hz", corr };
    if (!ini_copy(RADIO_INI, RADIO_INI, c, 1))
        return false;
    return write_linht(ini_get(RADIO_INI, "phy", "profile", v, sizeof(v)) ? atoi(v) : 1);
}

bool fart_start(const char *call, double ppm, const struct fart_set *first, const char **why)
{
    if (!configure(call, ppm, first)) {
        *why = "cannot write FART's files";
        return false;
    }
    if (system("systemctl start --no-block " UNIT) != 0) {
        *why = "FART did not start";
        return false;
    }
    return true;
}
