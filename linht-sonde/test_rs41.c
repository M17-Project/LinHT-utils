/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_rs41: the RS41 frame code and demodulator against frames built here
 * in the layout of a real RS41 (made-up serial number and position), with
 * Reed-Solomon errors, and as GFSK with frequency offset, clock error,
 * inverted polarity and noise.
 */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rs41.h"
#include "rs41_dem.h"

static int fails;

static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fails += !ok;
}

static void block(uint8_t *f, int *p, int id, const uint8_t *data, int len)
{
    f[*p] = (uint8_t)id;
    f[*p + 1] = (uint8_t)len;
    memcpy(f + *p + 2, data, (size_t)len);
    uint16_t c = rs41_crc(f + *p + 2, len);
    f[*p + 2 + len] = (uint8_t)c;
    f[*p + 3 + len] = (uint8_t)(c >> 8);
    *p += 4 + len;
}

static void put32(uint8_t *d, int32_t v)
{
    for (int i = 0; i < 4; i++)
        d[i] = (uint8_t)((uint32_t)v >> (8 * i));
}

static void put16(uint8_t *d, int16_t v)
{
    d[0] = (uint8_t)v;
    d[1] = (uint8_t)((uint16_t)v >> 8);
}

/* a descrambled standard frame with Reed-Solomon parity */
static void build(uint8_t *f, uint16_t no, double lat, double lon, double alt)
{
    static const uint8_t sync[8] = { 0x86, 0x35, 0xF4, 0x40, 0x93, 0xDF, 0x1A, 0x60 };
    uint8_t d[0x60];
    int p = 0x39;

    memset(f, 0, RS41_STD_LEN);
    memcpy(f, sync, 8);
    f[0x38] = 0x0F;
    memset(d, 0, sizeof(d)); /* status: frame number, serial, battery 2.9 V */
    d[0] = (uint8_t)no;
    d[1] = (uint8_t)(no >> 8);
    memcpy(d + 2, "X9876543", 8);
    d[10] = 29;
    block(f, &p, 0x79, d, 0x28);
    memset(d, 0, sizeof(d)); /* PTU, not decoded */
    block(f, &p, 0x7A, d, 0x2A);
    memset(d, 0, sizeof(d)); /* GPS time */
    put16(d, 2347);
    put32(d + 2, 123456000);
    block(f, &p, 0x7C, d, 0x1E);
    memset(d, 0, sizeof(d)); /* GPS raw, not decoded */
    block(f, &p, 0x7D, d, 0x59);
    /* GPS position: WGS84 to ECEF in cm, 5 m/s north, 7 m/s up */
    const double a = 6378137.0, fl = 1 / 298.257223563, e2 = fl * (2 - fl);
    double la = lat * M_PI / 180, lo = lon * M_PI / 180;
    double n = a / sqrt(1 - e2 * sin(la) * sin(la));
    double x = (n + alt) * cos(la) * cos(lo), y = (n + alt) * cos(la) * sin(lo);
    double z = (n * (1 - e2) + alt) * sin(la);
    double vn = 5, vu = 7; /* north and up to ECEF */
    double vx = -sin(la) * cos(lo) * vn + cos(la) * cos(lo) * vu;
    double vy = -sin(la) * sin(lo) * vn + cos(la) * sin(lo) * vu;
    double vz = cos(la) * vn + sin(la) * vu;
    memset(d, 0, sizeof(d));
    put32(d, (int32_t)lround(x * 100));
    put32(d + 4, (int32_t)lround(y * 100));
    put32(d + 8, (int32_t)lround(z * 100));
    put16(d + 12, (int16_t)lround(vx * 100));
    put16(d + 14, (int16_t)lround(vy * 100));
    put16(d + 16, (int16_t)lround(vz * 100));
    d[18] = 9;
    block(f, &p, 0x7B, d, 0x15);
    memset(d, 0, sizeof(d)); /* zero filler up to 320 */
    block(f, &p, 0x76, d, RS41_STD_LEN - p - 4);
    rs41_encode(f, RS41_STD_LEN);
}

struct got {
    int n;
    struct rs41_info info[16];
    float offset;
};

static void on_frame(void *user, const uint8_t *frame, int len, const struct rs41_info *info, float off)
{
    struct got *g = user;
    (void)frame;
    (void)len;
    if (g->n < 16)
        g->info[g->n++] = *info;
    g->offset = off;
}

static double gauss(void)
{
    double u = (rand() + 1.0) / (RAND_MAX + 2.0), v = (rand() + 1.0) / (RAND_MAX + 2.0);
    return sqrt(-2 * log(u)) * cos(2 * M_PI * v);
}

/* frames as GFSK (BT 0.5, +-2.4 kHz) at fs, one a second, noise between */
static struct got *air(int frames, double fs, double off_hz, double ppm, int pol, double snr_db)
{
    static struct got g;
    const double sps = fs / RS41_BAUD * (1 + ppm * 1e-6);
    const long total = (long)(fs * (frames + 1));
    float complex *x = malloc(sizeof(*x) * (size_t)total);
    float *fr = calloc((size_t)total, sizeof(*fr));
    double ph = 0, sig = pow(10, -snr_db / 20) / sqrt(2);
    struct rs41_dem *d = rs41_dem_new(fs, on_frame, &g);

