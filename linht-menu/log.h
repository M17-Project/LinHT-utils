/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * LOG: what the radio heard and sent, one row each, in an SQLite file on
 * /home (it stays over updates, there is room for years of it).
 *
 * The rows come from the lines the mode programs write to the menu, so
 * the logger needs nothing else of the menu: log_feed() gets every line,
 * the mode it came from, the frequency and the own identity.
 *
 * - A call (M17 CALL..END, TETRA VOICE 1..0 with its talker, RADE from
 *   its squelch opening to its closing, an own transmission TX on..off,
 *   FM too) is a row with
 *   its start and its duration. The row is written when it starts, the
 *   duration when it ends.
 * - A page, an APRS packet, an SDS, an FT8/FT4/WSPR decode is a row of
 *   its own, no duration.
 * - A radiosonde is one row per serial number, its last position and
 *   height kept up to date (every 10 s at most).
 * - M17: the Channel Access Number, the payload (voice, data, encrypted,
 *   decrypted or not, signed), the extended callsigns (ECD, "via"), the
 *   position and the text of the META, as they come during the call.
 * - TETRA: the call type (and "encrypted"), the cell (MCC-MNC, colour
 *   code, location area) in TMO, the channel state in DMO, and the
 *   bad-frame rate of the voice at the end of each row.
 * - DMR: a row per call from DMR CALL to DMR END, on each slot apart (a
 *   repeater carries two at once): source and destination IDs, the type
 *   ("group" or "private", "emergency", "encrypted"), the slot and colour
 *   code as the channel ("TS2 CC1"), the talker alias as the text, the
 *   GPS position. Data headers are rows of their own, CSBKs are not
 *   logged (preambles come by the dozen).
 * - YSF, D-STAR, NXDN, dPMR: a row per call (CALL to END) with the
 *   callsigns or IDs, YSF the call mode and DG-ID as the type and the
 *   repeaters as "via", D-STAR RPT1 and RPT2 as "via" and the text
 *   message as the text, NXDN the RAN and dPMR the colour code as the
 *   channel, dPMR emergency in the type.
 *
 * Table log: id, ts (start, Unix time), dur (s), mode, freq (Hz), dir ("rx"
 * or "tx"), src, dst, text, lat, lon (degrees, NULL without a position),
 * can (M17, NULL elsewhere), kind (payload or call type), via (M17 ECD),
 * cell (TETRA TMO), chan (TETRA DMO), bad (% of bad voice frames, NULL
 * unknown).
 */
#ifndef LOG_H
#define LOG_H

#include <stdbool.h>
#include <time.h>

#define LOG_DB "/home/log/log.db"

struct log_row {
    long long id, ts;
    int dur;
    char mode[12], dir[4], src[24], dst[24], text[200];
    long freq;
    bool pos;
    double lat, lon;
    int can;           /* -1 none */
    char kind[56], via[48], cell[64], chan[48];
    double bad;        /* < 0 unknown */
};

struct logger {
    char path[128];
    /* the call or session open now: its row and what it is */
    long long open_id;
    time_t open_ts, open_upd;
    char open_kind;   /* 0 none, 'c' call, 't' transmission, 's' squelch, 'r' sonde */
    char open_key[24]; /* the sonde serial, the TETRA talker */
    /* TETRA: the last CALL and TALK, the cell, the channel, the frame counts */
    char t_src[24], t_dst[24], t_what[56];
    char cell[64], chan[48];
    unsigned frames, bad, open_frames, open_bad;
    bool tetra_open; /* the open row counts bad frames */
    /* DMR: the open call of each slot (0 not known, 1, 2) */
    long long dmr_id[3];
    time_t dmr_ts[3];
    unsigned dmr_src[3];
};

/* path NULL: LOG_DB. Makes the directory and the table when it is needed */
void log_init(struct logger *lg, const char *path);

/*
 * One line of a mode program. mode: the name shown ("M17", "TETRA DMO",
 * "FM", ...), freq the receive or transmit frequency, own the own
 * callsign or ISSI, squelch: true where a squelch opening is a call worth
 * a row (RADE: a FreeDV signal is decoded), false elsewhere (FM: noise,
 * a carrier, no callsign). now: the time of the line.
 */
void log_feed(struct logger *lg, const char *mode, long freq, const char *own, bool squelch, const char *line,
              time_t now);

/* an open call or session ends now */
void log_close(struct logger *lg, time_t now);

/* the mode stops: what is open ends, the cell, channel and call are forgotten */
void log_end(struct logger *lg, time_t now);

/* rows, newest first, from the offset: how many were read, -1 on error */
int log_list(const char *path, int offset, int n, struct log_row *out);

/* one row away: true if it was there */
bool log_delete(const char *path, long long id);

/* rows since a time (the count of today on the tile), -1 on error */
int log_count_since(const char *path, time_t since);

#endif
