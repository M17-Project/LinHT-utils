/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_ysf: ysf.h against YSF frames made by MMDVMHost's encoders (G4KLX,
 * GPL-2.0 or later): a group call (CQ) in V/D mode 2 with its header, eight
 * frames carrying the callsigns and its terminator, then an individual
 * call in V/D mode 1 on DG-ID 23 without a header (the callsigns from its
 * first frame) and its terminator. Callsigns are made up.
 * Straight into the decoder, then as 4FSK on the discriminator each way
 * up with an offset and noise, then noise alone.
 */
#include <stdio.h>
#include <stdlib.h>

#include "ysf.h"

#define FS 25000.0

static int fails;

static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fails += !ok;
}

static const struct { const char *name, *hex; } vec[] = {
    { "HDR", "D471C9634D003578A4D6002DBC31BA003160E3170021E0740C000FD30400F3F8F0D01953118378DF2363C017607F1C88B2A5E07CB69E26FFBBB9A85ABA46921014BE65A82CD34301189C7575A8F77FB81110F2C64F8F063EE8A979948F3DEF0E84251E49946425A83639570E3AC1B71373F60DFBD5890193" },
    { "V20", "D471C9634D30C5784DA9C3BDBC464441C163E78D4CE1E2EA278ACFD3F148E77BFC86E160B95203479F726261DEBF63CF485358796DC37E8CC425F4298F81DAF30383A9F0EBFDCE78D3EF88E136490F0A2922BB8F18FB301A57329180FE67A47C391046AA40B934DF1946E0BDD2E9FD6FCE4C9BA6CFDF4934" },
    { "V21", "D471C9634D30D500DC0AC3AEB333CC41E3F277734CD1108ED18A0C70A51FC86C236E7E8E089FB61AF80A530B645DA4D7979FBA06C548F99BAF758E7308281021A2D821089574E6A03268B2F02DF2074B49C4E5A82BC6D7E01364D1999D2ACDDC2D1FC63B96DDE7F3F1D99844E5FF651C8809E724D99E1912" },
    { "V22", "D471C9634D3135783C52CFADBCE62C4BB1607FAF4FE1E309B5840FD29A53F893636E4EF9724174F6F5940B4869E073AA6A2CFA06E85F70B57DEE2BAF6BA91B95753C97791574D5C5E3B2CC3FA9D8CE3C2454F8023F0117E0E77F9E2E8CFE6D47936CA34273E5DC40F1D92C75416A9D1C9BC4B53DFC3D8662" },
    { "V23", "D471C9634D312500ADF1CFBEB393A44B93F1EF514FD1116D4384CC71CE04F893636E4E3936A22CA31FFBD23260D712D66A2CFA06E839FAAA1EC5BD7D135867E2E04797791574D5BE3D496FF5EC19F67887B320C83F0117E0E74739F2F5C9405E9E21B274B45CDC40F1D92C8AFBD7881BA3EE812E000E4A13" },
    { "V24", "D471C9634D3D157845C3C5CDBFE666484162E81C41A1E3F13D83CFD136ABD4DE4F23541E1FC939E44A891E9EC7EBB0605E9DCEB7C5A41A44CE8A613A66A84C18156D53ABD1A6395EE70661F945EEFF16099E376474125CF3A6DC0F500F8CED41514075C1C667916CBCF56B782F10F73F08D3777136FF8711" },
    { "V25", "D471C9634D3D0500D460C5DEB093EE4863F378E241911195CB830C7262FCD4DE4F23543404D7E3F81660119CAA62EB4B5E9DCEB7C58A40CB97A8E18057A88E418F7F53ABD1A639F54F9C136B8E2FD62A902C44FC74125CF3A63A3BF39CE6870BF72B9AD81E48916CBCF56B6F8A7B24AD801AEB3BFD1B4CC2" },
    { "V26", "D471C9634D3CE5783438C9DDBF460E423161703E42A1E212AF8D0FD05DB0D4DE4F235446478BDF197101F9FB1D9F49185E9DCEB7C5724882CEE932A4E381DBE5982A53ABD1A639CE331C2328AFCC5242CC52F6F074125CF3A6BA023F6A901053A91D7AA0C0DE916CBCF56B5EC19B38028A49DEFD4107178B" },
    { "V27", "D471C9634D3CF500A59BC9CEB033864213F0E0C042911076598DCC7309E7D4DE4F2354D857BFCB0013C9CFC3C59FBE415E9DCEB7C5FEF92892EFF63797F95087C47353ABD1A639AF1C72DC4B1955B6E9BA602D5E74125CF3A68F55D5D5E2F1ADCCAE9BC0B924916CBCF56B6D178EC5DAF33F80E3F7864E49" },
    { "TRM", "D471C9634DC39578782941CDBF01214C0162953E8A61E0F547C3CFD3A9F0F3F8F0D01953118378DF2363C017607F1C88B2A5E07CB69E26FFBBB9A85ABA46921014BE65A82CD34301189C7575A8F77FB81110F2C64F8F063EE8A979948F3DEF0E84251E49946425A83639570E3AC1B71373F60DFBD5890193" },
    { "V10", "D471C9634D127CA4D959C363928C4E7F01D4D55556714978CE77D1F3B95BF7A35F3C11907F33F4660A8889DEF8F0D67FB01BDABFB2930F54BA2BB9195AED3CBD55D4A9AA187F8251168F064D516D62FF1B3E7AC6314F05A0653E499206DE8ACD71DC92462A2FD37C360FB0D59231A86D93CC5E80D1CF3B90" },
    { "V11", "D471C9634D126CDC48FAC3709DF9C67F234545AB5641BB1C38771250ED0C10A4A36CD146DA03C23F4D033CF005C9FEF7B256DB7035EF25EEEB74D837BA8186C3DE4606F37126DC12BC12670C40A4CDF082FBA6279A596B727A7D9DA5FFC1B525B9F4CF237BF51595A114ECF92428E1C95F7052BC9E2BDCC3" },
    { "TR2", "D471C9634DE12CA4ECD9411391CB2B72C1D5A7E690F14B67AE3ED1F3E1E3F7A35F3C11907F33F4DF2363C017607F1C88B01BDABFB2930F54BAB9A85ABA46921014BEA9AA187F8251168F0675A8F77FB81110F2C6314F05A0653E4992063DEF0E84251E499464D37C360FB0D59231A81373F60DFBD5890193" },
};
#define NVEC (int)(sizeof(vec) / sizeof(vec[0]))

