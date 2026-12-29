/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_dmr: dmr.h against DMR bursts made by MMDVMHost's encoders (G4KLX,
 * GPL-2.0 or later, an independent implementation of ETSI TS 102 361):
 * a group call with its voice LC header, four voice superframes (the call
 * in the embedded LC, a talker alias over two of them, a GPS position),
 * its terminator, a private call marked emergency and encrypted, a CSBK
 * preamble and a data header. Callsigns and IDs are made up.
 *
 * - The bursts straight into the decoder, bit for bit.
 * - As 4FSK on the discriminator: a mobile on its own (a burst every 60 ms,
 *   noise between), a repeater (CACH and both slots, the call on slot 2,
 *   idle bursts on slot 1), inverted, with an offset and noise.
 * - Noise alone: no event.
 * The CACH and the idle bursts are made here, with dmr.h's own codes.
 */
#include <stdio.h>
#include <stdlib.h>

#include "dmr.h"

#define FS 25000.0

static int fails;

static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fails += !ok;
}

static const struct { const char *name, *hex; } vec[] = {
    { "HDR", "028F083403680F981A203F20C46D5D7F77FD757E33D8174813A004405401BB00AE" },
    { "SF1A", "DC0465AA1FAD1D5ADAE5AC1B1E57F7D5DD57DFD0FF19AF601D04ACB41D022B4678" },
    { "SF1B", "733AF2DF5FAEB70859D1EE3910C1303000F0091911FF06B6622EDF3CF935FD4B94" },
    { "SF1C", "28CA097C44B3025E965FB3EA6DA17050C000674FE0E6874C9C04E7D2365D2C60C9" },
    { "SF1D", "EAF479F686A0EB9326E46212D5017030F090574A3A68BA8EDB7408469EF3CEB30A" },
    { "SF1E", "F8D0DD68BBF85FFA24F2D2FC188150606060507832A59B1B3D107CF778D67FE26D" },
    { "SF1F", "F81191297E9395CB12C557CE5AF1100000000E2C045B7E9965F1A29471C42AAC6A" },
    { "SF2A", "A938C475C7AD3238021F053B2C97F7D5DD57DFDF68BAE07CBCD61E971B9A0B9DBE" },
    { "SF2B", "9763D392FCAFDFA28C97234562E1318280903918896ACFF7CAEE3F1CE9E40A68E5" },
    { "SF2C", "DE938D389C7DBDD75B09D4E7E231730BE090674190D6B8B8DC615FD18E28BE590E" },
    { "SF2D", "AA501B508A6A3629E670DF5577B17487839CA7490817D6C0F67B086170D92DC912" },
    { "SF2E", "725B247EC2E2DAB1B2049E20807152BC33FAF07D2E5E72F50948B658D197E9C38C" },
    { "SF2F", "B16ED3DD124462320C14A7AF3FF1100000000E2386CB57A047E45BBED145B436D5" },
    { "SF3A", "88FED20041F287B10F835F7465B7F7D5DD57DFD8A213D9BF42EFB711B5DE077FC9" },
    { "SF3B", "79BAE3A8584AA9E82DA84D509DE133028392891F214C662A8CD5901137986789BB" },
    { "SF3C", "ADF3518D13ADF51CA10194ACB081709D171A974A91F5F3AB2F8632BA8145203DC3" },
    { "SF3D", "6714887A7590C863C707E01EC27172171355074F24F6C3DE2BEF5D5AD1E6761379" },
    { "SF3E", "CA4216B910AA05D98330C70ACF8151124C5CC07C894CFAB71F18BAC334DFB6604A" },
    { "SF3F", "B28032CD39A16EDF944414E1F3A1100000000E26C09B629DE33AD361EFC3536BD0" },
    { "SF4A", "4F961FEE4DBDF3052D97FEC4D197F7D5DD57DFD4D8643EB871B9C41F538B08951C" },
    { "SF4B", "9E5F4021FF977A1A4D7F708CAB213361B0F1891AF5DB8CF92CB8E67E41F6F97F01" },
    { "SF4C", "E4A8366DA4ECA2EDBA70ED5457E179A35213A74D4D5968E692BC5CAB0EF3107906" },
    { "SF4D", "9DA53DF1525D2E093B0DCE966D4171436332174B16569DAC1A0402297B66BD1D97" },
    { "SF4E", "83A856A5E5CAC3490450C2FA734159587903C07C5D0B5C788F7E1E8A1A85810FEB" },
    { "SF4F", "E6ABDCD0774114E914B589CF5C51100000000E23E6FC4C1557C517C4888A7DF32F" },
    { "TRM", "02E008E003D80FE01A503F80C4AD5D7F77FD757966CC147014C008005C01A2009D" },
    { "PHD", "5AE06083D3C26D809FC0F860446D5D7F77FD757E32CC752852F08A055D578E908B" },
    { "PTM", "5A8F6057D3726DF89FB0F8C044AD5D7F77FD757967D876105590864555579790B8" },
    { "CSB", "006E9905A7804A6C68E9E31304CD5D7F77FD757ACB3636C0772092808B994737D4" },
    { "DAT", "632654CC72C2901080C13C86458D5D7F77FD757338E85041807341C380089AAAAB" },
};
#define NVEC (int)(sizeof(vec) / sizeof(vec[0]))