    memset(&g, 0, sizeof(g));
    for (int k = 0; k < frames; k++) { /* NRZ of each frame, starting at 0.3 s + k */
        uint8_t f[RS41_STD_LEN];
        build(f, (uint16_t)(1000 + k), 52.0, 21.0, 12345.0);
        rs41_scramble(f, RS41_STD_LEN);
        long s0 = (long)(fs * (0.3 + k));
        for (int b = 0; b < 8 * RS41_STD_LEN; b++) {
            int bit = (f[b / 8] >> (b % 8)) & 1;
            for (long i = (long)(s0 + b * sps); i < (long)(s0 + (b + 1) * sps) && i < total; i++)
                fr[i] = (float)(pol * (bit ? 1 : -1));
        }
    }
    /* Gaussian pulse shaping, BT 0.5: sigma = sqrt(ln 2) / (2 pi BT) bits */
    int half = (int)(2 * sps);
    double sg = sqrt(log(2.0)) / (2 * M_PI * 0.5) * sps, wsum = 0;
    double *w = malloc(sizeof(*w) * (size_t)(2 * half + 1));
    for (int i = -half; i <= half; i++)
        wsum += (w[i + half] = exp(-0.5 * i * i / (sg * sg)));
    for (long i = 0; i < total; i++) {
        double v = 0;
        for (int j = -half; j <= half; j++)
            if (i + j >= 0 && i + j < total)
                v += w[j + half] * fr[i + j];
        double hz = 2400 * v / wsum + off_hz;
        ph += 2 * M_PI * hz / fs;
        int on = fr[i] != 0;
        x[i] = (on ? cexpf(I * (float)ph) : 0) + (float)(sig * gauss()) + I * (float)(sig * gauss());
    }
    for (long i = 0; i < total; i += 4096)
        rs41_dem_push(d, x + i, (int)(total - i < 4096 ? total - i : 4096));
    rs41_dem_free(d);
    free(w);
    free(fr);
    free(x);
    return &g;
}

int main(void)
{
    uint8_t f[RS41_STD_LEN], g[RS41_STD_LEN];
    struct rs41_info info;

    srand(1);
    /* 1. frame, parse */
    build(f, 4321, 52.0, 21.0, 12345.0);
    check(rs41_frame_len(f) == RS41_STD_LEN, "frame type 0x0F: 320 bytes");
    memcpy(g, f, sizeof(g));
    check(rs41_correct(g, RS41_STD_LEN) == 0 && !memcmp(f, g, sizeof(f)), "a clean frame: nothing corrected");
    memset(&info, 0, sizeof(info));
    rs41_parse(f, RS41_STD_LEN, &info);
    check(info.status && !strcmp(info.serial, "X9876543") && info.frame == 4321 &&
              fabsf(info.batt_v - 2.9f) < 0.01f,
          "status: serial, frame number, battery");
    check(info.pos && fabs(info.lat - 52.0) < 1e-6 && fabs(info.lon - 21.0) < 1e-6 &&
              fabs(info.alt - 12345.0) < 0.05 && info.sats == 9,
          "position: latitude, longitude, height, satellites");
    check(fabsf(info.vn - 5) < 0.02f && fabsf(info.ve) < 0.02f && fabsf(info.vu - 7) < 0.02f,
          "speed: north 5, east 0, up 7 m/s");
    check(info.time && info.gps_week == 2347 && info.gps_tow_ms == 123456000 && info.ptu,
          "GPS time, PTU block seen");
    /* 2. Reed-Solomon: 12 bytes of each codeword, parity and message */
    memcpy(g, f, sizeof(g));
    for (int i = 0; i < 6; i++) {
        g[8 + 3 * i] ^= 0x5A;               /* codeword 1: 6 parity bytes */
        g[56 + 2 * (20 * i + 3)] ^= 0xFF;   /* and 6 message bytes */
        g[8 + 24 + 2 * i] ^= 0xA5;          /* codeword 2: 6 parity bytes */
        g[57 + 2 * (21 * i + 1)] ^= 0x81;   /* and 6 message bytes */
    }
    int n = rs41_correct(g, RS41_STD_LEN);
    check(n == 24 && !memcmp(f, g, sizeof(f)), "12 byte errors in each codeword (parity and message) corrected");
    memcpy(g, f, sizeof(g));
    for (int i = 0; i < 13; i++)
        g[56 + 2 * (10 * i + 3)] ^= 0x33;
    check(rs41_correct(g, RS41_STD_LEN) < 0, "13 byte errors in one codeword: refused");
    memcpy(g, f, sizeof(g));
    g[0x40] ^= 1; /* a wrong bit that Reed-Solomon does not see: the CRC does */
    memset(&info, 0, sizeof(info));
    rs41_parse(g, RS41_STD_LEN, &info);
    check(!info.status && info.pos, "a damaged status block: refused by its CRC, the others stay");
    /* 3. demodulator */
    struct got *r = air(5, 125000, 2000, 40, 1, 25);
    int same = r->n == 5;
    for (int k = 0; k < r->n; k++)
        same &= r->info[k].frame == 1000 + k && r->info[k].pos && !strcmp(r->info[k].serial, "X9876543");
    printf("     5 frames, 125 kS/s, +2 kHz, +40 ppm: %d decoded, offset %.0f Hz\n", r->n, (double)r->offset);
    check(same && fabsf(r->offset - 2000) < 150, "all frames, numbers in order, offset measured");
    r = air(5, 125000, -3000, -40, -1, 25);
    check(r->n == 5, "inverted polarity, -3 kHz, -40 ppm: all frames");
    r = air(5, 48000, 0, 0, 1, 25);
    check(r->n == 5, "48 kS/s: all frames");
    r = air(5, 25000, 1500, 30, 1, 25);
    check(r->n == 5, "25 kS/s (linht-sonde decimates to it): all frames");
    r = air(5, 125000, 1000, 20, 1, 9);
    printf("     SNR 9 dB in 125 kHz: %d of 5 decoded\n", r->n);
    check(r->n >= 4, "weak signal (9 dB in 125 kHz): at least 4 of 5");
    printf("%s\n", fails ? "FAILED" : "all right");
    return fails != 0;
}
