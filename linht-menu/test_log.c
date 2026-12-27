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
    log_feed(&lg, mode, 433000000, "N0CALL", true, line, t0 + at);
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
    feed("M17", 0, "CALL N0ABC > ALL CAN 3 TYPE 0005 DEC 0");
    feed("M17", 1, "META ecd N0RPT N0GW");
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
    log_feed(&lg, "FM", 433000000, "N0CALL", false, "SQ open", t0 + 54);
    log_feed(&lg, "FM", 433000000, "N0CALL", false, "SQ closed", t0 + 58);

    /* one-line rows: a page, APRS, a decode */
    feed("DAPNET", 60, "PAGE 1234 3 1200 0 ok test page");
    feed("DAPNET", 61, "PAGE 1234 3 1200 2 damaged lost page");
    feed("APRS", 62, "APRS N0ABC-9 52.05000 21.01000 - mobile");
    feed("APRS", 63, "APRS N0XYZ - - N0CALL hi there");
    feed("FT8", 64, "DEC ft8 120000 -12 0.2 1500 CQ N0ABC JO92");

    /* RS41: one row per serial, the last position kept */
    feed("RS41", 70, "SONDE X1234567 100 52.0 21.0 5000 0 0 5 8 2.9 0 1");
    feed("RS41", 75, "SONDE X1234567 105 52.1 21.1 5100 0 0 5 8 2.9 0 1");
    feed("RS41", 85, "SONDE X1234567 115 52.2 21.2 5200 0 0 5 8 2.9 0 1");
    feed("RS41", 86, "SONDE X7654321 1 - - - 0 0 0 0 2.9 0 0");
    log_end(&lg, t0 + 90);

    int n = log_list(path, 0, 64, r);
    printf("     %d rows\n", n);
    check(n == 13, "13 rows: 2 M17 (one sent), 3 TETRA TMO, 1 DMO, 1 RADE, 1 page, 2 APRS, 1 FT8, 2 RS41");

    x = find(r, n, "M17", "N0ABC");
    check(x && !strcmp(x->dst, "ALL") && x->dur == 7 && x->can == 3 && !strcmp(x->kind, "voice") &&
              !strcmp(x->via, "N0RPT N0GW") && x->pos && fabs(x->lat - 52.1) < 1e-4 &&
              !strcmp(x->text, "hello there") && x->bad < 0,
          "M17 call: destination, 7 s, CAN 3, voice, via, position, META text");
    x = find(r, n, "M17", "N0CALL");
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
    x = find(r, n, "APRS", "N0ABC-9");
    check(x && x->pos && fabs(x->lon - 21.01) < 1e-6 && !strcmp(x->text, "mobile"), "APRS: position and comment");
    x = find(r, n, "APRS", "N0XYZ");
    check(x && !x->pos && !strcmp(x->dst, "N0CALL") && !strcmp(x->text, "hi there"), "APRS: a message");
    x = find(r, n, "FT8", "");
    check(x && strstr(x->text, "CQ N0ABC JO92") && strstr(x->text, "-12 dB"), "FT8: the decode and its SNR");

    x = find(r, n, "RS41", "X1234567");
    check(x && x->dur == 16 && x->pos && fabs(x->lat - 52.2) < 1e-6 && !strcmp(x->text, "5200 m"),
          "RS41: one row, 16 s, the last position (every 10 s)");
    x = find(r, n, "RS41", "X7654321");
    check(x && !x->pos && !strcmp(x->text, "no GPS fix"), "RS41: a second sonde, no fix yet");

    check(log_count_since(path, t0 + 60) == 6, "rows since a time: 6");
    long long gone = r[0].id;
    check(log_delete(path, gone) && !log_delete(path, gone) && log_list(path, 0, 64, r) == 12 && r[0].id != gone,
          "one row deleted, a second time nothing");
    printf("%s\n", fails ? "FAILED" : "all right");
    return fails != 0;
}
