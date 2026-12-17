/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-menu: FART, the IP packet network.
 *
 * fartd runs as linht-fart.service (meta-linht-software, recipe fart). Its
 * settings go into radio.ini, which its configuration includes, its state
 * comes from its control socket: one command a datagram, the answer is
 * lines "section.key=value" and table rows "neighbour key=value ...".
 * It always starts with the transmitter off.
 */
#include "fart.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define UNIT "linht-fart.service"
#define SOCK "/run/linht-fart/fartd.ctl"
#define DIR_VAR "/var/lib/linht-fart"
#define INI DIR_VAR "/radio.ini"
#define INI_PKG "/usr/share/linht-fart/fartd.ini"
#define STAT_RX "/sys/class/net/radio0/statistics/rx_bytes"
#define STAT_TX "/sys/class/net/radio0/statistics/tx_bytes"

const struct fart_lev fart_level[FART_LEVELS] = {
    { 2, "50 mW" }, { 3, "100 mW" }, { 4, "500 mW" }, { 5, "1 W" }, { 6, "2 W" },
};

const struct fart_prof fart_prof[FART_PROFILES + 1] = {
    { "", 0, 0 },
    { "GMSK", 25, 14 }, { "QPSK", 25, 24 }, { "16QAM 1/2", 25, 30 }, { "16QAM", 25, 44 },
    { "64QAM", 25, 60 }, { "256QAM", 25, 88 },
    { "QPSK 1/2", 110, 73 }, { "QPSK", 110, 114 }, { "16QAM 1/2", 110, 142 },
    { "16QAM", 110, 231 }, { "64QAM", 110, 314 }, { "64QAM 5/6", 110, 349 }, { "256QAM", 110, 400 },
    { "64QAM", 350, 1010 }, { "64QAM 5/6", 350, 1080 },
};

struct fart_state fart;

static double now_mono(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

/* one command, the answer into out; false: no fartd, or it refused */
static bool ask(const char *cmd, char *out, size_t n)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = SOCK };
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    struct pollfd p = { .fd = fd, .events = POLLIN };
    ssize_t k = -1;

    if (fd < 0)
        return false;
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0 &&
        send(fd, cmd, strlen(cmd), MSG_NOSIGNAL) > 0 && poll(&p, 1, 300) > 0)
        k = recv(fd, out, n - 1, 0);
    close(fd);
    if (k < 0)
        return false;
    out[k] = '\0';
    return strncmp(out, "error", 5) != 0;
}

/* the value of "key=" in a text of lines or in one row, key with its section */
static bool val(const char *t, const char *key, char *out, size_t n)
{
    size_t kl = strlen(key);

    for (const char *p = t; (p = strstr(p, key)); p += kl) {
        if ((p == t || p[-1] == '\n' || p[-1] == ' ') && p[kl] == '=') {
            size_t l = strcspn(p + kl + 1, " \n");
            snprintf(out, n, "%.*s", (int)l, p + kl + 1);
            return true;
        }
    }
    return false;
}

static double num(const char *t, const char *key, double def)
{
    char v[40], *e;

    if (!val(t, key, v, sizeof(v)))
        return def;
    double d = strtod(v, &e);
    return e == v ? def : d;
}

static double file_num(const char *path)
{
    FILE *f = fopen(path, "r");
    double v = -1;

    if (f) {
        if (fscanf(f, "%lf", &v) != 1)
            v = -1;
        fclose(f);
    }
    return v;
}

void fart_clamp(struct fart_set *s)
{
    if (s->profile < 1 || s->profile > FART_PROFILES)
        s->profile = 1;
    if (s->level < 0 || s->level >= FART_LEVELS)
        s->level = 0;
    long half = fart_prof[s->profile].khz * 500L + 500;
    if (s->hz < FART_HZ_MIN + half)
        s->hz = FART_HZ_MIN + half;
    if (s->hz > FART_HZ_MAX - half)
        s->hz = FART_HZ_MAX - half;
}

static long corr_hz(double ppm, long hz)
{
    return lround(ppm * 1e-6 * (double)hz);
}

/* the sample rate of the SX1255 */
static int prof_rate(int profile)
{
    return profile < 7 ? 125000 : profile < 14 ? 250000 : 500000;
}

/* The ctl_cmd line of the package with the SX1255 rate of the profile: the
 * RF path helper gets the rate at its start, from its command line only. */