static void unhex(const char *h, uint8_t *bits)
{
    for (int i = 0; i < 33; i++) {
        unsigned v;
        sscanf(h + 2 * i, "%2x", &v);
        for (int b = 0; b < 8; b++)
            bits[i * 8 + b] = v >> (7 - b) & 1;
    }
}

/* what came out, as text */
static char got[64][96];
static int ngot;

static void on_ev(void *user, const struct dmr_ev *e)
{
    (void)user;
    char *o = got[ngot < 64 ? ngot++ : 63];
    switch (e->type) {
    case DMR_EV_CALL:
        snprintf(o, 96, "CALL %d %d %c %u %u%s%s", e->slot, e->cc, e->group ? 'G' : 'P', e->src, e->dst,
                 e->emergency ? " E" : "", e->encrypted ? " X" : "");
        break;
    case DMR_EV_END: snprintf(o, 96, "END %d %u", e->slot, e->src); break;
    case DMR_EV_ALIAS: snprintf(o, 96, "ALIAS %d %u %s", e->slot, e->src, e->text); break;
    case DMR_EV_GPS: snprintf(o, 96, "GPS %d %u %.5f %.5f", e->slot, e->src, e->lat, e->lon); break;
    case DMR_EV_DATA: snprintf(o, 96, "DATA %d %d %c %u %u %d", e->slot, e->cc, e->group ? 'G' : 'P', e->src, e->dst, e->opcode); break;
    case DMR_EV_CSBK: snprintf(o, 96, "CSBK %d %d %02X %u %u", e->slot, e->cc, e->opcode, e->src, e->dst); break;
    }
}

/* the events of the whole sequence, slot S. GPS: 52.25 N, 21.0 E to the
 * resolution of the LC (180/2^24 and 360/2^25 degrees) */
static int expect(int s)
{
    char want[8][96];
    int n = 0;
    snprintf(want[n++], 96, "CALL %d 1 G 1234567 9", s);
    snprintf(want[n++], 96, "ALIAS %d 1234567 L1GMA Tester", s);
    snprintf(want[n++], 96, "GPS %d 1234567 52.25000 21.00000", s);
    snprintf(want[n++], 96, "END %d 1234567", s);
    snprintf(want[n++], 96, "CALL %d 1 P 1234567 7654321 E X", s);
    snprintf(want[n++], 96, "END %d 1234567", s);
    snprintf(want[n++], 96, "CSBK %d 1 3D 1234567 7654321", s);
    snprintf(want[n++], 96, "DATA %d 1 P 1234567 7654321 2", s);
    int ok = ngot == n;
    for (int i = 0; i < n && i < ngot; i++)
        ok &= !strcmp(got[i], want[i]);
    if (!ok)
        for (int i = 0; i < ngot; i++)
            printf("     got  %s\n", got[i]);
    return ok;
}

/* ---- the air ---- */

static double gauss(void)
{
    double u = (rand() + 1.0) / (RAND_MAX + 2.0), v = (rand() + 1.0) / (RAND_MAX + 2.0);
    return sqrt(-2 * log(u)) * cos(2 * M_PI * v);
}

