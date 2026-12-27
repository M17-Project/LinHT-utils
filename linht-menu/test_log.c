/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_log: log.c on the PC. Lines as the mode programs write them (made
 * up: callsigns, numbers and cells are examples, not from the air) go
 * through log_feed(), the rows are read back with log_list().
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "log.h"

static int fails;

static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fails += !ok;
}

static struct logger lg;
static time_t t0 = 1800000000;

static void feed(const char *mode, int at, const char *line)
{
    log_feed(&lg, mode, 433000000, "L1NHT", true, line, t0 + at);
}

/* the row of a source and a mode, newest first */
static const struct log_row *find(const struct log_row *r, int n, const char *mode, const char *src)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(r[i].mode, mode) && !strcmp(r[i].src, src))
            return &r[i];
    return NULL;
}

int main(int argc, char **argv)
{
    char path[256];
    static struct log_row r[64];
    const struct log_row *x;

    snprintf(path, sizeof(path), "%s/test_log.db", argc > 1 ? argv[1] : ".");
    unlink(path); /* the test's own file from an earlier run */
    log_init(&lg, path);

    /* M17: a call with its META, then an own transmission */
    feed("M17", 0, "CALL L1GMA > ALL CAN 3 TYPE 0005 DEC 0");
    feed("M17", 1, "META ecd N0CALL B4LLS");
    feed("M17", 2, "META pos 52.10000 21.00000 0 100.0 0.0 0 1");
    feed("M17", 3, "META txt hello there");
    feed("M17", 7, "END 140");
    feed("M17", 10, "TX on");
    feed("M17", 14, "TX off, frames 100 underruns 0 microphone dropped 0");

    /* TETRA TMO: a cell, a group call with two talkers, bad frames */
    feed("TETRA TMO", 20, "CELL 901-99 cc 7");
    feed("TETRA TMO", 20, "LA 77");
    feed("TETRA TMO", 21, "CALL group 1001 > 9 encrypted");
    feed("TETRA TMO", 21, "STAT level -60.0 offset 0 frames 100 bad 0 overruns 0");
    feed("TETRA TMO", 22, "TALK 1001");
    feed("TETRA TMO", 22, "VOICE 1");
    feed("TETRA TMO", 25, "STAT level -60.0 offset 0 frames 200 bad 10 overruns 0");
    feed("TETRA TMO", 25, "TALK 1002");
    feed("TETRA TMO", 28, "STAT level -60.0 offset 0 frames 300 bad 10 overruns 0");
    feed("TETRA TMO", 28, "VOICE 0");
    feed("TETRA TMO", 29, "TEXT 1002 > 9 on my way");

    log_end(&lg, t0 + 30); /* the mode stops */

    /* TETRA DMO: the channel state */
    feed("TETRA DMO", 40, "CHANNEL occupied 2001");
    feed("TETRA DMO", 40, "CALL group 2001 > 5");
    feed("TETRA DMO", 41, "TALK 2001");
    feed("TETRA DMO", 41, "VOICE 1");
    feed("TETRA DMO", 44, "VOICE 0");

    /* RADE: a squelch opening is a row, FM's is not (the menu says which) */
    feed("RADE2", 50, "SQ open");
    feed("RADE2", 53, "SQ closed");
    log_feed(&lg, "FM", 433000000, "L1NHT", false, "SQ open", t0 + 54);
    log_feed(&lg, "FM", 433000000, "L1NHT", false, "SQ closed", t0 + 58);

    /* one-line rows: a page, APRS, a decode */
    feed("DAPNET", 60, "PAGE 1234 3 1200 0 ok test page");
    feed("DAPNET", 61, "PAGE 1234 3 1200 2 damaged lost page");
    feed("APRS", 62, "APRS L1GMA-9 52.05000 21.01000 - mobile");
    feed("APRS", 63, "APRS B4LLS - - L1NHT hi there");
    feed("FT8", 64, "DEC ft8 120000 -12 0.2 1500 CQ L1GMA JO92");

    /* RS41: one row per serial, the last position kept */
    feed("RS41", 70, "SONDE X1234567 100 52.0 21.0 5000 0 0 5 8 2.9 0 1");
    feed("RS41", 75, "SONDE X1234567 105 52.1 21.1 5100 0 0 5 8 2.9 0 1");
    feed("RS41", 85, "SONDE X1234567 115 52.2 21.2 5200 0 0 5 8 2.9 0 1");
    feed("RS41", 86, "SONDE X7654321 1 - - - 0 0 0 0 2.9 0 0");
    log_end(&lg, t0 + 90);

    /* DMR: two calls at once on a repeater's slots, alias, GPS, data, CSBK */
    feed("DMR", 100, "DMR CALL 1 1 G 1234567 9 -");
    feed("DMR", 101, "DMR CALL 2 1 P 2345678 7654321 EX");
    feed("DMR", 102, "DMR ALIAS 1 1234567 L1GMA Tester");
    feed("DMR", 103, "DMR GPS 1 1234567 52.25000 21.00000");
    feed("DMR", 104, "DMR CSBK 1 1 3D 1234567 7654321");
    feed("DMR", 105, "DMR END 2 2345678");
    feed("DMR", 106, "DMR END 2 2345678"); /* once more: nothing */
    feed("DMR", 108, "DMR END 1 1234567");
    feed("DMR", 110, "DMR DATA 0 1 P 1234567 7654321 2");
    log_end(&lg, t0 + 120);

    /* YSF, D-STAR, NXDN, dPMR: a call each */
    feed("YSF", 130, "YSF CALL L1GMA ********** G 0 2");
    feed("YSF", 131, "YSF RPT L1GMA B4LLS N0CALL");
    feed("YSF", 136, "YSF END L1GMA");
    feed("D-STAR", 140, "DSTAR CALL L1GMA/TEST CQCQCQ DIRECT DIRECT 00");
    feed("D-STAR", 141, "DSTAR TEXT L1GMA/TEST Hello from L1GMA");
    feed("D-STAR", 143, "DSTAR END L1GMA/TEST");
    feed("NXDN", 150, "NXDN CALL 5 G 3001 200");
    feed("NXDN", 152, "NXDN END 5 G 3001 200");
    feed("dPMR", 160, "DPMR CALL 0000200 2600*01 2 E");
    feed("dPMR", 165, "DPMR END 0000200 2600*01 2 E");
    log_end(&lg, t0 + 170);

    int n = log_list(path, 0, 64, r);
    printf("     %d rows\n", n);
    check(n == 20, "20 rows: 2 M17 (one sent), 3 TETRA TMO, 1 DMO, 1 RADE, 1 page, 2 APRS, 1 FT8, 2 RS41, 3 DMR, YSF, D-STAR, NXDN, dPMR");

    x = find(r, n, "M17", "L1GMA");
    check(x && !strcmp(x->dst, "ALL") && x->dur == 7 && x->can == 3 && !strcmp(x->kind, "voice") &&
              !strcmp(x->via, "N0CALL B4LLS") && x->pos && fabs(x->lat - 52.1) < 1e-4 &&
              !strcmp(x->text, "hello there") && x->bad < 0,
          "M17 call: destination, 7 s, CAN 3, voice, via, position, META text");
    x = find(r, n, "M17", "L1NHT");
    check(x && !strcmp(x->dir, "tx") && x->dur == 4, "M17 own transmission: tx, 4 s");

    x = find(r, n, "TETRA TMO", "1001");
    check(x && !strcmp(x->dst, "9") && x->dur == 3 && !strcmp(x->kind, "group encrypted") &&
              !strcmp(x->cell, "901-99 cc 7 la 77") && fabs(x->bad - 10) < 1e-9,
          "TETRA call, talker 1: group encrypted, cell with LA, 3 s, 10 % bad frames");
    x = find(r, n, "TETRA TMO", "1002");
    const struct log_row *sds = NULL;
    for (int i = 0; i < n; i++)
        if (!strcmp(r[i].mode, "TETRA TMO") && !strcmp(r[i].src, "1002") && r[i].text[0])
            sds = &r[i];
    for (int i = 0; i < n; i++)
        if (!strcmp(r[i].mode, "TETRA TMO") && !strcmp(r[i].src, "1002") && !r[i].text[0])
            x = &r[i];
    check(x && x->dur == 3 && fabs(x->bad) < 1e-9, "TETRA call, talker 2: a row of its own, 3 s, 0 % bad");
    check(sds && !strcmp(sds->text, "on my way") && !strcmp(sds->dst, "9"), "TETRA SDS: text and destination");
    x = find(r, n, "TETRA DMO", "2001");
    check(x && !strcmp(x->chan, "occupied 2001") && x->dur == 3 && !x->cell[0], "TETRA DMO: channel state, no cell");

    int fm = 0;
    for (int i = 0; i < n; i++)
        fm += !strcmp(r[i].mode, "FM");
    x = find(r, n, "RADE2", "");
    check(fm == 0 && x && x->dur == 3, "RADE: a squelch opening of 3 s, FM: none");

    x = find(r, n, "DAPNET", "1234");
    check(x && !strcmp(x->text, "test page"), "DAPNET: the whole page, not the damaged one");
    x = find(r, n, "APRS", "L1GMA-9");
    check(x && x->pos && fabs(x->lon - 21.01) < 1e-6 && !strcmp(x->text, "mobile"), "APRS: position and comment");
    x = find(r, n, "APRS", "B4LLS");
    check(x && !x->pos && !strcmp(x->dst, "L1NHT") && !strcmp(x->text, "hi there"), "APRS: a message");
    x = find(r, n, "FT8", "");
    check(x && strstr(x->text, "CQ L1GMA JO92") && strstr(x->text, "-12 dB"), "FT8: the decode and its SNR");

    x = find(r, n, "RS41", "X1234567");
    check(x && x->dur == 16 && x->pos && fabs(x->lat - 52.2) < 1e-6 && !strcmp(x->text, "5200 m"),
          "RS41: one row, 16 s, the last position (every 10 s)");
    x = find(r, n, "RS41", "X7654321");
    check(x && !x->pos && !strcmp(x->text, "no GPS fix"), "RS41: a second sonde, no fix yet");

    x = find(r, n, "DMR", "1234567");
    for (int i = 0; i < n; i++) /* the call, not the data header */
        if (!strcmp(r[i].mode, "DMR") && !strcmp(r[i].src, "1234567") && !strcmp(r[i].kind, "group"))
            x = &r[i];
    check(x && !strcmp(x->dst, "9") && x->dur == 8 && !strcmp(x->chan, "TS1 CC1") && !strcmp(x->text, "L1GMA Tester") &&
              x->pos && fabs(x->lat - 52.25) < 1e-4,
          "DMR call on slot 1: group, 8 s, TS1 CC1, alias, GPS");
    x = find(r, n, "DMR", "2345678");
    check(x && !strcmp(x->dst, "7654321") && x->dur == 4 && !strcmp(x->kind, "private emergency encrypted") &&
              !strcmp(x->chan, "TS2 CC1"),
          "DMR call on slot 2 at the same time: private, emergency, encrypted, 4 s");
    const struct log_row *dh = NULL;
    int csbk = 0;
    for (int i = 0; i < n; i++) {
        if (!strcmp(r[i].mode, "DMR") && !strcmp(r[i].kind, "private data"))
            dh = &r[i];
        csbk += strstr(r[i].text, "3D") != NULL;
    }
    check(dh && !strcmp(dh->src, "1234567") && !strcmp(dh->dst, "7654321") && csbk == 0,
          "DMR data header a row, the CSBK not");

    x = find(r, n, "YSF", "L1GMA");
    check(x && !strcmp(x->dst, "**********") && x->dur == 6 && !strcmp(x->kind, "group DG-ID 0") && !strcmp(x->via, "B4LLS N0CALL"),
          "YSF call: callsigns, 6 s, group DG-ID 0, the repeaters");
    x = find(r, n, "D-STAR", "L1GMA/TEST");
    check(x && !strcmp(x->dst, "CQCQCQ") && x->dur == 3 && !strcmp(x->via, "DIRECT DIRECT") && !strcmp(x->text, "Hello from L1GMA"),
          "D-STAR call: MY, YOUR, 3 s, the repeaters, the text");
    x = find(r, n, "NXDN", "3001");
    check(x && !strcmp(x->dst, "200") && x->dur == 2 && !strcmp(x->kind, "group") && !strcmp(x->chan, "RAN 5"),
          "NXDN call: IDs, 2 s, group, RAN 5");
    x = find(r, n, "dPMR", "2600*01");
    check(x && !strcmp(x->dst, "0000200") && x->dur == 5 && !strcmp(x->kind, "emergency") && !strcmp(x->chan, "CC 2"),
          "dPMR call: IDs, 5 s, emergency, CC 2");

    check(log_count_since(path, t0 + 60) == 13, "rows since a time: 13");
    long long gone = r[0].id;
    check(log_delete(path, gone) && !log_delete(path, gone) && log_list(path, 0, 64, r) == 19 && r[0].id != gone,
          "one row deleted, a second time nothing");
    printf("%s\n", fails ? "FAILED" : "all right");
    return fails != 0;
}
