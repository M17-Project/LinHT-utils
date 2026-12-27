/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-power-log: what the radio draws, and what it was doing, once a
 * second as CSV, for finding where the battery goes.
 *
 *   linht-power-log [FILE]   (default /var/lib/linht/power.csv, appended)
 *
 * The battery values come from linht-chargerd over D-Bus (it measures once a
 * second), not from "linht-chargerd status": starting a process a second
 * would itself show in the current. Run it as a unit so that it goes on
 * when USB, and with it SSH, is gone:
 *
 *   systemd-run --unit=linht-power-log /usr/bin/linht-power-log
 *   systemctl stop linht-power-log
 *
 * Columns: time (Unix), usb (1 on USB power), battery V, A, W (as
 * linht-chargerd gives them), state of charge %, CPU % (all cores, the
 * last second), LCD backlight duty (0 dark), the menu's mode, the radio
 * programs running (analog, m17, tetra, zmq_proxy, som_rx).
 */
#include <dirent.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>

#define SVC "org.m17project.linht.Charger1"
#define OBJ "/org/m17project/linht/Charger1"
#define LCD_PWM_DEV "424e0000.pwm" /* TPM3, channel 3: the LCD backlight */
#define MENU_STATE "/var/lib/linht/menu-state"

static volatile sig_atomic_t quit;

static void on_signal(int s)
{
    (void)s;
    quit = 1;
}

static double prop_d(sd_bus *b, const char *name)
{
    double v = -1;

    if (sd_bus_get_property_trivial(b, SVC, OBJ, SVC, name, NULL, 'd', &v) < 0)
        return -1;
    return v;
}

static int prop_b(sd_bus *b, const char *name)
{
    int v = 0;

    if (sd_bus_get_property_trivial(b, SVC, OBJ, SVC, name, NULL, 'b', &v) < 0)
        return -1;
    return v;
}

static long read_long(const char *path)
{
    FILE *f = fopen(path, "r");
    long v = -1;

    if (f) {
        if (fscanf(f, "%ld", &v) != 1)
            v = -1;
        fclose(f);
    }
    return v;
}

/* the busy share of all cores since the last call */
static int cpu_use(void)
{
    static unsigned long long pt, pi;
    unsigned long long v[8] = { 0 }, t = 0;
    FILE *f = fopen("/proc/stat", "r");
    int r = -1;

    if (!f)
        return -1;
    if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3],
               &v[4], &v[5], &v[6], &v[7]) == 8) {
        for (int i = 0; i < 8; i++)
            t += v[i];
        unsigned long long idle = v[3] + v[4];
        if (pt && t > pt)
            r = (int)(100 * ((t - pt) - (idle - pi)) / (t - pt));
        pt = t;
        pi = idle;
    }
    fclose(f);
    return r;
}

/* the LCD backlight duty file: the pwmchip number depends on the kernel */
static const char *lcd_duty(void)
{
    static char path[128];
    DIR *d;
    struct dirent *e;

    if (path[0])
        return path;
    if (!(d = opendir("/sys/class/pwm")))
        return "";
    while ((e = readdir(d))) {
        char l[300], p[96];
        snprintf(p, sizeof(p), "/sys/class/pwm/%.64s", e->d_name);
        ssize_t k = readlink(p, l, sizeof(l) - 1);
        if (!strncmp(e->d_name, "pwmchip", 7) && k > 0) {
            l[k] = '\0';
            if (strstr(l, "/" LCD_PWM_DEV "/")) {
                snprintf(path, sizeof(path), "%s/pwm3/duty_cycle", p);
                break;
            }
        }
    }
    closedir(d);
    return path;
}

static void menu_mode(char *m, size_t n)
{
    FILE *f = fopen(MENU_STATE, "r");
    char l[64];

    snprintf(m, n, "-");
    if (!f)
        return;
    while (fgets(l, sizeof(l), f))
        if (!strncmp(l, "mode: ", 6)) {
            l[strcspn(l, "\r\n")] = '\0';
            snprintf(m, n, "%.15s", l + 6);
            break;
        }
    fclose(f);
}

/* which of the radio programs run: a short list, "-" for none */
static void programs(char *out, size_t n)
{
    static const char *const names[] = { "linht-analog", "linht-dapnet", "linht-aprs", "linht-dmr", "linht-ysf",
                                         "linht-nxdn", "linht-dstar", "linht-dpmr", "linht-m17", "linht-tetra",
                                         "linht-zmq-proxy" };
    static const char *const shown[] = { "analog", "dapnet", "aprs", "dmr", "ysf", "nxdn", "dstar", "dpmr", "m17",
                                         "tetra", "zmq_proxy" };
    enum { NP = sizeof(names) / sizeof(names[0]) };
    bool on[NP + 1] = { 0 }; /* and som_rx */
    DIR *d = opendir("/proc");
    struct dirent *e;

    while (d && (e = readdir(d))) {
        char p[64], c[32] = "";
        if (e->d_name[0] < '1' || e->d_name[0] > '9')
            continue;
        snprintf(p, sizeof(p), "/proc/%.20s/comm", e->d_name);
        FILE *f = fopen(p, "r");
        if (!f)
            continue;
        if (fgets(c, sizeof(c), f))
            c[strcspn(c, "\n")] = '\0';
        fclose(f);
        for (int i = 0; i < NP; i++)
            if (!strcmp(c, names[i]))
                on[i] = true;
        if (!strcmp(c, "python3")) { /* som_rx of SATS: its command line */
            snprintf(p, sizeof(p), "/proc/%.20s/cmdline", e->d_name);
            if ((f = fopen(p, "r"))) {
                char cl[256];
                size_t k = fread(cl, 1, sizeof(cl) - 1, f);
                cl[k] = '\0';
                for (size_t i = 0; i < k; i++)
                    if (!cl[i])
                        cl[i] = ' ';
                if (strstr(cl, "som_rx") || strstr(cl, "som_fm"))
                    on[NP] = true;
                fclose(f);
            }
        }
    }
    if (d)
        closedir(d);
    out[0] = '\0';
    for (int i = 0; i <= NP; i++)
        if (on[i])
            snprintf(out + strlen(out), n - strlen(out), "%s%s", out[0] ? "+" : "",
                     i < NP ? shown[i] : "som_rx");
    if (!out[0])
        snprintf(out, n, "-");
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "/var/lib/linht/power.csv";
    FILE *out = fopen(path, "a");
    sd_bus *b = NULL;

    if (!out || sd_bus_open_system(&b) < 0) {
        fprintf(stderr, "linht-power-log: %s\n", out ? "no system bus" : path);
        return 1;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    if (ftell(out) == 0)
        fprintf(out, "time,usb,vbat,ibat,pbat,soc,cpu,lcd,mode,programs\n");
    cpu_use();
    while (!quit) {
        char m[16], pr[64];

        sleep(1);
        menu_mode(m, sizeof(m));
        programs(pr, sizeof(pr));
        fprintf(out, "%ld,%d,%.3f,%.4f,%.3f,%.1f,%d,%ld,%s,%s\n", (long)time(NULL),
                prop_b(b, "UsbPresent"), prop_d(b, "BatteryVoltage"), prop_d(b, "BatteryCurrent"),
                prop_d(b, "BatteryPower"), prop_d(b, "StateOfChargePercent"), cpu_use(),
                read_long(lcd_duty()), m, pr);
        fflush(out);
    }
    fclose(out);
    sd_bus_unref(b);
    return 0;
}