struct air {
    struct dmr *rx;
    double t;          /* symbols so far */
    float pol, dc, noise;
    float hist[9];     /* the last symbols, for the transmitter's pulses */
};

/* the root raised cosine pulse (roll-off 0.2) at t symbols, peak 1 */
static double rrc_pulse(double t)
{
    const double a = 0.2;
    if (fabs(t) < 1e-9)
        return (1 - a + 4 * a / M_PI) / (1 - a + 4 * a / M_PI);
    if (fabs(fabs(4 * a * t) - 1) < 1e-9)
        return a / sqrt(2) * ((1 + 2 / M_PI) * sin(M_PI / (4 * a)) + (1 - 2 / M_PI) * cos(M_PI / (4 * a))) /
               (1 - a + 4 * a / M_PI);
    return (sin(M_PI * t * (1 - a)) + 4 * a * t * cos(M_PI * t * (1 + a))) /
           (M_PI * t * (1 - (4 * a * t) * (4 * a * t))) / (1 - a + 4 * a / M_PI);
}

/* symbols (+-1, +-3) or, sym NULL, n symbols without a carrier (noise): a
 * DMR transmitter shapes them with the root raised cosine, as MMDVM does */
static void send(struct air *a, const int8_t *sym, int n)
{
    const double sps = FS / DMR_BAUD;
    for (int k = 0; k < n; k++) {
        memmove(a->hist, a->hist + 1, sizeof(a->hist) - sizeof(a->hist[0]));
        a->hist[8] = sym ? sym[k] / 3.0f : 0; /* the newest, the pulse centred 4 symbols later */
        long from = (long)(a->t * sps), to = (long)((a->t + 1) * sps);
        for (long i = from; i < to; i++) {
            float x;
            if (sym) {
                double v = 0, u = i / sps - a->t; /* within the symbol, 0..1 */
                for (int j = 0; j < 9; j++)
                    v += a->hist[j] * rrc_pulse(u + 8 - j - 4);
                x = a->pol * (float)v + a->dc + a->noise * (float)gauss();
            } else {
                memset(a->hist, 0, sizeof(a->hist));
                x = (float)gauss(); /* no carrier: the discriminator is noise */
            }
            dmr_push(a->rx, x);
        }
        a->t += 1;
    }
}

static void bits_to_sym(const uint8_t *bits, int nbits, int8_t *sym)
{
    for (int i = 0; i < nbits / 2; i++) {
        int dib = bits[2 * i] << 1 | bits[2 * i + 1];
        sym[i] = dib == 1 ? 3 : dib == 0 ? 1 : dib == 2 ? -1 : -3;
    }
}

static void put_sync(uint8_t *bits, uint64_t sync)
{
    for (int i = 0; i < 48; i++)
        bits[108 + i] = sync >> (47 - i) & 1;
}

/* a repeater's CACH: the TACT (access type busy, the slot, LCSS 0) where it goes */
static void cach(uint8_t *c, int slot)
{
    static const int pos[7] = { 0, 4, 8, 12, 14, 18, 22 };
    uint8_t t[7] = { 1, (uint8_t)(slot == 2), 0, 0 };
    dmr_h74(t, t + 4);
    for (int i = 0; i < 24; i++)
        c[i] = rand() & 1;
    for (int i = 0; i < 7; i++)
        c[pos[i]] = t[i];
}

/* an idle burst of slot 1: data sync, slot type colour code 1, data type 9 */
static void idle(uint8_t *b)
{
    for (int i = 0; i < 264; i++)
        b[i] = rand() & 1;
    uint32_t st = dmr_golay_enc(1 << 4 | 9);
    for (int i = 0; i < 10; i++)
        b[98 + i] = st >> (19 - i) & 1;
    for (int i = 0; i < 10; i++)
        b[156 + i] = st >> (9 - i) & 1;
    put_sync(b, dmr_sync[SY_BS_D]);
}

