/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * tx_cal_load(): the radio's own file, the default file (TX_CAL_DEFAULT) only
 * when the own one does not exist, has_dc only for entries with i_dc.
 * Run: make test (the default path is set to a file of this test).
 */
#include "mod.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int fails;

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static void put(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");

    if (!f) {
        perror(path);
        exit(1);
    }
    fputs(text, f);
    fclose(f);
}

int main(void)
{
    struct tx_cal c;
    const char *own = "test_txcal_own.yaml";

    put(TX_CAL_DEFAULT, "tx_cal:\n"
        "  - mix_gain: -19.5\n    amplitude: 0.80\n"
        "    dpd_re: [1.0, 2.0, 3.0]\n    dpd_im: [0.1, 0.2, 0.3]\n");
    put(own, "tx_cal:\n"
        "  - mix_gain: -19.5\n    amplitude: 0.8\n    i_dc: 0.0867\n    q_dc: 0.0634\n"
        "    dpd_re: [4.0, 5.0, 6.0]\n    dpd_im: [0.4, 0.5, 0.6]\n"
        "  - mix_gain: -25.5\n    amplitude: 0.5\n    i_dc: 0.1585\n    q_dc: 0.1160\n");

    /* the own file: its DPD and its DC */
    CHECK(tx_cal_load(own, -19.5f, 0.8f, &c));
    CHECK(c.has_dpd && c.has_dc);
    CHECK(crealf(c.c[0]) == 4.0f && cimagf(c.c[2]) == 0.6f);
    CHECK(c.i_dc == 0.0867f && c.q_dc == 0.0634f);
    /* an entry with DC only */
    CHECK(tx_cal_load(own, -25.5f, 0.5f, &c));
    CHECK(!c.has_dpd && c.has_dc);
    /* the own file has no such entry: no default either */
    CHECK(!tx_cal_load(own, -13.5f, 0.5f, &c));

    /* no own file: the default, DPD without DC */
    unlink(own);
    CHECK(tx_cal_load(own, -19.5f, 0.8f, &c));
    CHECK(c.has_dpd && !c.has_dc);
    CHECK(crealf(c.c[0]) == 1.0f && cimagf(c.c[2]) == 0.3f);
    CHECK(c.i_dc == 0 && c.q_dc == 0);
    CHECK(!tx_cal_load(own, -25.5f, 0.5f, &c));

    /* neither file */
    unlink(TX_CAL_DEFAULT);
    CHECK(!tx_cal_load(own, -19.5f, 0.8f, &c));

    printf("%s\n", fails ? "FAILED" : "all passed");
    return fails != 0;
}