static bool write_ctl_cmd(FILE *f, int khz)
{
    FILE *p = fopen(INI_PKG, "r");
    char line[1024];
    bool ok = false;

    if (!p)
        return false;
    while (!ok && fgets(line, sizeof(line), p)) {
        char *q = strstr(line, "--rate "), *e;

        if (strncmp(line, "ctl_cmd", 7) || !q || !strchr(line, '\n'))
            continue;
        q += strlen("--rate ");
        strtol(q, &e, 10);
        ok = e > q && fprintf(f, "%.*s%d%s", (int)(q - line), line, khz, e) > 0;
    }
    fclose(p);
    return ok;
}

static bool write_ini(const char *call, double ppm, const struct fart_set *s)
{
    FILE *f = fopen(INI ".tmp", "w");
    int rate = prof_rate(s->profile);
    bool ok;

    if (!f)
        return false;
    fprintf(f, "# written by linht-menu (FART SET), do not edit\n"
               "[station]\ncallsign = %s\n"
               "[radio]\ncenter_hz = %ld\nfreq_corr_hz = %ld\n"
               "# the receiver also runs with the transmitter off, the charger quiet\n"
               "active = always\nrx_sleep = no\n"
               "# of the profile, fartd sets them by itself only while it runs\n"
               "radio_rate = %d\nblock_len = %d\n",
            call, s->hz, corr_hz(ppm, s->hz), rate,
            /* bursts start on blocks: 1.024 ms, at 500 kS/s 0.512 ms, else the
             * gaps between them take a fifth of the time */
            rate == 125000 ? 64 : 256);
    ok = write_ctl_cmd(f, rate / 1000);
    fprintf(f, "[txpower]\npa_allow = yes\nindex = %d\n"
               "[phy]\nprofile = %d\n"
               "# a spur of the radio itself, 15 to 24 dB, is no foreign carrier:\n"
               "# with the default of FART it stopped the transmitter for up to 10 s\n"
               "[busy]\ncarrier_db = 30\nshare_pct = 60\nclear_pct = 40\n"
               "# the menu switches the transmitter on\n"
               "[safety]\ntx_enable = no\n",
            fart_level[s->level].index, s->profile);
    /* read at the start only: a profile chosen while FART runs keeps the
     * queue of the old one */
    if (rate == 500000)
        fprintf(f, "# 1 Mbit/s needs more than the default queue of 32 packets, it is\n"
                   "# about 10 %% faster with 128\n"
                   "[mac]\nqueue_limit = 128\nqos_target_ms = 300\n");
    ok &= fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok &= fclose(f) == 0;
    return ok && rename(INI ".tmp", INI) == 0;
}

bool fart_start(const char *call, double ppm, const struct fart_set *s)
{
    memset(&fart, 0, sizeof(fart));
    if (system("mkdir -p -m 700 " DIR_VAR) != 0 || !write_ini(call, ppm, s))
        return false;
    fart.on = true;
    fart.profile = s->profile;
    fart.hz = s->hz;
    if (system("systemctl reset-failed " UNIT " 2>/dev/null; systemctl start --no-block " UNIT) != 0)
        fart.failed = true;
    return !fart.failed;
}

static void ended(void)
{
    if (system("systemctl start --no-block linht-zmq-proxy.service") != 0)
        fprintf(stderr, "linht-menu: linht-zmq-proxy did not start\n");
    memset(&fart, 0, sizeof(fart));
}

void fart_stop(bool wait)
{
    if (!fart.on)
        return;
    if (system(wait ? "systemctl stop " UNIT : "systemctl stop --no-block " UNIT) != 0)
        fprintf(stderr, "linht-menu: could not stop " UNIT "\n");
    if (wait)
        ended();
    else
        fart.stopping = true;
}

/* The profiles of this fartd, once. */
static void count_profiles(void)
{
    char t[8192];
    int n = 0;

    if (fart.profiles || !ask("profiles", t, sizeof(t)))
        return;
    for (const char *p = t; (p = strstr(p, "profile id=")); p++)
        n++;
    fart.profiles = n < 1 ? 13 : n > FART_PROFILES ? FART_PROFILES : n;
}

/* Without a TX DC correction for the level fartd sends nothing and says so
 * only in its log. It looks for one when the transmitter goes on and at a
 * new level, which takes up to 8 s. */
static void check_power(void)
{
    static double since;
    char t[8192];

    if (!fart.tx || !ask("txpower", t, sizeof(t)) || num(t, "txpower.txdc_ok", 1) > 0)
        since = 0;
    else if (since == 0)
        since = now_mono();
    fart.no_power = since > 0 && now_mono() - since > 10;
}