/* the sequence on the air: a mobile (bursts every 60 ms) or a repeater */
static int on_air(int repeater, float pol, float dc, float noise, unsigned *syncs)
{
    struct dmr rx;
    struct air a = { .rx = &rx, .pol = pol, .dc = dc, .noise = noise };
    uint8_t bits[288];
    int8_t sym[144];

    dmr_init(&rx, FS, on_ev, NULL);
    ngot = 0;
    send(&a, NULL, 500);
    for (int v = 0; v < NVEC; v++) {
        bool voice = vec[v].name[0] == 'S' && vec[v].name[3] != 'A';
        unhex(vec[v].hex, bits + 24);
        if (repeater) { /* the mobile's sync becomes the repeater's */
            if (!voice)
                put_sync(bits + 24, vec[v].name[3] == 'A' ? dmr_sync[SY_BS_V] : dmr_sync[SY_BS_D]);
            cach(bits, 2);
            bits_to_sym(bits, 288, sym);
            send(&a, sym, 144);
            uint8_t b1[264];
            idle(b1);
            cach(bits, 1);
            memcpy(bits + 24, b1, 264);
            bits_to_sym(bits, 288, sym);
            send(&a, sym, 144);
        } else {
            bits_to_sym(bits + 24, 264, sym);
            send(&a, sym, 132);
            send(&a, NULL, 156);
        }
        /* a pause between the calls, the CSBK and the data */
        if (!strcmp(vec[v].name, "TRM") || !strcmp(vec[v].name, "PTM") || !strcmp(vec[v].name, "CSB"))
            send(&a, NULL, 4800);
    }
    send(&a, NULL, 4800);
    *syncs = rx.syncs;
    return expect(repeater ? 2 : 0);
}

int main(void)
{
    struct dmr d;
    uint8_t b[264];
    char what[128];
    unsigned syncs;

    /* the bursts themselves */
    dmr_init(&d, FS, on_ev, NULL);
    ngot = 0;
    for (int v = 0; v < NVEC; v++) {
        int kind;
        unhex(vec[v].hex, b);
        dmr_burst(&d, 0, b, dmr_is_sync(b + 108, &kind) ? kind : -1);
    }
    dmr_end(&d, 0);
    check(expect(0), "MMDVMHost's bursts: group call, alias, GPS, end, private call, CSBK, data header");

    /* three bit errors in a header, one in an embedded LC part: corrected */
    dmr_init(&d, FS, on_ev, NULL);
    ngot = 0;
    for (int v = 0; v < NVEC; v++) {
        int kind;
        unhex(vec[v].hex, b);
        if (!strcmp(vec[v].name, "HDR"))
            b[3] ^= 1, b[50] ^= 1, b[200] ^= 1;
        if (!strcmp(vec[v].name, "SF2C"))
            b[120] ^= 1;
        dmr_burst(&d, 0, b, dmr_is_sync(b + 108, &kind) ? kind : -1);
    }
    dmr_end(&d, 0);
    check(expect(0), "bit errors in the header and an embedded part: corrected");

    /* the outer levels at +-1, the inner at +-1/3: noise 0.10 rms per
     * sample. At 0.15 about one in ten transmissions loses an embedded LC
     * (each is sent once here, radios repeat them) */
    srand(100);
    check(on_air(0, 1, -0.1f, 0.10f, &syncs), "a mobile on the air, offset -0.1, noise 0.10");
    srand(101);
    check(on_air(0, -1, 0, 0.10f, &syncs), "a mobile, inverted, noise 0.10");
    srand(102);
    check(on_air(1, 1, 0.1f, 0.10f, &syncs), "a repeater, the call on slot 2, idle slot 1, offset 0.1, noise 0.10");
    srand(103);
    check(on_air(1, -1, -0.1f, 0.10f, &syncs), "a repeater, inverted, offset -0.1, noise 0.10");

    /* noise alone */
    dmr_init(&d, FS, on_ev, NULL);
    ngot = 0;
    for (long i = 0; i < (long)(FS * 300); i++)
        dmr_push(&d, (float)gauss());
    snprintf(what, sizeof(what), "5 minutes of noise, no event (%u syncs seen)", d.syncs);
    check(ngot == 0, what);
    printf("%s\n", fails ? "FAILED" : "all right");
    return fails != 0;
}