static void unhex(const char *h, uint8_t *bits)
{
    for (int i = 0; i < 120; i++) {
        unsigned v;
        sscanf(h + 2 * i, "%2x", &v);
        for (int b = 0; b < 8; b++)
            bits[i * 8 + b] = v >> (7 - b) & 1;
    }
}

static char got[32][96];
static int ngot;

static void on_ev(void *user, const struct ysf_ev *e)
{
    (void)user;
    char *o = got[ngot < 32 ? ngot++ : 31];
    if (e->type == YSF_EV_CALL)
        snprintf(o, 96, "CALL %s %s %c %d %d", e->src, e->dst[0] ? e->dst : "-", e->group ? 'G' : 'I', e->dgid, e->dt);
    else if (e->type == YSF_EV_RPT)
        snprintf(o, 96, "RPT %s %s", e->down[0] ? e->down : "-", e->up[0] ? e->up : "-");
    else
        snprintf(o, 96, "END %s", e->src);
}

static int expect(void)
{
    static const char *want[] = { "CALL L1GMA ********** G 0 2", "END L1GMA", "CALL N0CALL B4LLS I 23 0", "END N0CALL" };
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

/* the frames as 4FSK, a pause between the calls, noise without a carrier */
static int on_air(float pol, float dc, float noise)
{
    struct ysf y;
    uint8_t bits[960];
    double t = 0, sps = FS / 4800;
    float lp = 0;

    ysf_init(&y, FS, on_ev, NULL);
    ngot = 0;
    for (int v = -1; v <= NVEC; v++) {
        int nsym = v < 0 || v == NVEC ? 4800 : 480;
        if (v >= 0 && v < NVEC)
            unhex(vec[v].hex, bits);
        for (int k = 0; k < nsym; k++) {
            long from = (long)(t * sps), to = (long)((t + 1) * sps);
            int s = 0;
            if (v >= 0 && v < NVEC) {
                int d = bits[2 * k] << 1 | bits[2 * k + 1];
                s = d == 1 ? 3 : d == 0 ? 1 : d == 2 ? -1 : -3;
            }
            for (long i = from; i < to; i++) {
                float x;
                if (s) {
                    lp += 0.6f * (s / 3.0f - lp);
                    x = pol * lp + dc + noise * (float)gauss();
                } else {
                    lp = 0;
                    x = (float)gauss();
                }
                ysf_push(&y, x);
            }
            t++;
        }
        if (!strcmp(v >= 0 && v < NVEC ? vec[v].name : "", "TRM")) /* a pause between the calls */
            for (long i = 0; i < 25000; i++)
                ysf_push(&y, (float)gauss());
    }
    return expect();
}

int main(void)
{
    struct ysf y;
    uint8_t b[960];
    char what[96];

    ysf_init(&y, FS, on_ev, NULL);
    ngot = 0;
    for (int v = 0; v < NVEC; v++) {
        unhex(vec[v].hex, b);
        ysf_frame(&y, b);
    }
    check(expect(), "MMDVMHost's frames: group call V/D 2, individual call V/D 1 on DG-ID 23 (late entry)");

    /* errors: 6 bits in the FICH and 8 in a callsign channel of the header */
    ysf_init(&y, FS, on_ev, NULL);
    ngot = 0;
    for (int v = 0; v < NVEC; v++) {
        unhex(vec[v].hex, b);
        if (!strcmp(vec[v].name, "HDR")) {
            for (int i = 0; i < 6; i++)
                b[60 + 25 * i] ^= 1;
            for (int i = 0; i < 8; i++)
                b[250 + 9 * i] ^= 1;
        }
        ysf_frame(&y, b);
    }
    check(expect(), "bit errors in the FICH and the header's callsigns: corrected");

    srand(200);
    check(on_air(1, 0.1f, 0.10f), "on the air, offset 0.1, noise 0.10");
    srand(201);
    check(on_air(-1, -0.1f, 0.10f), "on the air, inverted, offset -0.1, noise 0.10");

    ysf_init(&y, FS, on_ev, NULL);
    ngot = 0;
    for (long i = 0; i < (long)(FS * 300); i++)
        ysf_push(&y, (float)gauss());
    snprintf(what, sizeof(what), "5 minutes of noise, no event (%u bad FICH)", y.bad);
    check(ngot == 0, what);
    printf("%s\n", fails ? "FAILED" : "all right");
    return fails != 0;
}
