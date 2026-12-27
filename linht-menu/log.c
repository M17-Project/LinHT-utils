/* SPDX-License-Identifier: GPL-3.0-or-later */
/* LOG: rows from the lines of the mode programs, see log.h */
#include "log.h"

#include <errno.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define SONDE_UPDATE_S 10 /* a sonde's row: its position at most this often */

static const char *const schema =
    "CREATE TABLE IF NOT EXISTS log (id INTEGER PRIMARY KEY, ts INTEGER NOT NULL, dur INTEGER NOT NULL "
    "DEFAULT 0, mode TEXT NOT NULL, freq INTEGER, dir TEXT NOT NULL, src TEXT, dst TEXT, text TEXT, "
    "lat REAL, lon REAL, can INTEGER, kind TEXT, via TEXT, cell TEXT, chan TEXT, bad REAL);"
    "CREATE INDEX IF NOT EXISTS log_ts ON log (ts);";

void log_init(struct logger *lg, const char *path)
{
    memset(lg, 0, sizeof(*lg));
    snprintf(lg->path, sizeof(lg->path), "%s", path ? path : LOG_DB);
}

static sqlite3 *db_open(const char *path, bool write)
{
    sqlite3 *db = NULL;

    if (write) {
        char dir[128], *slash;
        snprintf(dir, sizeof(dir), "%s", path);
        slash = strrchr(dir, '/');
        if (slash && slash != dir) {
            *slash = '\0';
            if (mkdir(dir, 0755) != 0 && errno != EEXIST)
                return NULL;
        }
    }
    if (sqlite3_open_v2(path, &db, write ? SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE : SQLITE_OPEN_READONLY,
                        NULL) != SQLITE_OK) {
        sqlite3_close(db);
        return NULL;
    }
    sqlite3_busy_timeout(db, 500); /* the web UI may read it at the same time */
    if (write && sqlite3_exec(db, schema, NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        return NULL;
    }
    return db;
}

/* a new row: its id, 0 if it was not written */
static long long add(struct logger *lg, time_t ts, const char *mode, long freq, const char *dir, const char *src,
                     const char *dst, const char *text, bool pos, double lat, double lon)
{
    sqlite3 *db = db_open(lg->path, true);
    sqlite3_stmt *q = NULL;
    long long id = 0;

    if (db && sqlite3_prepare_v2(db, "INSERT INTO log (ts, mode, freq, dir, src, dst, text, lat, lon) "
                                 "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, ts);
        sqlite3_bind_text(q, 2, mode, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(q, 3, freq);
        sqlite3_bind_text(q, 4, dir, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(q, 5, src ? src : "", -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(q, 6, dst ? dst : "", -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(q, 7, text ? text : "", -1, SQLITE_TRANSIENT);
        if (pos) {
            sqlite3_bind_double(q, 8, lat);
            sqlite3_bind_double(q, 9, lon);
        }
        if (sqlite3_step(q) == SQLITE_DONE)
            id = sqlite3_last_insert_rowid(db);
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
    return id;
}

/* the duration of a row, and its text and position if given */
static void update(struct logger *lg, long long id, int dur, const char *text, bool pos, double lat, double lon)
{
    sqlite3 *db = db_open(lg->path, true);
    sqlite3_stmt *q = NULL;

    if (db && sqlite3_prepare_v2(db, "UPDATE log SET dur = ?, text = COALESCE(?, text), lat = CASE WHEN ? THEN ? "
                                 "ELSE lat END, lon = CASE WHEN ? THEN ? ELSE lon END WHERE id = ?",
                                 -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int(q, 1, dur);
        if (text)
            sqlite3_bind_text(q, 2, text, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(q, 3, pos);
        sqlite3_bind_double(q, 4, lat);
        sqlite3_bind_int(q, 5, pos);
        sqlite3_bind_double(q, 6, lon);
        sqlite3_bind_int64(q, 7, id);
        sqlite3_step(q);
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
}

/* one column of a row: text (val), or a number (num) when val is NULL */
static void set_col(struct logger *lg, long long id, const char *col, const char *val, double num)
{
    static const char *const ok[] = { "can", "kind", "via", "cell", "chan", "bad", "text" };
    sqlite3 *db;
    sqlite3_stmt *q = NULL;
    char sql[64];
    bool known = false;

    for (unsigned i = 0; i < sizeof(ok) / sizeof(ok[0]); i++)
        known |= !strcmp(col, ok[i]);
    if (!id || !known)
        return;
    db = db_open(lg->path, true);
    snprintf(sql, sizeof(sql), "UPDATE log SET %s = ? WHERE id = ?", col);
    if (db && sqlite3_prepare_v2(db, sql, -1, &q, NULL) == SQLITE_OK) {
        if (val)
            sqlite3_bind_text(q, 1, val, -1, SQLITE_TRANSIENT);
        else
            sqlite3_bind_double(q, 1, num);
        sqlite3_bind_int64(q, 2, id);
        sqlite3_step(q);
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
}

void log_close(struct logger *lg, time_t now)
{
    if (lg->open_kind && lg->open_id && lg->tetra_open && lg->frames > lg->open_frames)
        set_col(lg, lg->open_id, "bad", NULL,
                100.0 * (lg->bad - lg->open_bad) / (double)(lg->frames - lg->open_frames));
    lg->tetra_open = false;
    if (lg->open_kind && lg->open_id)
        update(lg, lg->open_id, (int)(now - lg->open_ts), NULL, false, 0, 0);
    lg->open_kind = 0;
    lg->open_id = 0;
    lg->open_key[0] = '\0';
}

static void dmr_close(struct logger *lg, int s, time_t now)
{
    if (lg->dmr_id[s])
        update(lg, lg->dmr_id[s], (int)(now - lg->dmr_ts[s]), NULL, false, 0, 0);
    lg->dmr_id[s] = 0;
}

void log_end(struct logger *lg, time_t now)
{
    log_close(lg, now);
    for (int s = 0; s < 3; s++)
        dmr_close(lg, s, now);
    lg->t_src[0] = lg->t_dst[0] = lg->t_what[0] = '\0';
    lg->cell[0] = lg->chan[0] = '\0';
    lg->frames = lg->bad = 0;
}

static void open_row(struct logger *lg, char kind, const char *key, time_t now, const char *mode, long freq,
                     const char *dir, const char *src, const char *dst, const char *text, bool pos, double lat,
                     double lon)
{
    log_close(lg, now);
    lg->open_id = add(lg, now, mode, freq, dir, src, dst, text, pos, lat, lon);
    lg->open_kind = kind;
    lg->open_ts = lg->open_upd = now;
    snprintf(lg->open_key, sizeof(lg->open_key), "%s", key ? key : "");
}

/* a TETRA voice row: the call type, the cell or the channel, the frame counts at its start */
static void tetra_row(struct logger *lg, time_t now, const char *mode, long freq, const char *talker)
{
    open_row(lg, 'c', talker, now, mode, freq, "rx", talker, lg->t_dst, "", false, 0, 0);
    set_col(lg, lg->open_id, "kind", lg->t_what, 0);
    if (lg->cell[0])
        set_col(lg, lg->open_id, "cell", lg->cell, 0);
    if (lg->chan[0])
        set_col(lg, lg->open_id, "chan", lg->chan, 0);
    lg->open_frames = lg->frames;
    lg->open_bad = lg->bad;
    lg->tetra_open = true;
}

/* M17 TYPE: the payload, the encryption and whether it was decrypted, signed */
static void m17_kind(unsigned type, int dec, char *out, size_t n)
{
    static const char *const data[] = { "reserved", "data", "voice", "voice+data" };
    static const char *const enc[] = { "", "scrambled", "AES", "encrypted" };
    unsigned e = type >> 3 & 3;

    snprintf(out, n, "%s%s%s%s%s", data[type >> 1 & 3], e ? ", " : "", enc[e],
             e ? (dec > 0 ? " ok" : " no key") : "", type & 0x800 ? ", signed" : "");
}

void log_feed(struct logger *lg, const char *mode, long freq, const char *own, bool squelch, const char *l,
              time_t now)
{
    char a[24], b[24], c[40], d[24];
    int n = 0;

    /* an own transmission, every mode */
    if (!strncmp(l, "TX on", 5)) {
        open_row(lg, 't', NULL, now, mode, freq, "tx", own, "", "", false, 0, 0);
        return;
    }
    if (!strncmp(l, "TX off", 6) || !strncmp(l, "RX ", 3)) {
        if (lg->open_kind == 't')
            log_close(lg, now);
        return;
    }
    if (lg->open_kind == 't')
        return; /* while sending: nothing heard */

    /* M17: CALL SRC > DST CAN N TYPE XXXX DEC D, META, END */
    int can = -1, dec = 0;
    unsigned type = 0;
    if (sscanf(l, "CALL %23s > %23s CAN %d TYPE %x DEC %d", a, b, &can, &type, &dec) >= 2 && strstr(l, " CAN ")) {
        char k[40];
        open_row(lg, 'c', NULL, now, mode, freq, "rx", a, b, "", false, 0, 0);
        if (can >= 0)
            set_col(lg, lg->open_id, "can", NULL, can);
        m17_kind(type, dec, k, sizeof(k));
        set_col(lg, lg->open_id, "kind", k, 0);
        return;
    }
    if (!strncmp(l, "META ", 5) && lg->open_kind == 'c') {
        float lat, lon;
        n = 0;
        if (sscanf(l, "META ecd %23s %23s", a, b) == 2) {
            char v[48];
            snprintf(v, sizeof(v), "%s %s", a, b);
            set_col(lg, lg->open_id, "via", v, 0);
        } else if (sscanf(l, "META pos %f %f", &lat, &lon) == 2) {
            update(lg, lg->open_id, (int)(now - lg->open_ts), NULL, true, lat, lon);
        } else if (sscanf(l, "META %23s %n", a, &n) == 1 && n > 0 && strcmp(a, "ecd") && strcmp(a, "pos")) {
            set_col(lg, lg->open_id, "text", l + n, 0);
        }
        return;
    }
    if (!strncmp(l, "END", 3) && (l[3] == ' ' || l[3] == '\0')) {
        if (lg->open_kind == 'c')
            log_close(lg, now);
        return;
    }

    /* TETRA: CALL WHAT SRC > DST [encrypted], TALK SSI, VOICE 1|0, TEXT */
    if (sscanf(l, "CALL %39s %23s > %23s", c, a, b) == 3) {
        snprintf(lg->t_what, sizeof(lg->t_what), "%s%s", c, strstr(l, " encrypted") ? " encrypted" : "");
        snprintf(lg->t_src, sizeof(lg->t_src), "%s", a);
        snprintf(lg->t_dst, sizeof(lg->t_dst), "%s", b);
        return;
    }
    if (sscanf(l, "TALK %15s", a) == 1) {
        snprintf(lg->t_src, sizeof(lg->t_src), "%s", a);
        /* another talker in the same call: a row of its own */
        if (lg->open_kind == 'c' && strcmp(lg->open_key, a))
            tetra_row(lg, now, mode, freq, a);
        return;
    }
    if (!strncmp(l, "VOICE 1", 7)) {
        if (lg->open_kind != 'c')
            tetra_row(lg, now, mode, freq, lg->t_src);
        return;
    }
    if (sscanf(l, "CELL %23s cc %23s", a, b) == 2) {
        snprintf(lg->cell, sizeof(lg->cell), "%s cc %s", a, b); /* a new cell: its LA comes after it */
        return;
    }
    if (sscanf(l, "LA %23s", a) == 1) {
        char *at = strstr(lg->cell, " la ");
        if (at)
            *at = '\0';
        if (lg->cell[0])
            snprintf(lg->cell + strlen(lg->cell), sizeof(lg->cell) - strlen(lg->cell), " la %.6s", a);
        return;
    }
    if (sscanf(l, "CHANNEL %23s %23s", a, b) == 2) {
        snprintf(lg->chan, sizeof(lg->chan), "%s %s", a, b);
        return;
    }
    unsigned fr, bd;
    if (sscanf(l, "STAT level %*f offset %*f frames %u bad %u", &fr, &bd) == 2) {
        lg->frames = fr;
        lg->bad = bd;
        return;
    }
    if (!strncmp(l, "VOICE 0", 7)) {
        if (lg->open_kind == 'c')
            log_close(lg, now);
        return;
    }
    if (sscanf(l, "TEXT %23s > %23s %n", a, b, &n) == 2 && n > 0) {
        add(lg, now, mode, freq, "rx", a, b, l + n, false, 0, 0);
        return;
    }

    /* RADE: the squelch, a decoded signal (FM squelch openings are not logged) */
    if (!strncmp(l, "SQ open", 7)) {
        if (squelch && lg->open_kind != 's')
            open_row(lg, 's', NULL, now, mode, freq, "rx", "", "", "", false, 0, 0);
        return;
    }
    if (!strncmp(l, "SQ closed", 9)) {
        if (lg->open_kind == 's')
            log_close(lg, now);
        return;
    }

    /* DMR: CALL SLOT CC G|P SRC DST FLAGS, END SLOT SRC, ALIAS, GPS, DATA */
    if (!strncmp(l, "DMR ", 4)) {
        int s, cc;
        char g, fl[8];
        unsigned src, dst;
        float lat, lon;
        n = 0;
        if (sscanf(l, "DMR CALL %d %d %c %u %u %7s", &s, &cc, &g, &src, &dst, fl) == 6 && s >= 0 && s <= 2) {
            char k[40], ch[24];
            dmr_close(lg, s, now);
            snprintf(a, sizeof(a), "%u", src);
            snprintf(b, sizeof(b), "%u", dst);
            snprintf(k, sizeof(k), "%s%s%s", g == 'G' ? "group" : "private", strchr(fl, 'E') ? " emergency" : "",
                     strchr(fl, 'X') ? " encrypted" : "");
            if (s)
                snprintf(ch, sizeof(ch), "TS%d CC%d", s, cc);
            else
                snprintf(ch, sizeof(ch), "CC%d", cc);
            lg->dmr_id[s] = add(lg, now, mode, freq, "rx", a, b, "", false, 0, 0);
            lg->dmr_ts[s] = now;
            lg->dmr_src[s] = src;
            set_col(lg, lg->dmr_id[s], "kind", k, 0);
            set_col(lg, lg->dmr_id[s], "chan", ch, 0);
        } else if (sscanf(l, "DMR END %d %u", &s, &src) == 2 && s >= 0 && s <= 2) {
            if (lg->dmr_src[s] == src)
                dmr_close(lg, s, now);
        } else if (sscanf(l, "DMR ALIAS %d %u %n", &s, &src, &n) == 2 && n > 0 && s >= 0 && s <= 2) {
            if (lg->dmr_id[s] && lg->dmr_src[s] == src)
                set_col(lg, lg->dmr_id[s], "text", l + n, 0);
        } else if (sscanf(l, "DMR GPS %d %u %f %f", &s, &src, &lat, &lon) == 4 && s >= 0 && s <= 2) {
            if (lg->dmr_id[s] && lg->dmr_src[s] == src)
                update(lg, lg->dmr_id[s], (int)(now - lg->dmr_ts[s]), NULL, true, lat, lon);
        } else if (sscanf(l, "DMR DATA %d %d %c %u %u", &s, &cc, &g, &src, &dst) == 5) {
            snprintf(a, sizeof(a), "%u", src);
            snprintf(b, sizeof(b), "%u", dst);
            long long id = add(lg, now, mode, freq, "rx", a, b, "data header", false, 0, 0);
            set_col(lg, id, "kind", g == 'G' ? "group data" : "private data", 0);
        }
        return;
    }

    /* YSF, NXDN, D-STAR, dPMR: a call row each */
    {
        char x[4][24], gc;
        int ran, dgid, dt, cc;
        unsigned src, dst;
        n = 0;
        if (sscanf(l, "YSF CALL %23s %23s %c %d %d", x[0], x[1], &gc, &dgid, &dt) == 5) {
            char k[40];
            snprintf(k, sizeof(k), "%s DG-ID %d", gc == 'G' ? "group" : "individual", dgid);
            open_row(lg, 'c', x[0], now, mode, freq, "rx", x[0], strcmp(x[1], "-") ? x[1] : "", "", false, 0, 0);
            set_col(lg, lg->open_id, "kind", k, 0);
            return;
        }
        if (sscanf(l, "YSF RPT %23s %23s %23s", x[0], x[1], x[2]) == 3) {
            if (lg->open_kind == 'c' && !strcmp(lg->open_key, x[0])) {
                char v[48];
                snprintf(v, sizeof(v), "%s %s", x[1], x[2]);
                set_col(lg, lg->open_id, "via", v, 0);
            }
            return;
        }
        if (sscanf(l, "NXDN CALL %d %c %u %u", &ran, &gc, &src, &dst) == 4) {
            char ch[16];
            snprintf(a, sizeof(a), "%u", src);
            snprintf(b, sizeof(b), "%u", dst);
            snprintf(ch, sizeof(ch), "RAN %d", ran);
            open_row(lg, 'c', a, now, mode, freq, "rx", a, b, "", false, 0, 0);
            set_col(lg, lg->open_id, "kind", gc == 'G' ? "group" : "individual", 0);
            set_col(lg, lg->open_id, "chan", ch, 0);
            return;
        }
        if (sscanf(l, "NXDN DATA %d %c %u %u", &ran, &gc, &src, &dst) == 4) {
            snprintf(a, sizeof(a), "%u", src);
            snprintf(b, sizeof(b), "%u", dst);
            long long id = add(lg, now, mode, freq, "rx", a, b, "data", false, 0, 0);
            set_col(lg, id, "kind", gc == 'G' ? "group data" : "individual data", 0);
            return;
        }
        if (sscanf(l, "DSTAR CALL %23s %23s %23s %23s", x[0], x[1], x[2], x[3]) == 4) {
            char v[48];
            open_row(lg, 'c', x[0], now, mode, freq, "rx", x[0], strcmp(x[1], "-") ? x[1] : "", "", false, 0, 0);
            snprintf(v, sizeof(v), "%s %s", x[2], x[3]);
            set_col(lg, lg->open_id, "via", v, 0);
            return;
        }
        if (sscanf(l, "DSTAR TEXT %23s %n", x[0], &n) == 1 && n > 0) {
            if (lg->open_kind == 'c' && !strcmp(lg->open_key, x[0]))
                set_col(lg, lg->open_id, "text", l + n, 0);
            return;
        }
        if (sscanf(l, "DPMR CALL %23s %23s %d %3s", x[0], x[1], &cc, x[2]) == 4) {
            char ch[16];
            snprintf(ch, sizeof(ch), "CC %d", cc);
            open_row(lg, 'c', x[1], now, mode, freq, "rx", x[1], x[0], "", false, 0, 0);
            set_col(lg, lg->open_id, "chan", ch, 0);
            if (x[2][0] == 'E')
                set_col(lg, lg->open_id, "kind", "emergency", 0);
            return;
        }
        if (!strncmp(l, "YSF END", 7) || !strncmp(l, "NXDN END", 8) || !strncmp(l, "DSTAR END", 9) ||
            !strncmp(l, "DPMR END", 8)) {
            if (lg->open_kind == 'c')
                log_close(lg, now);
            return;
        }
    }

    /* DAPNET: PAGE RIC FUNC BAUD ERRORS ok|damaged TEXT, whole pages only */
    unsigned ric;
    int func, baud, err;
    if (sscanf(l, "PAGE %u %d %d %d %23s %n", &ric, &func, &baud, &err, d, &n) == 5) {
        if (!strcmp(d, "ok") && n > 0) {
            snprintf(a, sizeof(a), "%u", ric);
            add(lg, now, mode, freq, "rx", a, "", l + n, false, 0, 0);
        }
        return;
    }

    /* APRS SRC LAT LON TO TEXT */
    char la[24], lo[24];
    n = 0;
    if (sscanf(l, "APRS %23s %23s %23s %23s %n", a, la, lo, b, &n) == 4) {
        bool pos = strcmp(la, "-") != 0;
        add(lg, now, mode, freq, "rx", a, strcmp(b, "-") ? b : "", n ? l + n : "", pos, atof(la), atof(lo));
        return;
    }

    /* RS41: SONDE SERIAL FRAME LAT LON ALT ... one row per serial */
    if (sscanf(l, "SONDE %23s %*u %23s %23s %23s", a, la, lo, d) == 4) {
        bool pos = strcmp(la, "-") != 0;
        char t[40];
        if (pos)
            snprintf(t, sizeof(t), "%.0f m", atof(d));
        else
            snprintf(t, sizeof(t), "no GPS fix");
        if (lg->open_kind != 'r' || strcmp(lg->open_key, a)) {
            open_row(lg, 'r', a, now, mode, freq, "rx", a, "", t, pos, atof(la), atof(lo));
        } else if (now - lg->open_upd >= SONDE_UPDATE_S) {
            update(lg, lg->open_id, (int)(now - lg->open_ts), t, pos, atof(la), atof(lo));
            lg->open_upd = now;
        }
        return;
    }

    /* FT8, FT4, WSPR: DEC MODE HHMMSS SNR DT FREQ TEXT */
    int snr;
    float dt, fq;
    if (sscanf(l, "DEC %23s %23s %d %f %f %n", a, b, &snr, &dt, &fq, &n) == 5 && n > 0) {
        char t[200], m[12];
        snprintf(t, sizeof(t), "%s  %+d dB %.0f Hz", l + n, snr, fq);
        for (int i = 0; a[i] && i < (int)sizeof(m) - 1; i++)
            m[i] = (char)(a[i] >= 'a' && a[i] <= 'z' ? a[i] - 32 : a[i]), m[i + 1] = '\0';
        add(lg, now, m, freq, "rx", "", "", t, false, 0, 0);
        return;
    }
}

int log_list(const char *path, int offset, int n, struct log_row *out)
{
    sqlite3 *db = db_open(path ? path : LOG_DB, false);
    sqlite3_stmt *q = NULL;
    int k = 0;

    if (!db)
        return -1;
    if (sqlite3_prepare_v2(db, "SELECT id, ts, dur, mode, freq, dir, src, dst, text, lat, lon, can, kind, via, "
                           "cell, chan, bad FROM log "
                           "ORDER BY ts DESC, id DESC LIMIT ? OFFSET ?", -1, &q, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        return -1;
    }
    sqlite3_bind_int(q, 1, n);
    sqlite3_bind_int(q, 2, offset);
    while (k < n && sqlite3_step(q) == SQLITE_ROW) {
        struct log_row *r = &out[k++];
        const char *s;
        memset(r, 0, sizeof(*r));
        r->id = sqlite3_column_int64(q, 0);
        r->ts = sqlite3_column_int64(q, 1);
        r->dur = sqlite3_column_int(q, 2);
#define COL(i, f)                                                                                             \
    s = (const char *)sqlite3_column_text(q, i);                                                              \
    snprintf(r->f, sizeof(r->f), "%s", s ? s : "")
        COL(3, mode);
        COL(5, dir);
        COL(6, src);
        COL(7, dst);
        COL(8, text);
        COL(12, kind);
        COL(13, via);
        COL(14, cell);
        COL(15, chan);
#undef COL
        r->can = sqlite3_column_type(q, 11) != SQLITE_NULL ? sqlite3_column_int(q, 11) : -1;
        r->bad = sqlite3_column_type(q, 16) != SQLITE_NULL ? sqlite3_column_double(q, 16) : -1;
        r->freq = (long)sqlite3_column_int64(q, 4);
        r->pos = sqlite3_column_type(q, 9) != SQLITE_NULL;
        r->lat = sqlite3_column_double(q, 9);
        r->lon = sqlite3_column_double(q, 10);
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
    return k;
}

bool log_delete(const char *path, long long id)
{
    sqlite3 *db = db_open(path ? path : LOG_DB, true);
    sqlite3_stmt *q = NULL;
    bool ok = false;

    if (db && sqlite3_prepare_v2(db, "DELETE FROM log WHERE id = ?", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, id);
        ok = sqlite3_step(q) == SQLITE_DONE && sqlite3_changes(db) == 1;
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
    return ok;
}

int log_count_since(const char *path, time_t since)
{
    sqlite3 *db = db_open(path ? path : LOG_DB, false);
    sqlite3_stmt *q = NULL;
    int n = -1;

    if (!db)
        return -1;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM log WHERE ts >= ?", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, since);
        if (sqlite3_step(q) == SQLITE_ROW)
            n = sqlite3_column_int(q, 0);
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
    return n;
}
