/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-clock: sets the system clock and the battery-backed RTC once.
 *
 *   linht-clock ntp [SERVER ...]   from the first time server that answers
 *   linht-clock ahead SECONDS      the clock is SECONDS ahead (negative:
 *                                  behind), somebody else has measured it
 *   linht-clock ... -n             only say it, set nothing
 *
 * The radio has no network of its own, so there is no NTP service: linht-menu
 * (Setup) and linht-web call this when the user asks for it. One line on
 * stdout, exit code 0: "SOURCE +0.213 s set" or "SOURCE +0.213 s". The number
 * is how far the clock was ahead.
 */
#include <errno.h>
#include <math.h>
#include <netdb.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "../gnssd/tty.h" /* rtc_set_from_system() */

#define RTC "/dev/rtc1"
#define NTP_UNIX 2208988800u /* seconds from 1900 to 1970 */
#define SAMPLES 4
#define TIMEOUT_MS 1500
#define LIMIT_S 8 /* for all of it: somebody waits for the answer */

/* the observatory in Borowiec, the Central Office of Measures in Warsaw,
 * and NASK */
static const char *const servers[] = { "vega.cbk.poznan.pl", "tempus1.gum.gov.pl", "tempus2.gum.gov.pl",
                                       "ntp.nask.pl" };

static double now_s(void)
{
    struct timespec t;

    clock_gettime(CLOCK_REALTIME, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static double get_ts(const uint8_t *p)
{
    uint32_t s = 0, f = 0;

    for (int i = 0; i < 4; i++) {
        s = s << 8 | p[i];
        f = f << 8 | p[4 + i];
    }
    /* from 2036 on the seconds start again at 0 */
    return (s < 0x80000000u ? s + 4294967296.0 : (double)s) - NTP_UNIX + f / 4294967296.0;
}

/* one question. The offset is how far our clock is ahead */
static bool ask(int fd, double *off, double *delay)
{
    uint8_t q[48] = { 0x23 }, a[68]; /* version 4, client */
    const double t1 = now_s();

    /* something to know the answer by, as the spec wants it */
    for (int i = 40; i < 48; i++)
        q[i] = (uint8_t)((uint64_t)(t1 * 1e6) >> (8 * (i - 40)) ^ 0x5a);
    if (send(fd, q, sizeof(q), 0) != sizeof(q))
        return false;
    for (;;) {
        const ssize_t n = recv(fd, a, sizeof(a), 0);
        const double t4 = now_s();
        if (n < 0)
            return false; /* nothing in time, or no way there */
        if (n < 48 || memcmp(a + 24, q + 40, 8)) /* an answer to an older one */
            continue;
        /* a server, that is synchronised itself */
        if ((a[0] & 7) != 4 || (a[0] >> 6) == 3 || a[1] < 1 || a[1] > 15)
            return false;
        const double t2 = get_ts(a + 32), t3 = get_ts(a + 40);
        *off = ((t1 - t2) + (t4 - t3)) / 2;
        *delay = (t4 - t1) - (t3 - t2);
        return *delay > -0.001;
    }
}

/* no_net: not even the name could be looked up */
static bool ntp(const char *host, double *off, bool *no_net)
{
    struct addrinfo hint = { .ai_socktype = SOCK_DGRAM }, *list;
    double best = 1e9;

    const int r = getaddrinfo(host, "123", &hint, &list);
    *no_net = r == EAI_AGAIN;
    if (r != 0)
        return false;
    for (struct addrinfo *i = list; i && best > 1e8; i = i->ai_next) {
        const struct timeval to = { TIMEOUT_MS / 1000, TIMEOUT_MS % 1000 * 1000 };
        const int fd = socket(i->ai_family, i->ai_socktype | SOCK_CLOEXEC, i->ai_protocol);
        if (fd < 0)
            continue;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof(to));
        if (connect(fd, i->ai_addr, i->ai_addrlen) == 0)
            for (int k = 0; k < SAMPLES; k++) {
                double o, d;
                if (!ask(fd, &o, &d))
                    break;
                if (d < best) { /* the fastest answer is the best one */
                    best = d;
                    *off = o;
                }
                usleep(100000);
            }
        close(fd);
    }
    freeaddrinfo(list);
    return best < 1;
}

static void too_long(int s)
{
    static const char m[] = "linht-clock: no answer in time\n";

    (void)s;
    if (write(STDERR_FILENO, m, sizeof(m) - 1) < 0) {
        /* nobody to tell */
    }
    _exit(2);
}

static int set(const char *from, double off, bool only_say)
{
    const double t = now_s() - off;

    /* 2026 to 2100: anything else is a mistake */
    if (!isfinite(t) || t < 1767225600.0 || t > 4102444800.0) {
        fprintf(stderr, "linht-clock: %s says a time that cannot be right\n", from);
        return 1;
    }
    if (!only_say) {
        const double n = now_s() - off;
        const struct timespec ts = { (time_t)floor(n), (long)((n - floor(n)) * 1e9) };
        if (clock_settime(CLOCK_REALTIME, &ts) != 0) {
            fprintf(stderr, "linht-clock: the clock cannot be set: %s\n", strerror(errno));
            return 1;
        }
        const int r = rtc_set_from_system(RTC, 0, NULL); /* waits for the next second */
        if (r < 0) {
            fprintf(stderr, "linht-clock: " RTC " cannot be set: %s\n", strerror(-r));
            return 1;
        }
    }
    printf("%s %+.3f s%s\n", from, off, only_say ? "" : " set");
    return 0;
}

int main(int argc, char **argv)
{
    bool only_say = false;
    int n = 0;
    double off;

    setenv("RES_OPTIONS", "timeout:1 attempts:1", 0); /* the DNS takes half a minute else */
    signal(SIGALRM, too_long);
    alarm(LIMIT_S);
    for (int i = 1; i < argc; i++) /* the options out of the way */
        if (!strcmp(argv[i], "-n"))
            only_say = true;
        else
            argv[++n] = argv[i];
    if (n == 2 && !strcmp(argv[1], "ahead")) {
        char *e;
        off = strtod(argv[2], &e);
        if (*argv[2] && !*e)
            return set("by hand", off, only_say);
    } else if (n >= 1 && !strcmp(argv[1], "ntp")) {
        bool no_net;
        const int m = n > 1 ? n - 1 : (int)(sizeof(servers) / sizeof(servers[0]));
        for (int i = 0; i < m; i++) {
            const char *h = n > 1 ? argv[2 + i] : servers[i];
            if (ntp(h, &off, &no_net))
                return set(h, off, only_say);
            fprintf(stderr, "linht-clock: no answer from %s\n", h);
            if (no_net) { /* both name servers were asked: the others take as long */
                fprintf(stderr, "linht-clock: no network\n");
                break;
            }
        }
        return 2;
    }
    if (n < 1 || strcmp(argv[1], "ntp"))
        fprintf(stderr, "usage: linht-clock ntp [SERVER ...] | ahead SECONDS  [-n: set nothing]\n");
    return 1;
}
