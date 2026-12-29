/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_nxdn: nxdn.h against NXDN48 frames made by MMDVMHost's encoders
 * (G4KLX, GPL-2.0 or later): a group call with its header (VCALL in both
 * FACCH1), a voice superframe (VCALL in the SACCH) and its release, then
 * an individual call heard from its SACCH only and its release, RAN 5.
 * IDs are made up. Straight into the decoder, then as 4FSK at 2400
 * symbols/s on the discriminator each way up with an offset and noise,
 * then noise alone.
 */
#include <stdio.h>
#include <stdlib.h>

#include "nxdn.h"

#define FS 25000.0

static int fails;

static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fails += !ok;
}

static const struct { const char *name, *hex; } vec[] = {
    { "HDR", "CDF59DD7548D830AA228CAF9CAAE610A9B602AA2A3002626FA1BB1CA4D1848A643803168022A8B28262CF89991E2CF32" },
    { "VG0", "CDF59D5D7CDF222E882392D8FDE6BD0922619ED4EC47756F733848B91C11C586AFDE32ED2D720375222292AD91B1AA29" },
    { "VG1", "CDF59D5D7CC990166F50DE3A6C43066023382F8E1A54B86896602C451872CD85BCFD4652BF57CCB712C3ABF82811E6A9" },
    { "VG2", "CDF59D5D769A305AD72C8254B9559B8FF4D0F7508677987B245F5E61EA08F1A4CABD60F9262F5A8D7417D1BBBB002E68" },
    { "VG3", "CDF59D5D748D830AA228CAF94F2AEBC050FB531D3AD2E6118927BC17A7E4DE9BC26C3D2BAB653842248E133130FF3E53" },
    { "REL", "CDF59DD7548D830AA228CAF98A0E210A9B6828A2A28126A6EA23A9C8481A080603803160002A8AA926ACE8A189E0CA30" },
    { "VI0", "CDF59D5D7C5B023E4A021E9992BEEE1834CF98B44B73A82880142F7206BE890D109BB5B4E645BEA73B6B79D065B21AF4" },
    { "VI1", "CDF59D5D7DC1B21E6973CE3ACE437BA2E5DAA3F373CB025BAD5CFE1A22D061A6177AC91DE1E2E56B4773086AAE68FD4A" },
    { "VI2", "CDF59D5D7607D5289F28ABBF5D07B78176FCB25A774F71B551B06D2F1DEA3530590A952596CDFC7032E3869CED72A1E7" },
    { "VI3", "CDF59D5D740DAB42B22DC3D272CA8DDE5045F6661BE0D0BFB131D89B3BDF75129A5E1434FFC4923F4CEBFF9CC7D2DD74" },
    { "RL2", "CDF59DD7548D830AA228CAF99282270A9AE0E8F2AACDA472AD24B9492C5A108A058030E8C07A82E5A478AFA69961AE70" },
};
#define NVEC (int)(sizeof(vec) / sizeof(vec[0]))

static void unhex(const char *h, uint8_t *bits)
{
    for (int i = 0; i < 48; i++) {
        unsigned v;
        sscanf(h + 2 * i, "%2x", &v);
        for (int b = 0; b < 8; b++)
            bits[i * 8 + b] = v >> (7 - b) & 1;
    }
}

static char got[32][96];
static int ngot;

static void on_ev(void *user, const struct nxdn_ev *e)
{
    (void)user;
    char *o = got[ngot < 32 ? ngot++ : 31];
    snprintf(o, 96, "%s %d %c %u %u", e->type == NXDN_EV_CALL ? "CALL" : e->type == NXDN_EV_END ? "END" : "DATA", e->ran,
             e->group ? 'G' : 'I', e->src, e->dst);
}

static int expect(void)
{
    static const char *want[] = { "CALL 5 G 3001 200", "END 5 G 3001 200", "CALL 5 I 4002 3001", "END 5 I 4002 3001" };
    int n = 4, ok = ngot == n;
    for (int i = 0; i < n && i < ngot; i++)
        ok &= !strcmp(got[i], want[i]);
    if (!ok)
        for (int i = 0; i < ngot; i++)
            printf("     got  %s\n", got[i]);
    return ok;
}

static double gauss(void)
{
    double u = (rand() + 1.0) / (RAND_MAX + 2.0), v = (rand() + 1.0) / (RAND_MAX + 2.0);
    return sqrt(-2 * log(u)) * cos(2 * M_PI * v);
}

static int on_air(float pol, float dc, float noise)
{
    struct nxdn x;
    uint8_t bits[384];
    double t = 0, sps = FS / 2400;
    float lp = 0;

    nxdn_init(&x, FS, on_ev, NULL);
    ngot = 0;
    for (int v = -1; v <= NVEC; v++) {
        bool sig = v >= 0 && v < NVEC;
        int nsym = sig ? 192 : 2400;
        if (sig)
            unhex(vec[v].hex, bits);
        for (int k = 0; k < nsym; k++) {
            long from = (long)(t * sps), to = (long)((t + 1) * sps);
            int s = 0;
            if (sig) {
                int d = bits[2 * k] << 1 | bits[2 * k + 1];
                s = d == 1 ? 3 : d == 0 ? 1 : d == 2 ? -1 : -3;
            }
            for (long i = from; i < to; i++) {
                float y;
                if (s) {
                    lp += 0.35f * (s / 3.0f - lp); /* about 2 kHz wide */
                    y = pol * lp + dc + noise * (float)gauss();
                } else {
                    lp = 0;
                    y = (float)gauss();
                }
                nxdn_push(&x, y);
            }
            t++;
        }
        if (sig && !strcmp(vec[v].name, "REL"))
            for (long i = 0; i < 25000; i++)
                nxdn_push(&x, (float)gauss());
    }
    return expect();
}

int main(void)
{
    struct nxdn x;
    uint8_t b[384];
    char what[96];

    nxdn_init(&x, FS, on_ev, NULL);
    ngot = 0;
    for (int v = 0; v < NVEC; v++) {
        unhex(vec[v].hex, b);
        nxdn_frame(&x, b);
    }
    check(expect(), "MMDVMHost's frames: group call (FACCH1), individual call (SACCH only), releases");

    /* errors: 4 bits in each FACCH1 of the header, 2 in a SACCH */
    nxdn_init(&x, FS, on_ev, NULL);
    ngot = 0;
    for (int v = 0; v < NVEC; v++) {
        unhex(vec[v].hex, b);
        if (!strcmp(vec[v].name, "HDR"))
            for (int i = 0; i < 4; i++)
                b[100 + 30 * i] ^= 1, b[250 + 30 * i] ^= 1;
        if (!strcmp(vec[v].name, "VI1"))
            b[40] ^= 1, b[70] ^= 1;
        nxdn_frame(&x, b);
    }
    check(expect(), "bit errors in the FACCH1 and a SACCH: corrected");

    srand(300);
    check(on_air(1, 0.1f, 0.10f), "on the air, offset 0.1, noise 0.10");
    srand(301);
    check(on_air(-1, -0.1f, 0.10f), "on the air, inverted, offset -0.1, noise 0.10");

    nxdn_init(&x, FS, on_ev, NULL);
    ngot = 0;
    for (long i = 0; i < (long)(FS * 300); i++)
        nxdn_push(&x, (float)gauss());
    snprintf(what, sizeof(what), "5 minutes of noise, no event (%u frames with a bad LICH)", x.bad);
    check(ngot == 0, what);
    printf("%s\n", fails ? "FAILED" : "all right");
    return fails != 0;
}