static void neighbours(void)
{
    static char t[65536];

    fart.n = 0;
    if (!ask("neighbours", t, sizeof(t)))
        return;
    for (char *l = strtok(t, "\n"); l && fart.n < FART_NB_MAX; l = strtok(NULL, "\n")) {
        struct fart_nb *b = &fart.nb[fart.n];
        char v[40];

        if (strncmp(l, "neighbour ", 10))
            continue;
        if (!val(l, "callsign", b->call, sizeof(b->call)) || !strcmp(b->call, "-"))
            val(l, "addr", b->call, sizeof(b->call));
        snprintf(b->ip, sizeof(b->ip), "-");
        if (val(l, "ipv4", v, sizeof(v))) {
            v[strcspn(v, "/")] = '\0';
            snprintf(b->ip, sizeof(b->ip), "%.19s", v);
        }
        b->snr = (float)num(l, "snr_db", NAN);
        b->age = (int)num(l, "last_heard_s", 0);
        fart.n++;
    }
}

void fart_poll(void)
{
    static double at, rx0, tx0;
    static int silent;
    char t[8192], v[40];

    if (!fart.on)
        return;
    if (fart.stopping) {
        /* is-active: 0 active, 3 also while it is deactivating */
        if (system("case $(systemctl show -p ActiveState --value " UNIT ") in "
                   "inactive|failed) exit 0;; esac; exit 1") == 0)
            ended();
        return;
    }
    if (!ask("status", t, sizeof(t))) {
        fart.up = false;
        fart.n = 0;
        /* it needs about a second to start */
        if (++silent >= 3 && system("systemctl is-active -q " UNIT) != 0)
            fart.failed = true;
        return;
    }
    silent = 0;
    fart.up = true;
    fart.failed = false;
    fart.tx = num(t, "status.tx_enable", 0) > 0;
    fart.air = num(t, "status.tx_active", 0) > 0;
    fart.profile = (int)num(t, "status.phy_profile", fart.profile);
    if (fart.profile < 1 || fart.profile > FART_PROFILES)
        fart.profile = 1;
    fart.hz = (long)num(t, "status.rf_center_hz", (double)fart.hz);
    if (!val(t, "status.tx_inhibit_reason", fart.inhibit, sizeof(fart.inhibit)))
        fart.inhibit[0] = '\0';
    fart.ip[0] = '\0';
    if (val(t, "status.ipv4", v, sizeof(v))) {
        v[strcspn(v, "/")] = '\0';
        snprintf(fart.ip, sizeof(fart.ip), "%.19s", v);
    }

    double n = now_mono(), r = file_num(STAT_RX), x = file_num(STAT_TX), d = n - at;
    if (at > 0 && d > 0.2 && d < 5 && r >= rx0 && x >= tx0 && rx0 >= 0 && tx0 >= 0) {
        fart.rx_kbps = (float)((r - rx0) * 8e-3 / d);
        fart.tx_kbps = (float)((x - tx0) * 8e-3 / d);
    } else {
        fart.rx_kbps = fart.tx_kbps = 0;
    }
    at = n;
    rx0 = r;
    tx0 = x;
    count_profiles();
    check_power();
    neighbours();
}

bool fart_tx(bool on)
{
    char t[1024];

    if (!ask(on ? "tx on" : "tx off", t, sizeof(t)))
        return false;
    fart_poll();
    return fart.tx == on;
}

bool fart_apply(const char *call, double ppm, const struct fart_set *s)
{
    char c[64], t[8192];
    bool ok = write_ini(call, ppm, s);

    if (!fart.up)
        return ok;
    /* a narrow profile first when leaving the edge of the band */
    snprintf(c, sizeof(c), "profile %d", s->profile);
    if (s->profile != fart.profile && s->profile < 7)
        ok &= ask(c, t, sizeof(t));
    if (s->hz != fart.hz) {
        char f[64];
        snprintf(f, sizeof(f), "freq %ld %ld", s->hz, corr_hz(ppm, s->hz));
        ok &= ask(f, t, sizeof(t));
    }
    if (s->profile != fart.profile && s->profile >= 7)
        ok &= ask(c, t, sizeof(t));
    snprintf(c, sizeof(c), "txpower %d", fart_level[s->level].index);
    ok &= ask(c, t, sizeof(t));
    return ok;
}
