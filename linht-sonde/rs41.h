/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Vaisala RS41 radiosonde frames: descrambling, Reed-Solomon correction,
 * block CRCs and the blocks with the sonde's identity and position. No
 * hardware here, see rs41_dem.h for the demodulator.
 *
 * The frame format follows the open decoders that found it: rs1729's
 * rs41mod.c (github.com/rs1729/RS, GPL-3.0) and SDRangel's radiosonde.cpp
 * (Jon Beniston, GPL-3.0). This code is written anew from that description.
 *
 * A frame, after its 8-byte sync word: 48 bytes of Reed-Solomon parity (two
 * RS(255,231) codewords over GF(256), polynomial 0x11D, first root alpha^0),
 * at 0x38 the frame type (0x0F: 320 bytes, 0xF0: 518 bytes), then blocks
 * from 0x39 on: type, length, data, CRC-16 (polynomial 0x1021, start 0xFFFF,
 * over the data, little-endian). On the air every byte is XORed with a
 * 64-byte mask (the sync word too) and sent least significant bit first,
 * GFSK at 4800 bit/s, +-2.4 kHz.
 */
#ifndef RS41_H
#define RS41_H

#include <stdbool.h>
#include <stdint.h>

#define RS41_STD_LEN 320 /* bytes of a frame with the sync word */
#define RS41_EXT_LEN 518
#define RS41_SYNC_LEN 8
#define RS41_BAUD 4800

/* the sync word as sent (scrambled), first byte first, LSB first */
extern const uint8_t rs41_sync[RS41_SYNC_LEN];

struct rs41_info {
    bool status;         /* the status block (0x79) passed its CRC */
    char serial[9];      /* for example "T1234567" */
    uint16_t frame;      /* frame number, one a second */
    float batt_v;        /* battery, V */
    bool pos;            /* the GPS position block (0x7B) passed its CRC */
    double lat, lon;     /* degrees, WGS84 */
    double alt;          /* m above the WGS84 ellipsoid */
    float vn, ve, vu;    /* m/s: north, east, up */
    uint8_t sats;        /* satellites in the solution */
    bool time;           /* GPS time (block 0x7C) */
    uint16_t gps_week;
    uint32_t gps_tow_ms; /* time of week */
    bool ptu;            /* a PTU block was there (not decoded yet) */
    bool encrypted;      /* an encrypted block (military RS41-SGM) */
    int fixed;           /* bytes Reed-Solomon corrected */
};

/* XOR with the mask, from frame position 0 (the sync word) on: both ways */
void rs41_scramble(uint8_t *frame, int len);

/* frame length from the type byte, 0 if it is neither */
int rs41_frame_len(const uint8_t *frame);

/* Reed-Solomon over a descrambled frame of len bytes (320 or 518): the
 * bytes corrected, -1 if a codeword has too many errors (frame unchanged) */
int rs41_correct(uint8_t *frame, int len);

/* the parity bytes of a descrambled frame, for tests and the encoder */
void rs41_encode(uint8_t *frame, int len);

uint16_t rs41_crc(const uint8_t *data, int len);

/* the blocks of a corrected frame */
void rs41_parse(const uint8_t *frame, int len, struct rs41_info *info);

#endif
