/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-menu: the main menu of the LinHT, shown at boot.
 *
 * The look follows the FART field UI: the Terminus 6x12 bitmap font, its
 * 9-colour palette, a 12 px header (callsign, clock, GNSS, battery) and a
 * 12 px footer with the key hints. Keys: arrows move, 1..9 open a cell
 * directly, ENT opens, ESC goes back.
 *
 * RADIO picks the operating mode:
 *   M17         linht-m17 -R, PTT transmits, # writes an SMS, * settings.
 *   (DAPNET, APRS, DMR, YSF, D-STAR, NXDN, dPMR: linht-dapnet, linht-aprs,
 *   linht-dmr, ..., the same receiver with a decoder each, receive only)
 *   FM, AM,     linht-analog. PTT transmits in FM, USB and LSB (the SSB
 *   USB, LSB    filter of the RX screen also on transmit), AM receives only.
 *   RADE2       linht-rade, RADE V2 of FreeDV, PTT transmits.
 *   TETRA       TMO and DMO: linht-tetra, PTT transmits.
 *   CARI (0)    linht-cari, the radio as a CARI 2.1 slave for a master on
 *               the network (the I/Q streams over ZeroMQ), its status lines.
 * FART (2)      an IP network over the radio. Its own screen takes over
 *               the display, the menu comes back after it (fart.c).
 * EXTRA (#)     a signal generator (linht-siggen) and a tone generator
 *               (tonegen.c), tests and games (extra.c, render3d.c).
 *   All of them open hw:SX1255 themselves, so linht-zmq-proxy is stopped
 *   while they run.
 *
 * POWER and SYSTEM are pages of the menu, refreshed once a second.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <sys/timex.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <raylib.h>
#include <rlgl.h> /* rlDrawRenderBatchActive: the screenshot */
#include <sqlite3.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-daemon.h>
#include <sx1255.h>
#include <liblinht-ctrl.h>

#include "font6x12.h"
#include "icons.h"
#include "keypad.h"
#include "sms_edit.h"
#include "log.h"
#include "lcd_backlight.h"
#include "../linht-cal/caltab.h"
#include "../linht-tetra/tetra_keys.h"
#include "../linht-m17/m17_keys.h"
#include "spectrum.h"
#include "sats.h"
#include "fart.h"
#include "demo.h"
#include "extra.h"
#include "tonegen.h"
#include "ring.h"
#include "../volume_ctrl/knob.h"
#include "../rxagc/rx_agc.h"

#define W 160
#define H 128
#define FW FU_FONT_W
#define FH FU_FONT_H

#define SETTINGS_FILE "/usr/share/linht/settings.yaml"
#define STATE_FILE "/var/lib/linht/menu-state"
#define GRC_DIR "/usr/share/linht/grc/"
#define RUN_DIR "/run/linht-menu"
#define TETRA_BIN "/usr/bin/linht-tetra"
#define M17_BIN "/usr/bin/linht-m17"
#define ANALOG_BIN "/usr/bin/linht-analog"
/* DAPNET, APRS and the digital voice modes: the same receiver, a program
 * each, /usr/bin/linht-KEY (the mode's key) */
#define RADE_BIN "/usr/bin/linht-rade"
#define SONDE_BIN "/usr/bin/linht-sonde"
#define FT8_BIN "/usr/bin/linht-ft8"
#define CARI_BIN "/usr/bin/linht-cari"
#define CAL_BIN "/usr/bin/linht-cal"
#define CAL_LNA "20" /* the calibrations were checked with it, not cfg.lna */
#define TLE_FETCH "/usr/bin/linht-tle-fetch"
#define M17_META_FILE "/var/lib/linht/m17-meta-text"
#define TX_OFF "/usr/bin/linht-tx-off"
#define LPM_MODE "/sys/devices/platform/imx93-lpm/mode"
#define CPU_TEMP "/sys/class/thermal/thermal_zone0/temp"

#define SPI_DEV "/dev/spidev0.0"
#define GPIO_CHIP "/dev/gpiochip0"
#define SX_RST_PIN 22

#define F_MIN 356000000L /* receive: the SX1255 PLL locks down to 356 MHz */
#define SETTINGS_TMP "/usr/share/linht/settings.yaml.tmp"
#define SDS_TEXT_MAX 140 /* as linht-tetra sends */
#define F_MAX 511999969L /* the top of the SX1255 frequency register */

/* FART field UI palette (UX.md) */
static const Color C_BG = { 0, 0, 0, 255 };
static const Color C_BAR = { 0, 30, 90, 255 };
static const Color C_SEL = { 0, 70, 170, 255 };
static const Color C_TXT = { 255, 255, 255, 255 };
static const Color C_DIM = { 180, 180, 180, 255 };
static const Color C_VAL = { 80, 230, 255, 255 };
static const Color C_OK = { 60, 255, 60, 255 };
static const Color C_WARN = { 255, 200, 0, 255 };
static const Color C_BAD = { 255, 60, 50, 255 };
static const Color C_GRID = { 70, 70, 70, 255 };

/* ---- drawing --------------------------------------------------------- */

static Font font;

/* glyphs beyond ASCII (Latin-1, Latin Extended-A, Cyrillic with the
 * Ukrainian letters), after those of font6x12.h: dev/font_ext.py */
#include "font6x12_ext.h"
#define extra_glyphs font6x12_ext
#define EXTRA_N FONT6X12_EXT_N

/*
 * One glyph for every code point from 32 to FONT_LAST, in order: raylib
 * built without SUPPORT_UNORDERED_CHARSET takes the glyph of a code point at
 * index cp - 32, with it it searches. The ones no font has stay blank.
 * The atlas is a grid, 64 glyphs a row: one long row would be too wide for
 * a texture.
 */
#define FONT_LAST 0x491 /* the last code point: Cyrillic small ghe with upturn */
#define FONT_N (FONT_LAST - FU_FONT_FIRST + 1)
#define ATLAS_COLS 64

/*
 * The four arrow keys, for the hints at the bottom. Their code points are far
 * past FONT_LAST: text_s() draws them from places in the font that nothing
 * else uses (the C1 control characters).
 */
#define AR_UD "\u25b2\u25bc"
#define AR_LR "\u25c0\u25b6"
#define ARROW_AT 0x81
static const struct {
    int cp;
    unsigned char rows[FU_FONT_H];
} arrows[4] = {
    { 0x25b2, { 0, 0, 0, 0, 0x20, 0x70, 0x70, 0xf8, 0xf8 } },
    { 0x25bc, { 0, 0, 0, 0, 0xf8, 0xf8, 0x70, 0x70, 0x20 } },
    { 0x25c0, { 0, 0, 0, 0x10, 0x30, 0x70, 0xf0, 0x70, 0x30, 0x10 } },
    { 0x25b6, { 0, 0, 0, 0x40, 0x60, 0x70, 0x78, 0x70, 0x60, 0x40 } },
};

static Font make_bitmap_font(void)
{
    Font f;
    const int rows_n = (FONT_N + ATLAS_COLS - 1) / ATLAS_COLS;
    Image atlas = GenImageColor(FW * ATLAS_COLS, FH * rows_n, BLANK);
    static const unsigned char blank[FU_FONT_H];

    memset(&f, 0, sizeof(f));
    f.baseSize = FH;
    f.glyphCount = FONT_N;
    f.glyphs = MemAlloc(FONT_N * sizeof(GlyphInfo));
    f.recs = MemAlloc(FONT_N * sizeof(Rectangle));
    for (int i = 0; i < FONT_N; i++) {
        int cp = FU_FONT_FIRST + i;
        const unsigned char *rows = blank;
        if (i < FU_FONT_COUNT)
            rows = fu_font6x12[i];
        else if (cp >= ARROW_AT && cp < ARROW_AT + 4)
            rows = arrows[cp - ARROW_AT].rows;
        else
            for (int k = 0; k < EXTRA_N; k++)
                if (extra_glyphs[k].cp == cp)
                    rows = extra_glyphs[k].rows;
        int ax = (i % ATLAS_COLS) * FW, ay = (i / ATLAS_COLS) * FH;
        for (int y = 0; y < FH; y++)
            for (int x = 0; x < FW; x++)
                if (rows[y] & (0x80 >> x))
                    ImageDrawPixel(&atlas, ax + x, ay + y, WHITE);
        f.recs[i] = (Rectangle){ (float)ax, (float)ay, FW, FH };
        f.glyphs[i].value = cp;
        f.glyphs[i].advanceX = FW;
        f.glyphs[i].image = ImageFromImage(atlas, f.recs[i]);
    }
    f.texture = LoadTextureFromImage(atlas);
    UnloadImage(atlas);
    SetTextureFilter(f.texture, TEXTURE_FILTER_POINT);
    return f;
}

/* what the font has, '?' for the rest (code points past FONT_LAST, broken
 * UTF-8): no glyph index outside the font, received text can hold anything */
static void text_s(int x, int y, int scale, Color c, const char *s)
{
    char b[512];
    size_t o = 0;

    while (*s && o + 5 < sizeof(b)) {
        int n = 0, cp = GetCodepoint(s, &n);
        if (n <= 0)
            n = 1;
        int a = 0;
        while (a < 4 && arrows[a].cp != cp)
            a++;
        if (a < 4) {
            b[o++] = (char)0xc2; /* ARROW_AT + a as UTF-8 */
            b[o++] = (char)(ARROW_AT + a);
        } else if (cp < FU_FONT_FIRST || cp > FONT_LAST) {
            b[o++] = '?';
        } else {
            memcpy(b + o, s, (size_t)n);
            o += (size_t)n;
        }
        s += n;
    }
    b[o] = '\0';
    DrawTextEx(font, b, (Vector2){ (float)x, (float)y }, (float)(FH * scale), 0, c);
}

static void text(int x, int y, Color c, const char *s)
{
    text_s(x, y, 1, c, s);
}

/* UTF-8: the next character */
static const char *utf8_next(const char *s)
{
    if (*s)
        s++;
    while (((unsigned char)*s & 0xc0) == 0x80)
        s++;
    return s;
}

/* at most max characters of s into d (size bytes), no character cut in half */
static void utf8_cut(char *d, size_t size, const char *s, int max)
{
    const char *e = s;

    for (int n = 0; *e && n < max; n++) {
        const char *x = utf8_next(e);
        if ((size_t)(x - s) >= size)
            break;
        e = x;
    }
    memcpy(d, s, (size_t)(e - s));
    d[e - s] = '\0';
}

/* characters, not bytes: the degree sign is two bytes of UTF-8 */
static int text_len(const char *s)
{
    int n = 0;

    for (; *s; s++)
        n += ((unsigned char)*s & 0xc0) != 0x80;
    return n;
}

static void rtext(int xr, int y, Color c, const char *s)
{
    text(xr - FW * text_len(s), y, c, s);
}

/*
 * A line longer than cols characters scrolls: it stands for a second and a
 * half, moves left by 4 characters a second to its end, stands there again,
 * and starts over. The main loop draws more often while one is shown.
 */
static bool marquee_on;
static double now_s(void);

static void marquee(int x, int y, Color c, const char *s, int cols)
{
    int len = text_len(s);

    if (len <= cols) {
        text(x, y, c, s);
        return;
    }
    marquee_on = true;
    const double hold = 1.5, cps = 4;
    int over = len - cols;
    double period = 2 * hold + over / cps, t = fmod(now_s(), period);
    int skip = t < hold ? 0 : t < hold + over / cps ? (int)((t - hold) * cps) : over;
    const char *p = s;
    for (int i = 0; i < skip; i++)
        p = utf8_next(p);
    char b[160];
    utf8_cut(b, sizeof(b), p, cols);
    text(x, y, c, b);
}

/* the same place, cut to cols characters: an older line stands still */
static void marquee0(int x, int y, Color c, const char *s, int cols)
{
    char b[160];

    utf8_cut(b, sizeof(b), s, cols);
    text(x, y, c, b);
}

static void ctext(int y, Color c, const char *s)
{
    text((W - FW * text_len(s)) / 2, y, c, s);
}

static void rect(int x, int y, int w, int h, Color c)
{
    DrawRectangle(x, y, w, h, c);
}

/* the satellite of the header, drawn diagonally, 10 x 10 */
/* the envelope of the header while there are unread messages, 9 x 7 */
static const char *env_icon[7] = {
    "#########",
    "##.....##",
    "#.#...#.#",
    "#..#.#..#",
    "#...#...#",
    "#.......#",
    "#########",
};


/* the padlock of the keypad lock and the GNSS pin: antialiased, made by
 * dev/icons.py (icons.h) */
static void icon_draw(const unsigned char *a, int w, int h, int x, int y, Color c)
{
    for (int r = 0; r < h; r++)
        for (int col = 0; col < w; col++)
            if (a[r * w + col])
                DrawPixel(x + col, y + r, (Color){ c.r, c.g, c.b, a[r * w + col] });
}

/* ---- small helpers --------------------------------------------------- */

static double now_s(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static bool read_line(const char *path, char *buf, size_t n)
{
    FILE *f = fopen(path, "r");

    if (!f)
        return false;
    bool ok = fgets(buf, (int)n, f) != NULL;
    fclose(f);
    if (ok)
        buf[strcspn(buf, "\n")] = '\0';
    return ok;
}

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "r");

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc(n + 1);
    if (b) {
        n = (long)fread(b, 1, n, f);
        b[n] = '\0';
    }
    fclose(f);
    return b;
}

/* the value of the first line "<spaces>key: value" in a YAML text, the
 * comment and the quotes removed. First match only: vfo_0 comes before
 * vfo_1 in settings.yaml. */
static bool yaml_first(const char *txt, const char *key, char *out, size_t n)
{
    size_t kl = strlen(key);
    const char *p = txt;

    while (p && *p) {
        const char *l = p;
        while (*l == ' ')
            l++;
        if (!strncmp(l, key, kl) && l[kl] == ':') {
            const char *v = l + kl + 1;
            while (*v == ' ')
                v++;
            size_t i = 0;
            while (v[i] && v[i] != '\n' && v[i] != '#' && i + 1 < n) {
                out[i] = v[i];
                i++;
            }
            while (i && out[i - 1] == ' ')
                i--;
            out[i] = '\0';
            if (out[0] == '"' || out[0] == '\'') {
                memmove(out, out + 1, strlen(out));
                size_t m = strlen(out);
                if (m && (out[m - 1] == '"' || out[m - 1] == '\''))
                    out[m - 1] = '\0';
            }
            return true;
        }
        p = strchr(p, '\n');
        if (p)
            p++;
    }
    return false;
}

/* IMAGE_VERSION of /etc/os-release (KEY=value), read once */
static const char *image_version(void)
{
    static char v[32];

    if (!v[0]) {
        char *t = read_file("/etc/os-release");
        char *p = t ? strstr(t, "IMAGE_VERSION=") : NULL;
        snprintf(v, sizeof(v), "--");
        if (p) {
            p += 14;
            if (*p == '"')
                p++;
            snprintf(v, sizeof(v), "%.*s", (int)strcspn(p, "\"\n"), p);
        }
        free(t);
    }
    return v;
}

static double yaml_num(const char *txt, const char *key, double def)
{
    char v[64];

    if (!txt || !yaml_first(txt, key, v, sizeof(v)))
        return def;
    char *e;
    double d = strtod(v, &e);
    return e == v ? def : d;
}

/* ---- settings and state ---------------------------------------------- */

/* the CAL tables of settings.yaml (../linht-cal/caltab.h), loaded with the
 * settings and again when CAL saves: the other programs read them themselves */
static struct cal_tables ctab;

static struct {
    char call[32];
    double freq_corr, i_dc, q_dc;
    double atten0, atten1, lna, pga, mix, dac;
    char rx_dc[640]; /* receive DC offset table MHZ:I:Q,... from CAL, "" none */
    char iq_rx[640], iq_tx[640]; /* IQ correction tables MHZ:RE:IM,... from CAL */
    double freq_corr_temp;       /* degrees C at the last CAL 3, NAN none */
    double rtc_xt, rtc_temp;     /* CAL 6: what RTC_XT gets, mHz (0: not measured), degrees C then */
    double cpu_ppm;              /* CAL 6: the processor's crystal, it keeps the time while the radio is on, NAN none */
    /* transmit power levels, W, one per mode (caltab.h): set in each mode's
     * window, FM and M17 0.1..5, TETRA and SSB 0.1..2 (2: their top) */
    float fm_w, m17_w, tetra_w, ssb_w;
    int tetra_sck; /* TETRA SET, TX cipher: DMO TX encrypted with this SCK, 0 clear */
    bool tx_cal_ok; /* rf: calibrated: true, the TX DC of CAL 1 */
    bool gnss_on;   /* gnss: enabled, the header's satellite icon only then */
    long m17_freq;
    int disp_timeout;
    char ring[RING_NAME]; /* the sound of a new message, "off" or a name of ring.h */
    bool rx_light;      /* a reception switches the light on, as a key does */
    int ssb_lo, ssb_hi; /* USB/LSB audio filter, Hz */
    /* FM: the fm block of settings.yaml */
    bool fm_wide, fm_pre, fm_de;
    int fm_sq, fm_shift, fm_mic; /* 0..9, Hz, dB */
    char fm_rxtone[8], fm_txtone[8];
    int nr[5], nr_saved[5]; /* noise reduction, NR_RX | NR_TX, by nr_group() */
    bool fargan;            /* settings.m17.fargan: the neural voice, "F" in the M17 title */
    bool tetra_fargan;      /* tetra.fargan: the same for TETRA (OpenACELP-neural) */
    /* settings.dapnet: the pages kept in MSG, the own RICs and the news
     * rubrics (1 to 95, RIC 1000 + rubric) */
    char dap_rics[64], dap_rubs[64];
} cfg;

/*
 * Noise reduction (../nr), a setting for each kind of mode: 1 the received
 * sound, 2 the microphone, 3 both. The digital modes have it for the
 * microphone only. Kept in settings: noise_reduction. The keys have a prefix:
 * yaml_block() takes the first "fm:" it finds.
 */
enum { NRG_FM, NRG_SSB, NRG_M17, NRG_TETRA, NRG_RADE, NRG_N };
static const char *const nr_key[NRG_N] = { "nr_fm", "nr_ssb", "nr_m17", "nr_tetra", "nr_rade" };
static const char *const nr_val[4] = { "off", "rx", "tx", "both" };

/* the lines below "name:" (at any depth) that are indented deeper, as a
 * copy, or NULL: keys that appear in several blocks, such as timeout */
static char *yaml_block(const char *txt, const char *name)
{
    size_t nl = strlen(name);

    for (const char *l = txt; l && *l; l = strchr(l, '\n'), l = l ? l + 1 : NULL) {
        const char *k = l;
        while (*k == ' ')
            k++;
        if (strncmp(k, name, nl) || k[nl] != ':')
            continue;
        size_t ind = (size_t)(k - l);
        const char *b = strchr(l, '\n'), *e;
        if (!b)
            return NULL;
        b++;
        for (e = b; *e;) {
            const char *c = e;
            while (*c == ' ')
                c++;
            if (*c != '\n' && *c != '#' && (size_t)(c - e) <= ind)
                break;
            const char *n = strchr(e, '\n');
            e = n ? n + 1 : e + strlen(e);
        }
        return strndup(b, (size_t)(e - b));
    }
    return NULL;
}

/* the USB/LSB audio filter: som_rx filters at 8 kHz after a 3.5 kHz channel */
#define SSB_LO_MIN 100
#define SSB_HI_MAX 3500
#define SSB_GAP 200
#define SSB_STEP 20
static int ssbf_sel = -1; /* on the RX screen: -1 tuning, 0 low edge, 1 high edge */

/* the receive AGC, while this program holds the SX1255 (FM, SSB, spectrum) */
static struct rx_agc agc;

/*
 * The time zone: a region of /usr/share/zoneinfo in settings: timezone_name
 * (the web page offers all of zone1970.tab, with summer time where the
 * region has it). Setup shows only the offset of the moment and steps
 * through all offsets there are (tz_list): a whole hour as Etc/GMT, without
 * summer time, a half or quarter hour as a region that has it. settings:
 * timezone keeps the offset in hours, for files without timezone_name.
 * Set again at start when they differ: a reflash leaves the image's
 * Universal while a restored settings.yaml keeps its zone, and the header
 * showed UTC (2026-12-08). The link is made here, as timedatectl makes it:
 * that one needs D-Bus, which starts after the menu. Also TZ for this
 * process.
 */
static const struct {
    int min; /* from UTC */
    const char *zone;
} tz_list[] = {
    { -720, "Etc/GMT+12" }, { -660, "Etc/GMT+11" }, { -600, "Etc/GMT+10" }, { -570, "Pacific/Marquesas" },
    { -540, "Etc/GMT+9" }, { -480, "Etc/GMT+8" }, { -420, "Etc/GMT+7" }, { -360, "Etc/GMT+6" },
    { -300, "Etc/GMT+5" }, { -240, "Etc/GMT+4" }, { -210, "America/St_Johns" }, { -180, "Etc/GMT+3" },
    { -120, "Etc/GMT+2" }, { -60, "Etc/GMT+1" }, { 0, "Etc/UTC" }, { 60, "Etc/GMT-1" },
    { 120, "Etc/GMT-2" }, { 180, "Etc/GMT-3" }, { 210, "Asia/Tehran" }, { 240, "Etc/GMT-4" },
    { 270, "Asia/Kabul" }, { 300, "Etc/GMT-5" }, { 330, "Asia/Kolkata" }, { 345, "Asia/Kathmandu" },
    { 360, "Etc/GMT-6" }, { 390, "Asia/Yangon" }, { 420, "Etc/GMT-7" }, { 480, "Etc/GMT-8" },
    { 525, "Australia/Eucla" }, { 540, "Etc/GMT-9" }, { 570, "Australia/Darwin" }, { 600, "Etc/GMT-10" },
    { 630, "Australia/Lord_Howe" }, { 660, "Etc/GMT-11" }, { 720, "Etc/GMT-12" }, { 765, "Pacific/Chatham" },
    { 780, "Etc/GMT-13" }, { 840, "Etc/GMT-14" },
};
#define TZ_N (int)(sizeof(tz_list) / sizeof(tz_list[0]))

static bool tz_exists(const char *zone)
{
    char p[128];

    if (!zone[0] || strstr(zone, "..") || zone[0] == '/')
        return false;
    snprintf(p, sizeof(p), "/usr/share/zoneinfo/%s", zone);
    return access(p, R_OK) == 0;
}

/* the offset of a zone at a time, in minutes */
static int tz_offset_at(const char *zone, time_t at)
{
    char old[64] = "";
    const char *o = getenv("TZ");
    const bool had = o != NULL;
    const time_t now = at;
    struct tm tm;

    if (had)
        snprintf(old, sizeof(old), "%s", o);
    setenv("TZ", zone, 1);
    tzset();
    localtime_r(&now, &tm);
    if (had)
        setenv("TZ", old, 1);
    else
        unsetenv("TZ");
    tzset();
    return (int)(tm.tm_gmtoff / 60);
}

static int tz_offset(const char *zone)
{
    return tz_offset_at(zone, time(NULL));
}

/* "UTC", "UTC+2", "UTC+5:30", "UTC-9:30" */
static void tz_text(char *b, size_t n, int min)
{
    const int a = abs(min);

    if (!min)
        snprintf(b, n, "UTC");
    else if (a % 60)
        snprintf(b, n, "UTC%c%d:%02d", min < 0 ? '-' : '+', a / 60, a % 60);
    else
        snprintf(b, n, "UTC%c%d", min < 0 ? '-' : '+', a / 60);
}

/* the zone of the settings text t: timezone_name, else the offset in hours
 * of timezone (older files), as in tz_list. With timezone_summer: false the
 * offset without summer time all year: Etc/GMT, where there is one for it. */
static void tz_of(const char *t, char *zone, size_t n)
{
    char v[64], sv[8];

    if (t && yaml_first(t, "timezone_name", v, sizeof(v)) && tz_exists(v)) {
        snprintf(zone, n, "%s", v);
        if (yaml_first(t, "timezone_summer", sv, sizeof(sv)) && !strcmp(sv, "false") && strncmp(v, "Etc/", 4)) {
            struct tm jan = { .tm_year = 126, .tm_mon = 0, .tm_mday = 1, .tm_hour = 12 };
            struct tm jul = { .tm_year = 126, .tm_mon = 6, .tm_mday = 1, .tm_hour = 12 };
            const int a = tz_offset_at(v, timegm(&jan)), b = tz_offset_at(v, timegm(&jul));
            const int std = a < b ? a : b; /* the southern half of the world too */
            if (std % 60 == 0) {
                if (std)
                    snprintf(zone, n, "Etc/GMT%+d", -std / 60); /* Etc/GMT-2 is UTC+2 */
                else
                    snprintf(zone, n, "Etc/UTC");
            }
        }
        return;
    }
    const int min = (int)lround(yaml_num(t, "timezone", 0) * 60);
    int best = 0;
    for (int i = 0; i < TZ_N; i++)
        if (abs(tz_list[i].min - min) < abs(tz_list[best].min - min))
            best = i;
    snprintf(zone, n, "%s", tz_list[best].zone);
}

static bool tz_apply(const char *zone)
{
    static const char tmp[] = "/etc/.localtime.linht";
    char cur[256], c[160];
    bool ok = true;
    ssize_t n;
    const char *zn;
    bool same;

    n = readlink("/etc/localtime", cur, sizeof(cur) - 1);
    cur[n > 0 ? n : 0] = '\0';
    zn = strstr(cur, "zoneinfo/");
    zn = zn ? zn + 9 : cur;
    same = !strcmp(zn, zone) || (!strcmp(zone, "Etc/UTC") && (!strcmp(zn, "UTC") || !strcmp(zn, "Universal") ||
                                                                !strcmp(zn, "Etc/Universal")));
    if (!same) {
        ok = tz_exists(zone);
        snprintf(c, sizeof(c), "../usr/share/zoneinfo/%s", zone);
        unlink(tmp);
        ok = ok && symlink(c, tmp) == 0 && rename(tmp, "/etc/localtime") == 0;
        if (!ok)
            fprintf(stderr, "linht-menu: could not set the time zone %s\n", zone);
    }
    setenv("TZ", zone, 1);
    tzset();
    return ok;
}

static void load_settings(void)
{
    char *t = read_file(SETTINGS_FILE);
    char *disp = t ? yaml_block(t, "display") : NULL;
    char *kbd = t ? yaml_block(t, "keyboard") : NULL;
    char v[16];

    snprintf(cfg.call, sizeof(cfg.call), "LinHT");
    if (t) {
        char v[32];
        /* the station's callsign, or the M17 source of older settings */
        if ((yaml_first(t, "callsign", v, sizeof(v)) && v[0]) ||
            (yaml_first(t, "src", v, sizeof(v)) && v[0]))
            snprintf(cfg.call, sizeof(cfg.call), "%s", v);
    }
    cfg.freq_corr = yaml_num(t, "freq_corr", 0);
    cfg.freq_corr_temp = yaml_num(t, "freq_corr_temp", NAN); /* null: NAN */
    cfg.rtc_xt = yaml_num(t, "rtc_xt", 0);
    cfg.rtc_temp = yaml_num(t, "rtc_temp", NAN);
    cfg.cpu_ppm = yaml_num(t, "cpu_ppm", NAN);
    cfg.i_dc = yaml_num(t, "i_dc", 0);
    cfg.q_dc = yaml_num(t, "q_dc", 0);
    cfg.atten0 = yaml_num(t, "atten_0", 0);
    cfg.atten1 = yaml_num(t, "atten_1", 0);
    cfg.lna = yaml_num(t, "lna_gain", 48);
    cfg.pga = yaml_num(t, "pga_gain", 24);
    cfg.mix = yaml_num(t, "mix_gain", -13.5);
    cfg.dac = yaml_num(t, "dac_gain", 0);
    if (!t || !yaml_first(t, "rx_dc", cfg.rx_dc, sizeof(cfg.rx_dc)))
        cfg.rx_dc[0] = '\0';
    {
        char cv[8];
        cfg.tx_cal_ok = t && yaml_first(t, "calibrated", cv, sizeof(cv)) && !strcmp(cv, "true");
    }
    if (!t || !yaml_first(t, "iq_rx", cfg.iq_rx, sizeof(cfg.iq_rx)))
        cfg.iq_rx[0] = '\0';
    if (!t || !yaml_first(t, "iq_tx", cfg.iq_tx, sizeof(cfg.iq_tx)))
        cfg.iq_tx[0] = '\0';
    cal_tables_load(&ctab, SETTINGS_FILE);
    {
        char zone[64];
        tz_of(t, zone, sizeof(zone));
        tz_apply(zone);
    }
    {
        char *gb = t ? yaml_block(t, "gnss") : NULL, gv[8];
        cfg.gnss_on = gb && yaml_first(gb, "enabled", gv, sizeof(gv)) && !strcmp(gv, "true");
        free(gb);
    }
    {
        char *mb = t ? yaml_block(t, "m17") : NULL;
        char *tb = t ? yaml_block(t, "tetra") : NULL;
        cfg.m17_w = (float)yaml_num(mb, "tx_power", 5);
        cfg.tetra_w = (float)yaml_num(tb, "tx_power", 2);
        cfg.tetra_sck = (int)yaml_num(tb, "tx_cipher", 0);
        {
            char fv[8];
            cfg.tetra_fargan = tb && yaml_first(tb, "fargan", fv, sizeof(fv)) && !strcmp(fv, "true");
        }
        if (cfg.tetra_sck < 0 || cfg.tetra_sck > 30)
            cfg.tetra_sck = 0;
        free(mb);
        free(tb);
    }
    {
        /* the gains above are the most sensitive step, AGC on by default */
        char *ag = t ? yaml_block(t, "rx_agc") : NULL, av[8];
        bool on = !(ag && yaml_first(ag, "enabled", av, sizeof(av)) && !strcmp(av, "false"));
        rx_agc_init(&agc, on, (int)cfg.lna, (int)cfg.pga, cfg.atten0, cfg.atten1);
        free(ag);
    }
    {
        char *sb = t ? yaml_block(t, "ssb") : NULL;
        cfg.ssb_lo = (int)yaml_num(sb, "low_cut", 300);
        cfg.ssb_w = (float)yaml_num(sb, "tx_power", 2);
        cfg.ssb_hi = (int)yaml_num(sb, "high_cut", 3000);
        if (cfg.ssb_hi > SSB_HI_MAX)
            cfg.ssb_hi = SSB_HI_MAX;
        if (cfg.ssb_lo < SSB_LO_MIN || cfg.ssb_lo > cfg.ssb_hi - SSB_GAP) {
            cfg.ssb_lo = 300;
            cfg.ssb_hi = 3000;
        }
        free(sb);
    }
    {
        char *fb = t ? yaml_block(t, "fm") : NULL, fv[16];
        cfg.fm_wide = yaml_num(fb, "bw", 12.5) > 20;
        cfg.fm_sq = (int)yaml_num(fb, "squelch", 3);
        cfg.fm_w = (float)yaml_num(fb, "tx_power", 5);
        if (cfg.fm_sq < 0 || cfg.fm_sq > 9)
            cfg.fm_sq = 3;
        cfg.fm_shift = (int)yaml_num(fb, "shift", 0);
        cfg.fm_mic = (int)yaml_num(fb, "mic_gain", 12);
        if (cfg.fm_mic < 0 || cfg.fm_mic > 24)
            cfg.fm_mic = 12;
        cfg.fm_pre = !(fb && yaml_first(fb, "pre_emphasis", fv, sizeof(fv)) && !strcmp(fv, "false"));
        cfg.fm_de = !(fb && yaml_first(fb, "de_emphasis", fv, sizeof(fv)) && !strcmp(fv, "false"));
        snprintf(cfg.fm_rxtone, sizeof(cfg.fm_rxtone), "off");
        snprintf(cfg.fm_txtone, sizeof(cfg.fm_txtone), "off");
        if (fb && yaml_first(fb, "rx_tone", fv, sizeof(fv)) && fv[0])
            snprintf(cfg.fm_rxtone, sizeof(cfg.fm_rxtone), "%.7s", fv);
        if (fb && yaml_first(fb, "tx_tone", fv, sizeof(fv)) && fv[0])
            snprintf(cfg.fm_txtone, sizeof(cfg.fm_txtone), "%.7s", fv);
        free(fb);
    }
    {
        char *nb = t ? yaml_block(t, "noise_reduction") : NULL, nv[8];
        for (int i = 0; i < NRG_N; i++) {
            cfg.nr[i] = 0;
            for (int k = 0; nb && yaml_first(nb, nr_key[i], nv, sizeof(nv)) && k < 4; k++)
                if (!strcmp(nv, nr_val[k]))
                    cfg.nr[i] = k;
            cfg.nr_saved[i] = cfg.nr[i];
        }
        free(nb);
    }
    {
        char *mb = t ? yaml_block(t, "m17") : NULL, mv[8];
        cfg.fargan = mb && yaml_first(mb, "fargan", mv, sizeof(mv)) && !strcmp(mv, "true");
        free(mb);
    }
    {
        char *db = t ? yaml_block(t, "dapnet") : NULL;
        cfg.dap_rics[0] = cfg.dap_rubs[0] = '\0';
        if (db && yaml_first(db, "rics", v, sizeof(v)))
            snprintf(cfg.dap_rics, sizeof(cfg.dap_rics), "%.63s", v);
        if (db && yaml_first(db, "rubrics", v, sizeof(v)))
            snprintf(cfg.dap_rubs, sizeof(cfg.dap_rubs), "%.63s", v);
        free(db);
    }
    cfg.m17_freq = (long)yaml_num(t, "rx_freq", 433475000);
    cfg.disp_timeout = (int)yaml_num(disp, "timeout", 15);
    {
        char *rb = t ? yaml_block(t, "sms") : NULL;
        snprintf(cfg.ring, sizeof(cfg.ring), "Morse SMS"); /* OE3ANC's recording */
        if (rb && yaml_first(rb, "ringtone", v, sizeof(v)) && v[0])
            snprintf(cfg.ring, sizeof(cfg.ring), "%.13s", v);
        free(rb);
    }
    cfg.rx_light = disp && yaml_first(disp, "on_rx", v, sizeof(v)) && !strcmp(v, "true");
    lcd_backlight_config((int)yaml_num(disp, "brightness", 255));
    /* the keypad backlight follows the display */
    kbd_backlight_config(!(kbd && yaml_first(kbd, "backlight", v, sizeof(v)) &&
                           !strcmp(v, "false")),
                         (int)yaml_num(kbd, "brightness", 255));
    free(kbd);
    free(disp);
    free(t);
}

/* in the order of the RADIO list, kept in menu-state by key[] */
enum mode { M_FM, M_AM, M_USB, M_LSB, M_M17, M_DMO, M_TETRA, M_RADE, M_DAPNET, M_RS41, M_FT8, M_APRS, M_DMR, M_YSF, M_DSTAR, M_NXDN, M_DPMR, M_COUNT };
#define M_REMOTE M_COUNT /* linht-cari, not a RADIO mode */

static const struct {
    const char *name, *tile, *hint, *key; /* tile: fits a main menu cell */
    long step;
} modes[M_COUNT] = {
    [M_FM] = { "FM", "FM", "receive", "fm", 12500 },
    [M_AM] = { "AM", "AM", "receive", "am", 12500 },
    [M_USB] = { "USB", "USB", "SSB receive", "usb", 500 },
    [M_LSB] = { "LSB", "LSB", "SSB receive", "lsb", 500 },
    [M_RADE] = { "RADE2", "RADE2", "FreeDV voice", "rade", 500 },
    [M_DAPNET] = { "DAPNET", "DAPNET", "pager receive", "dapnet", 12500 },
    [M_RS41] = { "RS41", "RS41", "weather balloons", "rs41", 10000 },
    [M_FT8] = { "FT8/FT4/WSPR", "FT8", "receive, * submode", "ft8", 1000 },
    [M_APRS] = { "APRS", "APRS", "packet receive", "aprs", 12500 },
    [M_DMR] = { "DMR", "DMR", "signalling, no voice", "dmr", 12500 },
    [M_YSF] = { "YSF", "YSF", "signalling, no voice", "ysf", 12500 },
    [M_DSTAR] = { "D-STAR", "D-STAR", "signalling, no voice", "dstar", 6250 },
    [M_NXDN] = { "NXDN", "NXDN", "signalling, no voice", "nxdn", 6250 },
    [M_DPMR] = { "dPMR", "dPMR", "signalling, no voice", "dpmr", 6250 },
    [M_M17] = { "M17", "M17", "voice and SMS", "m17", 12500 },
    [M_DMO] = { "TETRA DMO", "T/DMO", "TETRA voice, direct", "dmo", 12500 },
    [M_TETRA] = { "TETRA TMO", "T/TMO", "TETRA voice, base station", "tetra", 12500 },
};

static struct {
    int mode;
    long freq[M_COUNT];
    long f_spec; /* centre of the spectrum screen */
} st = { M_M17,
         { [M_FM] = 433500000, [M_AM] = 433500000, [M_USB] = 432200000, [M_LSB] = 432200000,
           [M_M17] = 433475000, [M_DMO] = 433625000, [M_TETRA] = 433625000,
           [M_RADE] = 432200000, [M_DAPNET] = 439987500, [M_RS41] = 403000000, [M_FT8] = 432174000,
           [M_APRS] = 437825000, [M_DMR] = 433450000, [M_YSF] = 433450000, [M_DSTAR] = 433450000,
           [M_NXDN] = 433450000, [M_DPMR] = 433450000 },
         433475000 };

/* close a file written to replace another, its data on the flash first: a
 * rename alone can leave the old content (or none) after a sudden power off */
static int close_synced(FILE *f)
{
    int r = fflush(f) == 0 && fsync(fileno(f)) == 0 ? 0 : -1;

    return fclose(f) == 0 && r == 0 ? 0 : -1;
}

/* APRS: the last stations heard (newest last), the counts */
#define APRS_LINES 4
static struct {
    char line[APRS_LINES][100];
    int n;
    unsigned heard, kept;
    double t; /* the last packet */
} aprs_st;

/* DMR: the last two calls heard (newest last), each with what is known of
 * its caller */
#define DMR_CALLS 2
static struct {
    struct {
        int slot, cc;
        bool group, emergency, encrypted, on;
        unsigned src, dst;
        char who[40];   /* callsign and name from Contacts or RadioID, else the alias, else the ID */
        char alias[32];
        bool known;     /* who came from Contacts or RadioID */
    } c[DMR_CALLS];
    int n;
    unsigned calls;
} dmr_st;

/* YSF, D-STAR, NXDN, dPMR: the last two calls, two rows each */
static struct {
    struct {
        bool on, emergency;
        char key[24];   /* what its END names */
        char a[40], b[40];
    } c[2];
    int n;
} dv_st;

/* MSG, New message: the mode a text goes out with. DAPNET is not there yet */
static const int via_mode[] = { M_M17, M_DMO, M_TETRA, -1 };
static const char *const via_name[] = { "M17", "TETRA DMO", "TETRA TMO", "DAPNET" };
#define VIA_N 4
static int msg_via, via_sel;

/* FT8: the last decodes of linht-ft8 (newest last), the submode and the
 * dial frequency of each: st.freq[M_FT8] is the one of the submode in use,
 * freq[] keeps all three (f_ft8, f_ft4, f_wspr in the state file) */
#define FT8_LINES 4
static struct {
    char line[FT8_LINES][40]; /* "HHMM SNR TEXT" */
    int n;
    unsigned total;
    int sub; /* 0 FT8, 1 FT4, 2 WSPR: * steps through them */
    long freq[3];
} f8 = { .freq = { 432174000, 432174000, 432300000 } };
static const char *const f8_sub[3] = { "FT8", "FT4", "WSPR" };
static const char *const f8_arg[3] = { "ft8", "ft4", "wspr" };

#define CHANNELS_DB "/var/lib/linht/channels.db"
#define MEM_MAX 5000 /* as many as the web UI takes (linht-web: channels maxCount) */
#define MEM_HOLD_S 1.0 /* ENT held this long: VFO <-> MEM */

struct mem_ch {
    long id;
    char name[24], grp[24];
    int mode;
    long rx, tx;            /* Hz, tx -1: the same as rx, 0: receive only */
    int bw;                 /* FM: 125 or 250 (kHz x 10), 0: the VFO's */
    int sq;                 /* FM squelch 0..9, -1: the VFO's */
    char rxtone[8], txtone[8]; /* FM, "" the VFO's */
    float power;            /* W, 0: the VFO's */
    char dst[10], meta[8];  /* M17 */
    int can;                /* M17, -1: the VFO's */
    long mcc, mnc, cc, ts, gssi; /* TETRA, -1: the VFO's */
    int lo, hi;             /* SSB, AM: the audio band, 0: the VFO's */
    int sub;                /* FT8: 0 FT8, 1 FT4, 2 WSPR */
    int nr;                 /* noise reduction 0..3 (off, rx, tx, both), -1: the VFO's */
    int fargan;             /* M17, TETRA: 0 off, 1 on, -1: the VFO's */
};

static struct {
    bool on;
    int n, idx;
    struct mem_ch *c;       /* n of them, cap allocated */
    int cap;
    int vfo_mode, vfo_sub;  /* the VFO before MEM: given back when it ends */
    long vfo_freq[M_COUNT];
    long last_id;           /* the channel last used: MEM starts there */
} mem;

static void load_state(void)
{
    char *t = read_file(STATE_FILE);

    if (!t)
        return;
    /* the mode by its key, or a number from before AM was added */
    char m[16];
    if (yaml_first(t, "mode", m, sizeof(m))) {
        static const int old[] = { M_M17, M_FM, M_USB, M_LSB, M_TETRA, M_DMO };
        if (m[0] >= '0' && m[0] <= '5' && !m[1])
            st.mode = old[m[0] - '0'];
        for (int i = 0; i < M_COUNT; i++)
            if (!strcmp(m, modes[i].key))
                st.mode = i;
    }
    for (int i = 0; i < M_COUNT; i++) {
        char k[16];
        snprintf(k, sizeof(k), "f_%s", modes[i].key);
        long f = (long)yaml_num(t, k, st.freq[i]);
        if (f >= F_MIN && f <= F_MAX)
            st.freq[i] = f;
    }
    /* M17: vfo_0 of settings.yaml */
    if (cfg.m17_freq >= F_MIN && cfg.m17_freq <= F_MAX)
        st.freq[M_M17] = cfg.m17_freq;
    /* FT8, FT4, WSPR: f_ft8 is FT8's own, the others beside it */
    f8.freq[0] = st.freq[M_FT8];
    for (int i = 1; i < 3; i++) {
        char k[16];
        snprintf(k, sizeof(k), "f_%s", f8_arg[i]);
        long f = (long)yaml_num(t, k, f8.freq[i]);
        if (f >= F_MIN && f <= F_MAX)
            f8.freq[i] = f;
    }
    int sub = (int)yaml_num(t, "ft8_sub", 0);
    f8.sub = sub >= 0 && sub < 3 ? sub : 0;
    st.freq[M_FT8] = f8.freq[f8.sub];
    if (yaml_first(t, "msg_via", m, sizeof(m)))
        for (int i = 0; i < VIA_N; i++)
            if (via_mode[i] >= 0 && !strcmp(m, modes[via_mode[i]].key))
                msg_via = i;
    mem.last_id = (long)yaml_num(t, "mem_last", 0);
    long fs = (long)yaml_num(t, "f_spec", st.f_spec);
    if (fs >= F_MIN && fs <= F_MAX)
        st.f_spec = fs;
    free(t);
}

static void save_state(void)
{
    FILE *f = fopen(STATE_FILE ".tmp", "w");

    if (!f)
        return;
    /* MEM: the VFO's mode and frequencies, not the channel's */
    const long *fr = mem.on ? mem.vfo_freq : st.freq;
    fprintf(f, "mode: %s\n", modes[mem.on ? mem.vfo_mode : st.mode].key);
    if (!mem.on)
        f8.freq[f8.sub] = st.freq[M_FT8];
    for (int i = 0; i < M_COUNT; i++)
        fprintf(f, "f_%s: %ld\n", modes[i].key, i == M_FT8 ? f8.freq[0] : fr[i]);
    fprintf(f, "mem_last: %ld\n", mem.last_id);
    fprintf(f, "f_ft4: %ld\nf_wspr: %ld\nft8_sub: %d\n", f8.freq[1], f8.freq[2], f8.sub);
    fprintf(f, "f_spec: %ld\n", st.f_spec);
    fprintf(f, "msg_via: %s\n", modes[via_mode[msg_via]].key);
    if (close_synced(f) == 0)
        rename(STATE_FILE ".tmp", STATE_FILE);
}

/* ---- live data: D-Bus and sysfs, refreshed once a second ------------- */

static sd_bus *bus;

/* one property of any basic type, as a number or a string */
static bool prop(const char *svc, const char *path, const char *iface,
                 const char *name, double *num, char *str, size_t n)
{
    sd_bus_error e = SD_BUS_ERROR_NULL;
    sd_bus_message *m = NULL;
    const char *sig;
    char t;
    bool ok = false;

    if (!bus)
        return false;
    if (sd_bus_call_method(bus, svc, path, "org.freedesktop.DBus.Properties",
                           "Get", &e, &m, "ss", iface, name) < 0)
        goto out;
    if (sd_bus_message_peek_type(m, &t, &sig) < 0 || t != 'v')
        goto out;
    if (sd_bus_message_enter_container(m, 'v', sig) < 0)
        goto out;
    switch (sig[0]) {
    case 'd': { double v; ok = sd_bus_message_read_basic(m, 'd', &v) >= 0; if (num) *num = v; break; }
    case 'x': { int64_t v; ok = sd_bus_message_read_basic(m, 'x', &v) >= 0; if (num) *num = (double)v; break; }
    case 't': { uint64_t v; ok = sd_bus_message_read_basic(m, 't', &v) >= 0; if (num) *num = (double)v; break; }
    case 'i': { int32_t v; ok = sd_bus_message_read_basic(m, 'i', &v) >= 0; if (num) *num = v; break; }
    case 'u': { uint32_t v; ok = sd_bus_message_read_basic(m, 'u', &v) >= 0; if (num) *num = v; break; }
    case 'n': { int16_t v; ok = sd_bus_message_read_basic(m, 'n', &v) >= 0; if (num) *num = v; break; }
    case 'q': { uint16_t v; ok = sd_bus_message_read_basic(m, 'q', &v) >= 0; if (num) *num = v; break; }
    case 'y': { uint8_t v; ok = sd_bus_message_read_basic(m, 'y', &v) >= 0; if (num) *num = v; break; }
    case 'b': { int v; ok = sd_bus_message_read_basic(m, 'b', &v) >= 0; if (num) *num = v; break; }
    case 's': {
        const char *v;
        ok = sd_bus_message_read_basic(m, 's', &v) >= 0;
        if (ok && str)
            snprintf(str, n, "%s", v);
        break;
    }
    default:
        break;
    }
out:
    sd_bus_error_free(&e);
    sd_bus_message_unref(m);
    return ok;
}

static double menu_start; /* when the menu was started, now_s() */

#define CHG "org.m17project.linht.Charger1", "/org/m17project/linht/Charger1", "org.m17project.linht.Charger1"
#define GNS "org.m17project.linht.Gnss1", "/org/m17project/linht/Gnss1", "org.m17project.linht.Gnss1"

static struct {
    bool ok, usb;
    double soc, bv, bi, bp, uv, ui, up, runtime, ttf;
    char state[24];
    bool early; /* soc is the first level of linht-chargerd, from its file */
} chg;

/* At boot the first picture comes before D-Bus answers: until then the level
 * that linht-chargerd measured at its start. True when it is new. */
static bool early_level(void)
{
    char t[32];
    double v;

    if (chg.early || (chg.ok && !isnan(chg.soc)) ||
        !read_line("/run/linht-chargerd/battery", t, sizeof(t)) || sscanf(t, "%lf", &v) != 1)
        return false;
    chg.soc = v;
    chg.early = true;
    return true;
}

static struct {
    bool ok;
    double used, inview;
    char fix[16], ant[16], power[16];
    /* the GNSS screen only, read while it is open */
    bool detail;
    double lat, lon, alt, speed, course, hdop, cno;
    char utc[32];
} gns;

static struct {
    char lpm[64];
    double cpu_temp;
} sysd;

/* the messages: unread ones, -1 without a database */
#define MSG_DB "/var/lib/linht/messages.db"
static int msg_unread = -1;

static void refresh_msg(void)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *q = NULL;

    msg_unread = -1;
    if (sqlite3_open_v2(MSG_DB, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT count(*) FROM messages WHERE read = 0", -1, &q, NULL) == SQLITE_OK &&
        sqlite3_step(q) == SQLITE_ROW)
        msg_unread = sqlite3_column_int(q, 0);
    sqlite3_finalize(q);
    sqlite3_close(db);
}

/* RS41: the last frame of linht-sonde, and from where the sonde is seen */
static struct {
    bool have, pos, enc;
    char serial[9];
    unsigned frame, frames, bad;
    double lat, lon, alt, max_alt, t; /* t: when it came, now_s() */
    float vn, ve, vu, batt, offset;
    int sats;
    bool from;                        /* the distance below is known */
    double km, az, el;
} sd;
static bool sonde_pos; /* the GNSS position is wanted (RS41 or APRS runs) */


static void refresh_live(void)
{
    static int every;

    if (every++ % 10 == 0)
        refresh_msg();
    double v;

    if (!bus && sd_bus_open_system(&bus) < 0)
        bus = NULL;

    const double before = chg.soc;
    chg.ok = prop(CHG, "StateOfChargePercent", &chg.soc, NULL, 0);
    if (chg.ok && !isnan(chg.soc))
        chg.early = false;
    else if (chg.early)
        chg.soc = now_s() - menu_start < 10 ? before : NAN; /* the service is gone */
    if (chg.ok) {
        prop(CHG, "BatteryVoltage", &chg.bv, NULL, 0);
        prop(CHG, "BatteryCurrent", &chg.bi, NULL, 0);
        prop(CHG, "BatteryPower", &chg.bp, NULL, 0);
        prop(CHG, "UsbVoltage", &chg.uv, NULL, 0);
        prop(CHG, "UsbCurrent", &chg.ui, NULL, 0);
        prop(CHG, "UsbPower", &chg.up, NULL, 0);
        prop(CHG, "RunTimeRemainingSec", &chg.runtime, NULL, 0);
        prop(CHG, "TimeToFullSec", &chg.ttf, NULL, 0);
        if (prop(CHG, "UsbPresent", &v, NULL, 0))
            chg.usb = v != 0;
        if (!prop(CHG, "State", NULL, chg.state, sizeof(chg.state)))
            snprintf(chg.state, sizeof(chg.state), "?");
    }

    gns.ok = prop(GNS, "Fix", NULL, gns.fix, sizeof(gns.fix));
    if (gns.ok) {
        prop(GNS, "SatellitesUsed", &gns.used, NULL, 0);
        prop(GNS, "SatellitesInView", &gns.inview, NULL, 0);
        prop(GNS, "AntennaStatus", NULL, gns.ant, sizeof(gns.ant));
        prop(GNS, "PowerState", NULL, gns.power, sizeof(gns.power));
        if (gns.detail || sonde_pos) {
            double *d[] = { &gns.lat, &gns.lon, &gns.alt, &gns.speed, &gns.course, &gns.hdop, &gns.cno };
            const char *n[] = { "Latitude", "Longitude", "Altitude", "Speed", "Course", "Hdop", "CnoBest" };
            for (int i = 0; i < 7; i++)
                if (!prop(GNS, n[i], d[i], NULL, 0))
                    *d[i] = NAN;
            if (!prop(GNS, "UtcTime", NULL, gns.utc, sizeof(gns.utc)))
                gns.utc[0] = '\0';
        }
    }

    if (!read_line(LPM_MODE, sysd.lpm, sizeof(sysd.lpm)))
        sysd.lpm[0] = '\0';
    char t[32];
    sysd.cpu_temp = read_line(CPU_TEMP, t, sizeof(t)) ? atof(t) / 1000.0 : NAN;
}

static bool gnss_fix(void)
{
    return gns.ok && strcmp(gns.fix, "none") && gns.fix[0];
}

/* "OD", "ND", "LD" or "LD/625" from the imx93-lpm mode text */
static const char *lpm_short(void)
{
    if (strstr(sysd.lpm, "OD mode"))
        return "OD";
    if (strstr(sysd.lpm, "ND mode"))
        return "ND";
    if (strstr(sysd.lpm, "LD mode"))
        return strstr(sysd.lpm, "625") ? "LD/625" : "LD";
    return "--";
}


static Color batt_col(double soc)
{
    return soc < 15 ? C_BAD : soc < 35 ? C_WARN : C_OK;
}

/* ---- keypad: keypad.c (linux/input.h clashes with raylib.h) ---- */

/* ---- the receiver: SX1255 and the flowgraph -------------------------- */

/* At boot the menu is on the screen about 4 s before the sound cards of the
 * SX1255 and of the speaker are there. */
static bool sound_ready(void)
{
    return access("/proc/asound/SX1255", F_OK) == 0 && access("/proc/asound/AUDIO", F_OK) == 0;
}

/* in a child, before its program starts: wait for them, 10 s at most */
static void sound_wait(void)
{
    signal(SIGTERM, SIG_DFL); /* the menu's handler would not end it */
    signal(SIGINT, SIG_DFL);
    for (int i = 0; i < 200 && !sound_ready(); i++)
        usleep(50000);
}

static bool rf_open;
static pid_t rx_pid;
static int rx_in = -1; /* stdin of som_rx_ctl: "lo HZ", "hi HZ" */
static int rx_status = -1;  /* exit status once it ended, -1 while running */

/* the spectrum's CAL corrections at f, with the PGA gain the AGC set */
static long cal_f;
static void spec_cal_at(long f)
{
    cal_f = f;
    spec_cal(cal_tab_at(&ctab.rxdc, (double)f),
             cal_rx_iq(&ctab, (double)f, rx_agc_pga(&agc, (int)cfg.pga)));
}

static void sx_tune(long f)
{
    uint32_t hz = (uint32_t)llround(f * (1.0 + cfg.freq_corr * 1e-6));

    sx1255_set_rx_freq(hz);
    sx1255_set_tx_freq(hz);
    spec_cal_at(f);
}

/* the receiver from a reset: a rate change alone leaves the decimation
 * filters of the SX1255 half set up (the spectrum showed it at 125 kHz) */
static void rf_rx_config(long f, sx1255_rate_t rate)
{
    sx1255_reset();
    sx1255_set_rate(rate);
    sx_tune(f);
    sx1255_set_lna_gain((uint8_t)cfg.lna);
    sx1255_set_pga_gain((uint8_t)cfg.pga);
    /* receive only: TX chain, PA driver and the board PA stay off */
    sx1255_enable_tx_pa(false);
    sx1255_enable_tx(false);
    sx1255_enable_rx(true);
}

static int rf_rx_open(long f)
{
    system("systemctl stop linht-zmq-proxy.service");
    if (sx1255_init(SPI_DEV, GPIO_CHIP, SX_RST_PIN) != 0)
        return -1;
    rf_rx_config(f, SX1255_RATE_500K);
    linht_ctrl_pa_enable_set(false);
    linht_ctrl_tx_rx_switch_set(false);
    if (linht_ctrl_atten_init() == 0) {
        linht_ctrl_atten_set(1, cfg.atten0);
        linht_ctrl_atten_set(2, cfg.atten1);
    }
    rf_open = true;
    rx_agc_reapply(&agc);
    return 0;
}

static void rf_close(void)
{
    if (!rf_open)
        return;
    sx1255_enable_rx(false);
    sx1255_cleanup();
    linht_ctrl_atten_cleanup();
    linht_ctrl_pa_enable_set(false);
    linht_ctrl_tx_rx_switch_set(false);
    rf_open = false;
    system("systemctl start linht-zmq-proxy.service");
}

static void rx_spawn(int mode)
{
    char dc[48], m[4], lo[8], hi[8];
    const char *argv[16];
    int a = 0, in[2] = { -1, -1 };

    snprintf(dc, sizeof(dc), "%.4f%+.4fj", cfg.i_dc, cfg.q_dc);
    snprintf(m, sizeof(m), "%d", mode == M_USB ? 1 : mode == M_LSB ? 2 : 0);

    switch (mode) {
    case M_FM:
        argv[a++] = "python3";
        argv[a++] = GRC_DIR "som_fm_ctcss.py";
        argv[a++] = "-d";
        argv[a++] = dc;
        break;
    case M_AM: /* som_rx: 0 AM, 1 USB, 2 LSB */
    case M_USB:
    case M_LSB:
        /* AM: a fixed speech filter, SSB: the one of settings.yaml */
        snprintf(lo, sizeof(lo), "%d", mode == M_AM ? 300 : cfg.ssb_lo);
        snprintf(hi, sizeof(hi), "%d", mode == M_AM ? 3300 : cfg.ssb_hi);
        argv[a++] = "python3";
        argv[a++] = GRC_DIR "som_rx_ctl.py";
        argv[a++] = "-m";
        argv[a++] = m;
        argv[a++] = "-l";
        argv[a++] = lo;
        argv[a++] = "-u";
        argv[a++] = hi;
        if (pipe2(in, O_CLOEXEC) != 0)
            in[0] = in[1] = -1;
        break;
    default:
        return;
    }
    argv[a] = NULL;

    mkdir(RUN_DIR, 0755);
    rx_status = -1;
    rx_pid = fork();
    if (rx_pid < 0) {
        rx_pid = 0;
        rx_status = 255;
        if (in[0] >= 0) {
            close(in[0]);
            close(in[1]);
        }
        return;
    }
    if (rx_pid == 0) {
        setpgid(0, 0);
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (in[0] >= 0)
            dup2(in[0], STDIN_FILENO);
        int fd = open(RUN_DIR "/rx.log", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
        }
        sound_wait();
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    setpgid(rx_pid, rx_pid);
    if (in[0] >= 0) {
        close(in[0]);
        rx_in = in[1];
    }
}

/* the SSB filter of the running receiver, at once */
static void tetra_cmd(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int yaml_set_sub(const char *block, const char *key, const char *value, const char *comment);

static void rx_filter(int lo, int hi)
{
    if (rx_in >= 0 && rx_pid > 0) /* som_rx of SATS */
        dprintf(rx_in, "lo %d\nhi %d\n", lo, hi);
    else
        tetra_cmd("lo %d\nhi %d\n", lo, hi); /* linht-analog */
}

static void rx_poll(void)
{
    int s;

    if (rx_pid > 0 && waitpid(rx_pid, &s, WNOHANG) == rx_pid) {
        rx_status = WIFEXITED(s) ? WEXITSTATUS(s) : 128 + WTERMSIG(s);
        rx_pid = 0;
    }
}

static void rx_stop(void)
{
    if (rx_in >= 0) {
        close(rx_in);
        rx_in = -1;
    }
    if (rx_pid > 0) {
        kill(-rx_pid, SIGTERM);
        for (int i = 0; i < 30; i++) {
            if (waitpid(rx_pid, NULL, WNOHANG) == rx_pid) {
                rx_pid = 0;
                break;
            }
            usleep(100 * 1000);
        }
        if (rx_pid > 0) {
            kill(-rx_pid, SIGKILL);
            waitpid(rx_pid, NULL, 0);
            rx_pid = 0;
        }
    }
    rf_close();
}

/* ---- TETRA: linht-tetra, controlled over pipes ----------------------- */

static struct {
    pid_t pid;
    int in, out;       /* its stdin and stdout */
    char buf[600];
    size_t len;
    double seen;       /* last line from it */
    bool tx, locked;
    bool heavy;         /* needs the full speed of the chip (lpm_update) */
    bool voice;         /* TETRA: good speech frames arrive */
    long tx_hz;         /* linht-analog: where it transmits ("TX on HZ"), RX + shift in FM */
    int pages, kept;    /* DAPNET: pages decoded, kept in MSG */
    long page_ric;      /* the last one heard */
    int page_func, page_baud;
    float level, offset; /* TETRA, RADE: the received carrier against the LO, Hz */
    float snr;           /* RADE, dB in 3 kHz */
    int mode;            /* the mode it was started for */
    char info[4][64];  /* cell or channel, call, talker, text or error: 26 characters, UTF-8 */
    long rx_hz;        /* TETRA TMO: where it listens when not on st.freq, 0 there */
    char rx_why[10];   /* call (followed), main, lost or stronger (another cell), cell */
    int info_msg;      /* info[3] is this received message (its id), ENT opens it */
    long issi, gssi;   /* own identity and the default group */
    char sending[SMS_MAX + 1]; /* text message on its way */
    long sending_dst;
    /* M17 */
    bool call;               /* a call is being received */
    double call_t;           /* its start, or the end of the last one */
    char heard[10], to[10];  /* the last call */
    int heard_can;
    unsigned type;           /* TYPE of its Link Setup Data */
    int dec;                 /* encrypted: 1 decrypted, -1 no fitting key, 0 clear */
    char meta[8];            /* kind of its META (linht-m17 "META ..."), empty: none yet */
    char mtext[64];          /* text: the text, raw: the bytes */
    char cf1[10], cf2[10];   /* ecd: who talks, and the reflector if there is one */
    struct {
        float lat, lon, alt, speed;
        int flags, course, station;
    } pos;
    int frames;              /* at its end */
    /* its signature (linht-m17 "SIG ..."), sig empty: unsigned */
    char sig[12], sig_by[10], sig_chk[10];
    bool sig_warn;           /* the signer is not the originator */
    char sending_to[10];     /* M17 SMS on its way, its destination */
    bool has_lev;  /* level is the channel (LEV, 10 a second), not STAT's */
} tt = { .in = -1, .out = -1 };

static void say(const char *s);
static const char *mset_enc(void); /* M17 SET, Encryption: the key name, "" off */
/* something changed: the next frame is drawn at once (else once a second) */
static bool need_draw = true;

/* LOG: every line of a mode program goes to it (log.c) */
static struct logger lgr;

/* text messages go to the database, protocol TETRA or M17 */
/* the id of the new row, 0 if it was not stored */
static int msg_store(const char *proto, const char *src, const char *dst, const char *text,
                     bool read)
{
    int id = 0;
    sqlite3 *db = NULL;
    sqlite3_stmt *q = NULL;

    /* the table is made here: nothing in the image makes it (the columns of
     * tests/m17-packet-sqlite, which made it before) */
    if (sqlite3_open(MSG_DB, &db) == SQLITE_OK &&
        sqlite3_exec(db, "CREATE TABLE IF NOT EXISTS messages (id INTEGER PRIMARY KEY, "
                     "timestamp INTEGER, protocol TEXT, source TEXT, destination TEXT, "
                     "meta BLOB, message TEXT, read INTEGER)", NULL, NULL, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "INSERT INTO messages (timestamp, protocol, source, destination, "
                           "meta, message, read) VALUES (?, ?, ?, ?, NULL, ?, ?)",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, (sqlite3_int64)time(NULL));
        sqlite3_bind_text(q, 2, proto, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 3, src, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 4, dst, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 5, text, -1, SQLITE_STATIC);
        sqlite3_bind_int(q, 6, read);
        if (sqlite3_step(q) == SQLITE_DONE)
            id = (int)sqlite3_last_insert_rowid(db);
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
    if (id && !read)
        msg_unread = msg_unread > 0 ? msg_unread + 1 : 1; /* the envelope at once */
    return id;
}

/* a message came in (M17 SMS, TETRA SDS): the main loop lights the display
 * as a key would, whatever the display timeout */
static bool msg_wake;

static int tetra_store(long src, long dst, const char *text, bool read)
{
    char a[16], b[16];

    snprintf(a, sizeof(a), "%ld", src);
    snprintf(b, sizeof(b), "%ld", dst);
    return msg_store("TETRA", a, b, text, read);
}

static bool is_tetra(int m)
{
    return m == M_TETRA || m == M_DMO;
}

static bool is_ssb(int m)
{
    return m == M_USB || m == M_LSB;
}

/* the power levels of SSB */
static bool is_linear(int m)
{
    return is_ssb(m) || m == M_RADE;
}

/* YSF, D-STAR, NXDN, dPMR: signalling (linht-ysf, ...), one screen for all */
static bool is_dv(int m)
{
    return m == M_YSF || m == M_DSTAR || m == M_NXDN || m == M_DPMR;
}

/* a mode run by its own program over pipes: TETRA and M17 */
static bool is_analog(int m)
{
    return m == M_FM || m == M_AM || m == M_USB || m == M_LSB || m == M_RADE || m == M_DAPNET || m == M_APRS || m == M_DMR || is_dv(m);
}

/* every mode of the RADIO list runs as a program of its own now */
static bool is_child(int m)
{
    return is_tetra(m) || m == M_M17 || is_analog(m) || m == M_RS41 || m == M_FT8;
}

static void tetra_cmd(const char *fmt, ...)
{
    char b[256];
    va_list ap;
    int n;

    if (tt.in < 0)
        return;
    va_start(ap, fmt);
    n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (write(tt.in, b, (size_t)n) != n)
        tt.seen = 0; /* it is gone, or does not read: ended in tetra_poll */
}

/*
 * The transmit power level of a mode (its window: FM SET, M17 SET, TETRA
 * SET, SSB with *), a point of caltab.h. TETRA and SSB stop at 2, their
 * top: TETRA 1.2 W average, SSB 2.5 W PEP (labelled so).
 */
static float *txp_of(int m)
{
    return m == M_M17 ? &cfg.m17_w : is_tetra(m) ? &cfg.tetra_w : is_linear(m) ? &cfg.ssb_w : &cfg.fm_w;
}

static int txp_index(int m)
{
    int i = 0, top = is_tetra(m) || is_linear(m) ? CAL_TXLEV_N - 2 : CAL_TXLEV_N - 1;
    float w = *txp_of(m);

    for (int j = 0; j <= top; j++)
        if (fabsf(cal_txlev_w[j] - w) < fabsf(cal_txlev_w[i] - w))
            i = j;
    return i;
}

static void txp_label(int m, char *b, size_t n)
{
    static const float pep[] = { 0.2f, 0.4f, 1.0f, 2.0f, 2.5f }; /* SSB, measured */
    int i = txp_index(m);

    if (is_linear(m))
        snprintf(b, n, "%g W PEP", (double)pep[i]);
    else if (is_tetra(m))
        snprintf(b, n, "%g W", (double)(cal_txlev_w[i] > CAL_TXLEV_LIN_MAX_W ? CAL_TXLEV_LIN_MAX_W
                                                                                : cal_txlev_w[i]));
    else
        snprintf(b, n, "%g W", (double)cal_txlev_w[i]);
}

/* one step up or down, to the running program at once (from its next PTT) */
static void txp_step(int m, int d)
{
    int i = txp_index(m) + d, top = is_tetra(m) || is_linear(m) ? CAL_TXLEV_N - 2 : CAL_TXLEV_N - 1;

    i = i < 0 ? 0 : i > top ? top : i;
    *txp_of(m) = cal_txlev_w[i];
    if (tt.pid > 0 && m == st.mode)
        tetra_cmd("power %g\n", (double)cal_txlev_w[i]);
}

static int nr_group(int m)
{
    return m == M_FM ? NRG_FM : m == M_M17 ? NRG_M17 : is_tetra(m) ? NRG_TETRA : m == M_RADE ? NRG_RADE : NRG_SSB;
}

static const char *nr_name(int m)
{
    static const char *const both[4] = { "off", "RX", "TX", "RX+TX" };
    const int g = nr_group(m);

    return g == NRG_FM || g == NRG_SSB ? both[cfg.nr[g]] : cfg.nr[g] ? "on" : "off";
}

/* the next value, heard at once (TX: from the next PTT on) */
static void nr_step(int m, int d)
{
    const int g = nr_group(m);

    cfg.nr[g] = g == NRG_FM || g == NRG_SSB ? (cfg.nr[g] + d + 4) % 4 : cfg.nr[g] ? 0 : 2;
    if (tt.pid > 0 && m == st.mode)
        tetra_cmd("nr %d\n", cfg.nr[g]);
}

/* what has changed to settings.yaml, -1: saving failed, 1: saved */
static int nr_save(void)
{
    int r = 0;

    for (int i = 0; i < NRG_N; i++) {
        if (cfg.nr[i] == cfg.nr_saved[i])
            continue;
        if (yaml_set_sub("noise_reduction", nr_key[i], nr_val[cfg.nr[i]],
                         i == NRG_FM ? "#off, rx (what is received), tx (microphone), both" :
                         i == NRG_SSB ? "#AM, USB, LSB: off, rx, tx, both" : "#off, tx") != 0)
            return -1;
        cfg.nr_saved[i] = cfg.nr[i];
        r = 1;
    }
    return r;
}

/* the transmitter off, whatever happened to the program */
static void tetra_gone(void)
{
    if (tt.in >= 0)
        close(tt.in);
    if (tt.out >= 0)
        close(tt.out);
    tt.in = tt.out = -1;
    tt.pid = 0;
    tt.tx = tt.locked = tt.voice = tt.call = false;
    tt.len = 0;
    system(TX_OFF);
    log_end(&lgr, time(NULL)); /* LOG: an open call ends */
}

/*
 * TETRA identity, the "tetra:" section of settings.yaml. Missing keys take
 * the defaults. The own ISSI is the station's, settings: tetra_issi (issi in
 * the tetra: section of older files). 0 means the DMR ID (settings: dmr_id),
 * as is the convention. Without that one too linht-tetra does not transmit.
 */
#define DMR_ID_MAX 16776415 /* the last individual ID */
enum { TI_MCC, TI_MNC, TI_CC, TI_ISSI, TI_GSSI, TI_TN, TI_N };

static const struct {
    const char *key, *label, *comment;
    long def, min, max;
} ti[TI_N] = {
    { "mcc", "MCC", "#Mobile Country Code", 260, 0, 999 },
    { "mnc", "MNC", "#Mobile Network Code", 1717, 0, 16383 },
    { "colour_code", "Colour code", "#TMO colour code", 1, 1, 63 },
    { "tetra_issi", "Own ISSI", "#TETRA ISSI, 0: the DMR ID, no TX without one", 0, 0, 16777215 },
    { "gssi", "Group", "#talkgroup", 1000, 1, 16777214 },
    { "timeslot", "TMO slot", "#TMO speech timeslot, 2..4", 2, 2, 4 },
};

static struct {
    long v[TI_N];
    long dmr;   /* settings: dmr_id, 0: not set */
} tid;

/* the ISSI in use, 0: none */
static long tetra_issi(void)
{
    return tid.v[TI_ISSI] ? tid.v[TI_ISSI] : tid.dmr;
}

/* the text from the line after "name:" (top level) to the next top level line */
static const char *yaml_section(const char *txt, const char *name, size_t *len)
{
    size_t nl = strlen(name);

    for (const char *l = txt; l && *l; l = strchr(l, '\n'), l = l ? l + 1 : NULL) {
        if (strncmp(l, name, nl) || l[nl] != ':')
            continue;
        const char *b = strchr(l, '\n'), *e;
        if (!b)
            return NULL;
        b++;
        for (e = b; *e; ) {
            if (*e != ' ' && *e != '#' && *e != '\n')
                break; /* the next top level key */
            const char *n = strchr(e, '\n');
            e = n ? n + 1 : e + strlen(e);
        }
        *len = (size_t)(e - b);
        return b;
    }
    return NULL;
}

static void tetra_ident_load(void)
{
    char *t = read_file(SETTINGS_FILE);
    size_t len = 0;
    const char *sec = t ? yaml_section(t, "tetra", &len) : NULL;
    char *part = sec ? strndup(sec, len) : NULL;

    for (int i = 0; i < TI_N; i++) {
        long v = (long)(i == TI_ISSI ? yaml_num(t, ti[i].key, yaml_num(part, "issi", 0)) :
                                       yaml_num(part, ti[i].key, (double)ti[i].def));
        tid.v[i] = v < ti[i].min || v > ti[i].max ? ti[i].def : v;
    }
    tid.dmr = (long)yaml_num(t, "dmr_id", 0);
    if (tid.dmr < 0 || tid.dmr > DMR_ID_MAX)
        tid.dmr = 0;
    free(part);
    free(t);
}

/*
 * The indentation of the first key from b to end, def without one. The file
 * has 2 spaces a level, the web GUI (linht-web) saves it with 4: new lines
 * must have those of their neighbours.
 */
static int yaml_indent(const char *b, const char *end, int def)
{
    while (b < end) {
        int n = (int)strspn(b, " ");
        const char *eol = strchr(b, '\n');
        if (b[n] && b[n] != '\n' && b[n] != '\r' && b[n] != '#')
            return n;
        if (!eol)
            break;
        b = eol + 1;
    }
    return def;
}

/* "key: value" after ind spaces, the comment in column 32 as in the rest of
 * the file */
static void yaml_line(char *out, size_t n, int ind, const char *key, const char *value,
                      const char *comment)
{
    int k = snprintf(out, n, "%*s%s: %s", ind, "", key, value);

    snprintf(out + k, n - (size_t)k, "%*s%s\n", k < 32 ? 32 - k : 1, "", comment);
}

/*
 * Set "key: value" in a top level section of settings.yaml, in place: the
 * other lines, the indentation and the comment stay. A missing key is added
 * to the section, a missing section at the end of the file.
 */
static int yaml_set(const char *section, const char *key, const char *value,
                    const char *comment)
{
    char *t = read_file(SETTINGS_FILE), line[160];
    size_t len, kl = strlen(key);
    const char *sec, *at = NULL, *rest = NULL;
    FILE *o;
    int r;

    if (!t)
        return -1;
    sec = yaml_section(t, section, &len);
    if (sec) {
        for (const char *l = sec; l < sec + len; l = strchr(l, '\n') + 1) {
            const char *k = l, *eol = strchr(l, '\n');
            while (*k == ' ')
                k++;
            if (!eol)
                break;
            if (strncmp(k, key, kl) || k[kl] != ':')
                continue;
            /* the same line, the comment where it was */
            const char *hash = memchr(k, '#', (size_t)(eol - k));
            int n = snprintf(line, sizeof(line), "%.*s%s: %s", (int)(k - l), l, key, value);
            if (hash) {
                int col = (int)(hash - l);
                snprintf(line + n, sizeof(line) - (size_t)n, "%*s%.*s",
                         n < col ? col - n : 1, "", (int)(eol - hash), hash);
            }
            at = l;
            rest = eol;
            break;
        }
        if (!at) { /* a new key, first in the section */
            yaml_line(line, sizeof(line), yaml_indent(sec, sec + len, 2), key, value, comment);
            at = rest = sec;
        }
    } else { /* a new section */
        size_t n = strlen(t);
        char kv[120];

        yaml_line(kv, sizeof(kv), 2, key, value, comment);
        snprintf(line, sizeof(line), "%s\n#TETRA identity (linht-tetra)\n%s:\n%s",
                 n && t[n - 1] != '\n' ? "\n" : "", section, kv);
        at = rest = t + n;
    }
    o = fopen(SETTINGS_TMP, "w");
    if (!o) {
        free(t);
        return -1;
    }
    fwrite(t, 1, (size_t)(at - t), o);
    fputs(line, o);
    fputs(rest, o);
    r = close_synced(o) == 0 ? rename(SETTINGS_TMP, SETTINGS_FILE) : -1;
    free(t);
    return r;
}

/*
 * Set "key: value" in a block of the settings: section of settings.yaml
 * ("settings:" > "  block:" > "    key:"), in place, the comment kept. A
 * missing key is added to the block, a missing block to the section. Any
 * indentation will do.
 */
static int yaml_set_sub(const char *block, const char *key, const char *value,
                        const char *comment)
{
    char *t = read_file(SETTINGS_FILE), line[1024]; /* the CAL tables: up to about 420 */
    size_t len, bl = strlen(block), kl = strlen(key);
    const char *sec, *b = NULL, *at = NULL, *rest = NULL;
    FILE *o;
    int r;

    if (!t)
        return -1;
    sec = yaml_section(t, "settings", &len);
    if (!sec) {
        free(t);
        return -1;
    }
    /* the block: "  block:" in the section */
    const int ind = yaml_indent(sec, sec + len, 2);
    for (const char *l = sec; l < sec + len; l = strchr(l, '\n') + 1) {
        if (!strchr(l, '\n'))
            break;
        if ((int)strspn(l, " ") == ind && !strncmp(l + ind, block, bl) && l[ind + bl] == ':') {
            b = strchr(l, '\n') + 1;
            break;
        }
    }
    if (b) {
        /* its lines are indented deeper */
        for (const char *l = b; l < sec + len; l = strchr(l, '\n') + 1) {
            const char *k = l, *eol = strchr(l, '\n');
            if (!eol)
                break;
            while (*k == ' ')
                k++;
            if (*k != '\n' && *k != '#' && k - l <= ind)
                break; /* the next block */
            if (strncmp(k, key, kl) || k[kl] != ':')
                continue;
            const char *hash = memchr(k, '#', (size_t)(eol - k));
            int n = snprintf(line, sizeof(line), "%.*s%s: %s", (int)(k - l), l, key, value);
            if (hash) {
                int col = (int)(hash - l);
                snprintf(line + n, sizeof(line) - (size_t)n, "%*s%.*s",
                         n < col ? col - n : 1, "", (int)(eol - hash), hash);
            }
            at = l;
            rest = eol;
            break;
        }
        if (!at) { /* a new key, first in the block */
            int sub = yaml_indent(b, sec + len, 2 * ind);
            yaml_line(line, sizeof(line), sub > ind ? sub : 2 * ind, key, value, comment);
            at = rest = b;
        }
    } else { /* a new block, first in the section */
        int n = snprintf(line, sizeof(line), "%*s%s:\n", ind, "", block);
        yaml_line(line + n, sizeof(line) - (size_t)n, 2 * ind, key, value, comment);
        at = rest = sec;
    }
    o = fopen(SETTINGS_TMP, "w");
    if (!o) {
        free(t);
        return -1;
    }
    fwrite(t, 1, (size_t)(at - t), o);
    fputs(line, o);
    fputs(rest, o);
    r = close_synced(o) == 0 ? rename(SETTINGS_TMP, SETTINGS_FILE) : -1;
    free(t);
    return r;
}

/*
 * MEM: the channels of the web UI's Channels page (channels.db, the table
 * of linht-web/internal/channels). ENT held in a receive screen switches
 * between the frequency (VFO) and them; a channel starts its mode with its
 * own settings, given to the program as arguments, the VFO's settings and
 * frequencies stay as they are.
 */

/* a value of the extra JSON of a channel: its text (a number or a string) */
static bool mem_json(const char *j, const char *key, char *out, size_t n)
{
    char k[32];
    snprintf(k, sizeof(k), "\"%s\":", key);
    const char *p = strstr(j, k);
    if (!p)
        return false;
    p += strlen(k);
    while (*p == ' ')
        p++;
    size_t o = 0;
    if (*p == '"') {
        for (p++; *p && *p != '"' && o + 1 < n; p++)
            out[o++] = *p;
    } else {
        for (; *p && *p != ',' && *p != '}' && *p != ' ' && o + 1 < n; p++)
            out[o++] = *p;
    }
    out[o] = '\0';
    return true;
}

static long mem_jl(const char *j, const char *key, long def)
{
    char v[32];
    return mem_json(j, key, v, sizeof(v)) && v[0] && strcmp(v, "null") ? atol(v) : def;
}

static void mem_load(void)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *q = NULL;

    mem.n = 0;
    if (access(CHANNELS_DB, R_OK) == 0 && sqlite3_open_v2(CHANNELS_DB, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT id, coalesce(grp, ''), name, mode, rx_freq, tx_freq, extra FROM channels "
                           "ORDER BY pos, id", -1, &q, NULL) == SQLITE_OK) {
        while (mem.n < MEM_MAX && sqlite3_step(q) == SQLITE_ROW) {
            if (mem.n == mem.cap) { /* grow: 64, 128, ... */
                int cap = mem.cap ? 2 * mem.cap : 64;
                struct mem_ch *nc = realloc(mem.c, sizeof(*nc) * (size_t)cap);
                if (!nc)
                    break;
                mem.c = nc, mem.cap = cap;
            }
            const char *mk = (const char *)sqlite3_column_text(q, 3), *x = (const char *)sqlite3_column_text(q, 6);
            int m = -1;
            for (int i = 0; i < M_COUNT && mk; i++)
                if (!strcmp(mk, modes[i].key))
                    m = i;
            long rx = (long)sqlite3_column_int64(q, 4);
            if (m < 0 || rx < F_MIN || rx > F_MAX) /* a mode this menu does not know */
                continue;
            struct mem_ch *c = &mem.c[mem.n++];
            char v[32];
            if (!x)
                x = "{}";
            memset(c, 0, sizeof(*c));
            c->id = (long)sqlite3_column_int64(q, 0);
            snprintf(c->grp, sizeof(c->grp), "%.23s", (const char *)sqlite3_column_text(q, 1));
            snprintf(c->name, sizeof(c->name), "%.23s", (const char *)sqlite3_column_text(q, 2));
            c->mode = m;
            c->rx = rx;
            c->tx = sqlite3_column_type(q, 5) == SQLITE_NULL ? -1 : (long)sqlite3_column_int64(q, 5);
            c->bw = mem_json(x, "bw", v, sizeof(v)) && v[0] ? (int)lround(atof(v) * 10) : 0;
            c->sq = (int)mem_jl(x, "squelch", -1);
            if (c->sq > 9)
                c->sq = -1;
            if (mem_json(x, "rx_tone", v, sizeof(v)))
                snprintf(c->rxtone, sizeof(c->rxtone), "%.7s", v);
            if (mem_json(x, "tx_tone", v, sizeof(v)))
                snprintf(c->txtone, sizeof(c->txtone), "%.7s", v);
            c->power = mem_json(x, "tx_power", v, sizeof(v)) ? (float)atof(v) : 0;
            if (mem_json(x, "dst", v, sizeof(v)))
                snprintf(c->dst, sizeof(c->dst), "%.9s", v);
            if (mem_json(x, "meta", v, sizeof(v)))
                snprintf(c->meta, sizeof(c->meta), "%.7s", v);
            c->can = (int)mem_jl(x, "can", -1);
            if (c->can > 15)
                c->can = -1;
            c->mcc = mem_jl(x, "mcc", -1), c->mnc = mem_jl(x, "mnc", -1), c->cc = mem_jl(x, "colour_code", -1);
            c->ts = mem_jl(x, "timeslot", -1), c->gssi = mem_jl(x, "gssi", -1);
            c->lo = (int)mem_jl(x, "low_cut", 0), c->hi = (int)mem_jl(x, "high_cut", 0);
            c->nr = -1;
            if (mem_json(x, "nr", v, sizeof(v)))
                for (int k = 0; k < 4; k++)
                    if (!strcmp(v, nr_val[k]))
                        c->nr = k;
            c->fargan = mem_json(x, "fargan", v, sizeof(v)) && v[0] ? !strcmp(v, "true") : -1;
            if (mem_json(x, "sub", v, sizeof(v)))
                c->sub = !strcmp(v, "ft4") ? 1 : !strcmp(v, "wspr") ? 2 : 0;
        }
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
}

/* the channel in use when its mode is started, NULL in VFO */
static const struct mem_ch *mem_cur(int mode)
{
    return mem.on && mem.idx < mem.n && mem.c[mem.idx].mode == mode ? &mem.c[mem.idx] : NULL;
}

/* the transmit power of a mode: the channel's if it has one */
static void mem_power(int mode, float vfo, char *out, size_t n)
{
    const struct mem_ch *c = mem_cur(mode);
    snprintf(out, n, "%g", (double)(c && c->power > 0 ? c->power : vfo));
}

static void tetra_start(int mode)
{
    int a[2], b[2];
    char f[16], att[24], ppm[16], lna[8], pga[8];

    memset(tt.info, 0, sizeof(tt.info));
    memset(&sd, 0, sizeof(sd));
    f8.n = 0;
    f8.total = 0;
    sonde_pos = mode == M_RS41 || mode == M_APRS;
    aprs_st.n = 0;
    aprs_st.heard = aprs_st.kept = 0;
    dmr_st.n = 0;
    dmr_st.calls = 0;
    dv_st.n = 0;
    tt.info_msg = tt.pages = tt.kept = 0;
    tt.page_ric = -1;
    system("systemctl stop linht-zmq-proxy.service");
    rx_status = -1;
    if (pipe2(a, O_CLOEXEC) != 0)
        return;
    if (pipe2(b, O_CLOEXEC) != 0) {
        close(a[0]);
        close(a[1]);
        return;
    }
    snprintf(f, sizeof(f), "%ld", mode < M_COUNT ? st.freq[mode] : 0L);
    snprintf(att, sizeof(att), "%.1f:%.1f", cfg.atten0, cfg.atten1);
    snprintf(ppm, sizeof(ppm), "%.3f", cfg.freq_corr);
    snprintf(lna, sizeof(lna), "%d", (int)cfg.lna);
    snprintf(pga, sizeof(pga), "%d", (int)cfg.pga);
    /* the identity: the tetra section of settings.yaml */
    char cell[32], issi[16], gssi[16], tn[4];
    tetra_ident_load();
    const struct mem_ch *mc = mem_cur(mode); /* MEM: the channel's settings over the VFO's */
    snprintf(cell, sizeof(cell), "%ld:%ld:%ld", mc && mc->mcc >= 0 ? mc->mcc : tid.v[TI_MCC],
             mc && mc->mnc >= 0 ? mc->mnc : tid.v[TI_MNC], mc && mc->cc >= 0 ? mc->cc : tid.v[TI_CC]);
    tt.issi = tetra_issi();
    tt.gssi = mc && mc->gssi > 0 ? mc->gssi : tid.v[TI_GSSI];
    snprintf(issi, sizeof(issi), "%ld", tt.issi);
    snprintf(gssi, sizeof(gssi), "%ld", tt.gssi);
    snprintf(tn, sizeof(tn), "%ld", mc && mc->ts > 0 ? mc->ts : tid.v[TI_TN]);
    char mix[16], dac[8], dc[40];
    snprintf(mix, sizeof(mix), "%.1f", cfg.mix);
    snprintf(dac, sizeof(dac), "%d", (int)cfg.dac);
    snprintf(dc, sizeof(dc), "%.4f%+.4fj", cfg.i_dc, cfg.q_dc);
    tt.call = false;
    tt.heard[0] = '\0';
    tt.mode = mode;
    tt.locked = false;
    tt.has_lev = false;
    /* the speed it needs (lpm_update): speech with FARGAN, TETRA, RADE, the
     * FT8/WSPR decoding and CARI need the full speed, the others keep up
     * at 0.9 GHz (measured 2027-01-01, receive: at most 10 % of both cores) */
    tt.heavy = mode == M_REMOTE || is_tetra(mode) || mode == M_RADE || mode == M_FT8 ||
               (mode == M_M17 && (mc && mc->fargan >= 0 ? mc->fargan : cfg.fargan));
    tt.pid = fork();
    if (tt.pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        sound_wait();
    }
    if (tt.pid == 0 && mode == M_REMOTE) {
        dup2(a[0], STDIN_FILENO);
        dup2(b[1], STDOUT_FILENO);
        /* it reads the calibration tables from settings.yaml itself */
        char *av[32];
        int n = 0;
        /* the power: the top linear level until CARI sets it (parameter 0x03) */
        const char *fixed[] = { CARI_BIN, "-x", ppm, "-l", lna, "-p", pga, "-A", att, "-M", mix,
                                "-d", dac, "-o", dc };
        for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++)
            av[n++] = (char *)fixed[i];
        av[n] = NULL;
        execv(CARI_BIN, av);
        _exit(127);
    }
    if (tt.pid == 0 && mode == M_FT8) {
        dup2(a[0], STDIN_FILENO);
        dup2(b[1], STDOUT_FILENO);
        execl(FT8_BIN, "linht-ft8", "-f", f, "-m", f8_arg[mc ? mc->sub : f8.sub], "-x", ppm, "-l", lna, "-p", pga,
              "-a", att, agc.enabled ? (char *)NULL : "-G", (char *)NULL);
        _exit(127);
    }
    if (tt.pid == 0 && mode == M_RS41) {
        dup2(a[0], STDIN_FILENO);
        dup2(b[1], STDOUT_FILENO);
        execl(SONDE_BIN, "linht-sonde", "-f", f, "-x", ppm, "-l", lna, "-p", pga, "-a", att,
              agc.enabled ? (char *)NULL : "-G", (char *)NULL);
        _exit(127);
    }
    if (tt.pid == 0 && mode == M_RADE) {
        char pw[16], mic[8], nr[12];

        snprintf(nr, sizeof(nr), "%d", mc && mc->nr >= 0 ? mc->nr : cfg.nr[nr_group(mode)]);
        dup2(a[0], STDIN_FILENO);
        dup2(b[1], STDOUT_FILENO);
        mem_power(mode, *txp_of(mode), pw, sizeof(pw));
        snprintf(mic, sizeof(mic), "%d", cfg.fm_mic);
        execl(RADE_BIN, "linht-rade", "-P", pw, "-f", f, "-x", ppm, "-M", mix, "-d", dac, "-o", dc,
              "-g", mic, "-n", nr, "-l", lna, "-p", pga, "-A", att,
              agc.enabled ? (char *)NULL : "-G", (char *)NULL);
        _exit(127);
    }
    if (tt.pid == 0 && is_analog(mode)) {
        char band[24], sq[12], sh[24], em[4], mic[8], nr[12];
        snprintf(nr, sizeof(nr), "%d", mc && mc->nr >= 0 ? mc->nr : cfg.nr[nr_group(mode)]);
        snprintf(band, sizeof(band), "%d:%d", mc && mc->lo > 0 ? mc->lo : cfg.ssb_lo, mc && mc->hi > 0 ? mc->hi : cfg.ssb_hi);
        snprintf(sq, sizeof(sq), "%d", mc && mc->sq >= 0 ? mc->sq : cfg.fm_sq);
        /* a channel's shift: its TX minus its RX (none: the same, or receive only) */
        snprintf(sh, sizeof(sh), "%ld", mc ? (mc->tx > 0 ? mc->tx - mc->rx : 0) : (long)cfg.fm_shift);
        snprintf(em, sizeof(em), "%d", (cfg.fm_pre ? 1 : 0) | (cfg.fm_de ? 2 : 0));
        snprintf(mic, sizeof(mic), "%d", cfg.fm_mic);
        dup2(a[0], STDIN_FILENO);
        dup2(b[1], STDOUT_FILENO);
        char pw[16];
        mem_power(mode, *txp_of(mode), pw, sizeof(pw)); /* the mode's level, or the channel's */
        bool own = mode == M_DAPNET || mode == M_APRS || mode == M_DMR || is_dv(mode);
        char bin[48], name[24];
        snprintf(name, sizeof(name), "linht-%s", own ? modes[mode].key : "analog");
        snprintf(bin, sizeof(bin), "/usr/bin/%s", name);
        execl(own ? bin : ANALOG_BIN, name, "-P", pw, "-m", modes[mode].key, "-f", f, "-x", ppm, "-l", lna,
              "-p", pga, "-A", att, "-M", mix, "-d", dac, "-o", dc, "-w", band,
              "-b", (mc && mc->bw ? mc->bw > 200 : cfg.fm_wide) ? "25" : "12.5", "-q", sq, "-s", sh, "-e", em,
              "-g", mic, "-n", nr, "-r", mc && mc->rxtone[0] ? mc->rxtone : cfg.fm_rxtone,
              "-t", mc && mc->txtone[0] ? mc->txtone : cfg.fm_txtone,
              agc.enabled ? (char *)NULL : "-G", (char *)NULL);
        _exit(127);
    }
    if (tt.pid == 0 && mode == M_M17) {
        dup2(a[0], STDIN_FILENO);
        dup2(b[1], STDOUT_FILENO);
        char pw[16], nr[12];
        snprintf(nr, sizeof(nr), "%d", mc && mc->nr >= 0 ? mc->nr : cfg.nr[nr_group(mode)]);
        mem_power(mode, cfg.m17_w, pw, sizeof(pw)); /* M17 SET, or the channel's */
        if (mc) { /* the channel's destination, CAN and META, not those of M17 SET */
            char can[12];
            snprintf(can, sizeof(can), "%d", mc->can >= 0 ? mc->can : 0);
            execl(M17_BIN, "linht-m17", "-R", "-P", pw, "-f", f, "-x", ppm, "-l", lna, "-p", pga,
                  "-A", att, "-M", mix, "-d", dac, "-o", dc, "-S", cfg.call, "-n", nr,
                  "-O", "-D", mc->dst[0] ? mc->dst : "@ALL", "-C", can, "-T", mc->meta[0] ? mc->meta : "none",
                  "-E", mc->fargan >= 0 ? (mc->fargan ? "1" : "0") : (cfg.fargan ? "1" : "0"),
                  agc.enabled ? (char *)NULL : "-G", (char *)NULL);
        }
        execl(M17_BIN, "linht-m17", "-R", "-P", pw, "-f", f, "-x", ppm, "-l", lna, "-p", pga,
              "-A", att, "-M", mix, "-d", dac, "-o", dc, "-S", cfg.call, "-n", nr,
              agc.enabled ? (char *)NULL : "-G", (char *)NULL);
        _exit(127);
    }
    if (tt.pid == 0) {
        dup2(a[0], STDIN_FILENO);
        dup2(b[1], STDOUT_FILENO);
        char pw[16], nr[12], sck[4];
        snprintf(nr, sizeof(nr), "%d", mc && mc->nr >= 0 ? mc->nr : cfg.nr[nr_group(mode)]);
        mem_power(mode, cfg.tetra_w, pw, sizeof(pw)); /* TETRA SET, or the channel's */
        snprintf(sck, sizeof(sck), "%d", cfg.tetra_sck);      /* TX cipher, 0: clear */
        /* FARGAN: a channel's own, else -1: tetra.fargan, which TETRA SET
         * switches during a call */
        const char *fg = mc && mc->fargan >= 0 ? (mc->fargan ? "1" : "0") : "-1";
        execl(TETRA_BIN, "linht-tetra", "-w", pw, "-m", mode == M_DMO ? "dmo" : "tmo",
              "-f", f, "-a", att, "-x", ppm, "-l", lna, "-p", pga, "-c", cell,
              "-u", issi, "-g", gssi, "-t", tn, "-n", nr, "-k", sck, "-E", fg,
              agc.enabled ? (char *)NULL : "-G", (char *)NULL);
        _exit(127);
    }
    close(a[0]);
    close(b[1]);
    tt.in = a[1];
    tt.out = b[0];
    fcntl(tt.in, F_SETFL, O_NONBLOCK);
    fcntl(tt.out, F_SETFL, O_NONBLOCK);
    tt.seen = now_s();
    if (tt.pid < 0) {
        tetra_gone();
        rx_status = 255;
    }
}

/* a callsign in an event of linht-m17: its spaces are "_" there */
static void m17_call(char d[10], const char *s)
{
    snprintf(d, 10, "%.9s", strcmp(s, "-") ? s : "");
    for (; *d; d++)
        if (*d == '_')
            *d = ' ';
}

/* something is received: a call in M17, speech in TETRA, the open squelch in FM */
static bool rx_active(void)
{
    return tt.pid > 0 && !tt.tx &&
           (tt.mode == M_M17 ? tt.call : is_tetra(tt.mode) ? tt.voice :
            /* an APRS packet, an RS41 frame: just now */
            tt.mode == M_APRS ? now_s() - aprs_st.t < 1.5 :
            tt.mode == M_RS41 ? sd.have && now_s() - sd.t < 1.5 :
            /* a call of DMR, YSF, D-STAR, NXDN, dPMR: from its CALL to its END */
            (tt.mode == M_FM || tt.mode == M_RADE || tt.mode == M_DMR || is_dv(tt.mode)) && tt.locked);
}

/*
 * A message has arrived: the ringtone, after a call that is running now (but
 * not later than a minute). A call that begins, PTT and any key end it.
 */
static double ring_want; /* since when, 0: nothing to say */

static void ring_poll(void)
{
    const bool busy = tt.tx || rx_active();

    if (busy && ring_on())
        ring_stop();
    if (ring_failed())
        say("cannot play this file");
    if (!ring_want)
        return;
    if (now_s() - ring_want > 60 || !strcmp(cfg.ring, "off")) {
        ring_want = 0;
    } else if (!busy && !tonegen_on()) {
        ring_want = 0;
        if (!ring_play(cfg.ring))
            fprintf(stderr, "linht-menu: no ringtone \"%s\"\n", cfg.ring);
    }
}

/* the green LED shows it */
static void rx_led(void)
{
    static bool lit;
    bool on = rx_active();

    if (on != lit && linht_ctrl_green_led_set(on) == 0)
        lit = on;
}

/* ---- the bars below the frequency: S-meter, squelch, volume ------------ */

/*
 * The panel's SPI traffic is heard by the receiver, so a new frame comes only
 * when a bar looks different: the values move a block only when they are
 * clearly beyond its edge.
 */
#define BAR_N 20          /* blocks of the S-meter, BAR_DB each */
#define BAR_DB 3.0f
/* dBFS, empty: the noise of the receiver alone reads -67 (12.5 kHz channel)
 * and -62 (TETRA) with the LNA at 48 and the PGA at 24 dB (2026-12-18) */
#define BAR_FLOOR (is_tetra(tt.mode) ? -61.0f : -66.0f)
#define VOL_N 8
static struct {
    int s, vol; /* blocks lit */
    double next;
} bars = { .vol = -1 };

/* v in blocks, n is lit now */
static int bar_step(float v, int n, int top)
{
    int x = (int)lroundf(v);

    x = x < 0 ? 0 : x > top ? top : x;
    return fabsf(v - (float)n) > 0.7f ? x : n;
}

static void bars_level(float db)
{
    int n = bar_step((db - BAR_FLOOR) / BAR_DB, bars.s, BAR_N);

    if (n != bars.s)
        need_draw = true;
    bars.s = n;
}

static void bars_knob(void)
{
    char t[16];

    if (now_s() < bars.next)
        return;
    bars.next = now_s() + 0.2;
    if (!read_line(KNOB, t, sizeof(t)))
        return;
    double a = knob_angle(atoi(t));
    /* 0 only where the volume service is silent too */
    int n = a < 0.03 ? 0 : bar_step((float)(a * VOL_N + 0.3), bars.vol, VOL_N);
    n = a >= 0.03 && n < 1 ? 1 : n;
    if (n != bars.vol)
        need_draw = true;
    bars.vol = n;
}

static void draw_bars(void)
{
    static const char *const spk[7] = { "...#..", "..##.#", "####.#", "####.#", "####.#", "..##.#", "...#.." };
    static const Color off = { 45, 45, 45, 255 };

    if (!tt.tx && tt.has_lev)
        for (int i = 0; i < BAR_N; i++)
            rect(2 + 6 * i, 41, 5, 7, i >= bars.s ? off : i >= 16 ? C_WARN : C_OK);
    if (!tt.tx && tt.has_lev && st.mode == M_FM && cfg.fm_sq) {
        int x = 2 + 12 * cfg.fm_sq; /* the setting, 0 to 10 over the bar */
        for (int k = 0; k < 4; k++)
            rect(x - 3 + k, 37 + k, 7 - 2 * k, 1, C_TXT);
        rect(x, 40, 1, 9, C_TXT);
    }
    if (bars.vol < 0)
        return;
    for (int y = 0; y < 7; y++)
        for (int x = 0; x < 6; x++)
            if (spk[y][x] == '#')
                rect(126 + x, 41 + y, 1, 1, bars.vol ? C_DIM : C_BAD);
    for (int i = 0; i < VOL_N; i++)
        rect(135 + 3 * i, 47 - i, 2, i + 1, i < bars.vol ? C_VAL : off);
}

/*
 * # in FM: 1750 Hz while it is held (3 s at most), to open a repeater. It
 * keys the transmitter when PTT is not held.
 */
static struct {
    bool ptt;    /* PTT is held */
    bool on, tx; /* the tone is on, it has keyed the transmitter */
} burst;

static void burst_start(void)
{
    if (!burst.ptt) {
        tetra_cmd("ptt 1\n");
        burst.tx = true;
    }
    tetra_cmd("burst 3000\n");
    burst.on = true;
}

static void burst_end(void)
{
    if (!burst.on)
        return;
    tetra_cmd("burst 0\n");
    if (burst.tx && !burst.ptt)
        tetra_cmd("ptt 0\n");
    burst.on = burst.tx = false;
}

/* what linht-m17 says, see its radio mode */
static void m17_line(char *l)
{
    char a[16], b[16];
    int can = 0, n = 0;
    unsigned type = 0;

    if (!strncmp(l, "STAT", 4))
        return;
    if (!strncmp(l, "TX on", 5)) {
        tt.tx = true;
        if (!strncmp(tt.info[3], "ERR", 3)) /* an old error, this one went out */
            tt.info[3][0] = '\0';
    } else if (!strncmp(l, "TX off", 6) || !strncmp(l, "RX ", 3)) {
        tt.tx = false;
    } else if (sscanf(l, "CALL %15s > %15s CAN %d TYPE %x", a, b, &can, &type) >= 3) {
        const char *d = strstr(l, " DEC ");
        tt.dec = d ? atoi(d + 5) : 0;
        m17_call(tt.heard, a);
        m17_call(tt.to, b);
        tt.heard_can = can;
        tt.type = type;
        tt.meta[0] = tt.cf1[0] = tt.cf2[0] = '\0';
        tt.frames = 0;
        tt.call = true;
        tt.call_t = now_s();
        tt.info[3][0] = '\0';
        tt.sig[0] = '\0';
    } else if (sscanf(l, "META %7s %n", tt.meta, &n) == 1) {
        if (!strcmp(tt.meta, "ecd") && sscanf(l + n, "%15s %15s", a, b) == 2) {
            m17_call(tt.cf1, a);
            m17_call(tt.cf2, b);
        } else if (!strcmp(tt.meta, "pos")) {
            if (sscanf(l + n, "%f %f %d %f %f %d %d", &tt.pos.lat, &tt.pos.lon, &tt.pos.flags,
                       &tt.pos.alt, &tt.pos.speed, &tt.pos.course, &tt.pos.station) != 7)
                tt.meta[0] = '\0';
        } else {
            snprintf(tt.mtext, sizeof(tt.mtext), "%s", n ? l + n : "");
        }
    } else if (!strncmp(l, "SIG ", 4)) {
        char st[12], by[10], dst[10], when[24], chk[10], warn[10];
        if (sscanf(l, "SIG %11s %9s %9s %23s %9s %9s", st, by, dst, when, chk, warn) == 6) {
            snprintf(tt.sig, sizeof(tt.sig), "%s", st);
            snprintf(tt.sig_by, sizeof(tt.sig_by), "%s", by);
            if (strcmp(by, "-"))
                m17_call(tt.sig_by, by);
            snprintf(tt.sig_chk, sizeof(tt.sig_chk), "%s", chk);
            tt.sig_warn = !strcmp(warn, "signer");
            fprintf(stderr, "linht-menu: M17 signature %s, signer %s, to %s, %s, %s%s\n", st, by,
                    dst, when, chk, tt.sig_warn ? ", not the originator" : "");
        }
    } else if (!strncmp(l, "END", 3)) {
        tt.call = false;
        tt.call_t = now_s();
        sscanf(l, "END %d", &tt.frames);
    } else if (sscanf(l, "TEXT %15s > %15s %n", a, b, &n) == 2 && n > 0) {
        char from[10], to[10];

        m17_call(from, a);
        m17_call(to, b);
        tt.info_msg = msg_store("M17", from, to, l + n, false);
        snprintf(tt.info[3], sizeof(tt.info[3]), "message"); /* drawn as the envelope */
        say("message received");
        ring_want = now_s();
        msg_wake = true;
    } else if (!strncmp(l, "SENT ", 5)) {
        bool ok = strstr(l, " ok") != NULL;

        if (ok && tt.sending[0])
            msg_store("M17", cfg.call, tt.sending_to, tt.sending, true);
        tt.sending[0] = '\0';
        say(ok ? "message sent" : "sending failed");
    } else if (!strncmp(l, "ERR ", 4)) {
        tt.info_msg = 0;
        snprintf(tt.info[3], sizeof(tt.info[3]), "%.26s", l);
        tt.sending[0] = '\0';
    }
}

/* linht-analog: the level, the squelch (tt.locked: open), TX, errors */
/* is n in the list "1,22,333" */
static bool in_list(const char *list, long n)
{
    for (const char *p = list; *p;) {
        char *e;
        long v = strtol(p, &e, 10);
        if (e == p) {
            p++;
            continue;
        }
        if (v == n)
            return true;
        p = e;
    }
    return false;
}

/* DAPNET: "PAGE RIC FUNC BAUD ERRORS ok|damaged TEXT". Kept: whole pages to
 * an own RIC or a chosen rubric (RIC 1000 + rubric, plain text) */
static void page_line(const char *l)
{
    unsigned ric;
    int func, baud, err, n = 0;
    char st_[12];

    if (sscanf(l, "PAGE %u %d %d %d %11s %n", &ric, &func, &baud, &err, st_, &n) < 5)
        return;
    tt.pages++;
    tt.page_ric = ric;
    tt.page_func = func;
    tt.page_baud = baud;
    bool own = in_list(cfg.dap_rics, ric), rub = ric > 1000 && ric <= 1095 && in_list(cfg.dap_rubs, ric - 1000);
    const char *text = n ? l + n : "";
    if (strcmp(st_, "ok") || !(own || rub) || !text[0])
        return;
    char a[16];
    snprintf(a, sizeof(a), "%u", ric);
    tt.info_msg = msg_store("DAPNET", a, own ? "own" : "rubric", text, false);
    if (!tt.info_msg)
        return;
    tt.kept++;
    snprintf(tt.info[3], sizeof(tt.info[3]), "message"); /* drawn as the envelope */
    say("page received");
    ring_want = now_s();
    msg_wake = true;
}

static bool own_bearing(double lat, double lon, double *km, double *az);

/* APRS: "APRS SRC LAT LON TO TEXT" of linht-analog. The last stations on
 * the screen (distance and bearing when both positions are known),
 * messages to the own callsign (with any SSID) kept in MSG */
static void aprs_line(const char *l)
{
    char src[12], la[16], lo[16], to[12], row[64];
    int n = 0;

    if (sscanf(l, "APRS %11s %15s %15s %11s %n", src, la, lo, to, &n) < 4)
        return;
    const char *text = n ? l + n : "";
    aprs_st.heard++;
    aprs_st.t = now_s();
    if (strcmp(to, "-")) {
        size_t cl = strlen(cfg.call);
        bool mine = cl && !strncasecmp(to, cfg.call, cl) && (to[cl] == '\0' || to[cl] == '-');
        bool ack = (!strncmp(text, "ack", 3) || !strncmp(text, "rej", 3)) && strlen(text) <= 8;
        snprintf(row, sizeof(row), "%s>%s %s", src, to, text);
        if (mine && !ack && text[0] && (tt.info_msg = msg_store("APRS", src, to, text, false))) {
            aprs_st.kept++;
            snprintf(tt.info[3], sizeof(tt.info[3]), "message"); /* drawn as the envelope */
            say("message received");
            ring_want = now_s();
            msg_wake = true;
        }
    } else if (strcmp(la, "-")) {
        double lat = atof(la), lon = atof(lo), km, az;
        if (own_bearing(lat, lon, &km, &az))
            snprintf(row, sizeof(row), km < 10 ? "%s %.1fkm %03.0f\u00b0 %s" : "%s %.0fkm %03.0f\u00b0 %s", src, km, az,
                     text);
        else
            snprintf(row, sizeof(row), "%s %.2f %.2f %s", src, lat, lon, text);
    } else
        snprintf(row, sizeof(row), "%s %s", src, text);
    if (aprs_st.n == APRS_LINES) {
        memmove(aprs_st.line[0], aprs_st.line[1], sizeof(aprs_st.line[0]) * (APRS_LINES - 1));
        aprs_st.n--;
    }
    /* 26 characters fit on a row: the newest scrolls when longer */
    snprintf(aprs_st.line[aprs_st.n++], sizeof(aprs_st.line[0]), "%s", row);
}

#define CONTACTS_DB "/var/lib/linht/contacts.db" /* the web UI's, the user's own first */
#define RADIOID_DB "/var/lib/linht/radioid.db"

/* "CALLSIGN Name" of a DMR ID, from Contacts, else RadioID: false if neither has it */
static bool dmr_name(unsigned id, char *out, size_t n)
{
    static const char *const q[2] = {
        "SELECT callsign, name FROM contacts WHERE kind = 'person' AND number = ?",
        "SELECT callsign, name FROM people WHERE id = ?",
    };
    static const char *const db[2] = { CONTACTS_DB, RADIOID_DB };
    bool found = false;

    for (int i = 0; i < 2 && !found; i++) {
        sqlite3 *d = NULL;
        sqlite3_stmt *st = NULL;
        if (access(db[i], R_OK) == 0 && sqlite3_open_v2(db[i], &d, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK &&
            sqlite3_prepare_v2(d, q[i], -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, id);
            if (sqlite3_step(st) == SQLITE_ROW) {
                const char *c = (const char *)sqlite3_column_text(st, 0), *nm = (const char *)sqlite3_column_text(st, 1);
                snprintf(out, n, "%s%s%s", c ? c : "", c && nm && *c && *nm ? " " : "", nm ? nm : "");
                found = out[0] != '\0';
            }
        }
        sqlite3_finalize(st);
        sqlite3_close(d);
    }
    return found;
}

/* linht-dmr: DMR CALL, END, ALIAS (the rest goes to the LOG only) */
static void dmr_line(const char *l)
{
    int slot, cc, n = 0;
    char g, fl[8];
    unsigned src, dst;

    if (sscanf(l, "DMR CALL %d %d %c %u %u %7s", &slot, &cc, &g, &src, &dst, fl) == 6) {
        if (dmr_st.n == DMR_CALLS) {
            memmove(&dmr_st.c[0], &dmr_st.c[1], sizeof(dmr_st.c[0]) * (DMR_CALLS - 1));
            dmr_st.n--;
        }
        typeof(dmr_st.c[0]) *c = &dmr_st.c[dmr_st.n++];
        memset(c, 0, sizeof(*c));
        c->slot = slot, c->cc = cc, c->group = g == 'G', c->src = src, c->dst = dst, c->on = true;
        c->emergency = strchr(fl, 'E') != NULL;
        c->encrypted = strchr(fl, 'X') != NULL;
        c->known = dmr_name(src, c->who, sizeof(c->who));
        if (!c->known)
            snprintf(c->who, sizeof(c->who), "%u", src);
        dmr_st.calls++;
        tt.locked = true;
        return;
    }
    if (sscanf(l, "DMR END %d %u", &slot, &src) == 2) {
        for (int i = 0; i < dmr_st.n; i++)
            if (dmr_st.c[i].slot == slot && dmr_st.c[i].src == src)
                dmr_st.c[i].on = false;
        tt.locked = false;
        for (int i = 0; i < dmr_st.n; i++)
            tt.locked |= dmr_st.c[i].on;
        return;
    }
    if (sscanf(l, "DMR ALIAS %d %u %n", &slot, &src, &n) == 2 && n > 0) {
        for (int i = 0; i < dmr_st.n; i++)
            if (dmr_st.c[i].slot == slot && dmr_st.c[i].src == src) {
                snprintf(dmr_st.c[i].alias, sizeof(dmr_st.c[i].alias), "%.31s", l + n);
                if (!dmr_st.c[i].known) /* no name from the lists: the alias */
                    snprintf(dmr_st.c[i].who, sizeof(dmr_st.c[i].who), "%.39s", l + n);
            }
    }
}

/* a new call of YSF, D-STAR, NXDN or dPMR on the screen */
static void dv_new(const char *key, bool em, const char *a, const char *b)
{
    if (dv_st.n == 2) {
        dv_st.c[0] = dv_st.c[1];
        dv_st.n--;
    }
    typeof(dv_st.c[0]) *c = &dv_st.c[dv_st.n++];
    memset(c, 0, sizeof(*c));
    c->on = true;
    c->emergency = em;
    snprintf(c->key, sizeof(c->key), "%.23s", key);
    snprintf(c->a, sizeof(c->a), "%.39s", a);
    snprintf(c->b, sizeof(c->b), "%.39s", b);
    tt.locked = true;
}

static void dv_end(const char *key)
{
    tt.locked = false;
    for (int i = 0; i < dv_st.n; i++) {
        if (!strcmp(dv_st.c[i].key, key))
            dv_st.c[i].on = false;
        tt.locked |= dv_st.c[i].on;
    }
}

/* the newest call of key: its second row */
static void dv_more(const char *key, const char *b)
{
    for (int i = dv_st.n - 1; i >= 0; i--)
        if (!strcmp(dv_st.c[i].key, key)) {
            snprintf(dv_st.c[i].b, sizeof(dv_st.c[i].b), "%.39s", b);
            return;
        }
}

/* YSF, NXDN, DSTAR, DPMR lines of linht-analog (the rest is for the LOG) */
static void dv_line(const char *l)
{
    char x[5][24], a[64], b[64], g;
    int n = 0, ran, dgid, dt, cc;
    unsigned src, dst;

    if (sscanf(l, "YSF CALL %23s %23s %c %d %d", x[0], x[1], &g, &dgid, &dt) == 5) {
        snprintf(a, sizeof(a), "%s \u25b6 %s", x[0], !strcmp(x[1], "**********") ? "ALL" : x[1]);
        snprintf(b, sizeof(b), "%s DG-ID %d", g == 'G' ? "group" : "individual", dgid);
        dv_new(x[0], false, a, b);
    } else if (sscanf(l, "YSF RPT %23s %23s %23s", x[0], x[1], x[2]) == 3) {
        snprintf(b, sizeof(b), "via %s %s", x[1], x[2]);
        dv_more(x[0], b);
    } else if (sscanf(l, "YSF END %23s", x[0]) == 1) {
        dv_end(x[0]);
    } else if (sscanf(l, "NXDN CALL %d %c %u %u", &ran, &g, &src, &dst) == 4) {
        snprintf(x[0], sizeof(x[0]), "%u", src);
        snprintf(a, sizeof(a), "RAN%d %s%u", ran, g == 'G' ? "TG" : "\u25b6", dst);
        snprintf(b, sizeof(b), "from %u", src);
        dv_new(x[0], false, a, b);
    } else if (sscanf(l, "NXDN END %d %c %u", &ran, &g, &src) == 3) {
        snprintf(x[0], sizeof(x[0]), "%u", src);
        dv_end(x[0]);
    } else if (sscanf(l, "DSTAR CALL %23s %23s %23s %23s", x[0], x[1], x[2], x[3]) == 4) {
        snprintf(a, sizeof(a), "%s \u25b6 %s", x[0], x[1]);
        snprintf(b, sizeof(b), "%s %s", x[2], x[3]);
        dv_new(x[0], false, a, b);
    } else if (sscanf(l, "DSTAR TEXT %23s %n", x[0], &n) == 1 && n > 0) {
        dv_more(x[0], l + n);
    } else if (sscanf(l, "DSTAR END %23s", x[0]) == 1) {
        dv_end(x[0]);
    } else if (sscanf(l, "DPMR CALL %23s %23s %d %3s", x[0], x[1], &cc, x[2]) == 4) {
        snprintf(a, sizeof(a), "CC%d \u25b6 %s", cc, x[0]);
        snprintf(b, sizeof(b), "from %s", x[1]);
        dv_new(x[1], x[2][0] == 'E', a, b);
    } else if (sscanf(l, "DPMR END %23s %23s", x[0], x[1]) == 2) {
        dv_end(x[1]);
    }
}

static void analog_line(char *l)
{
    if (!strncmp(l, "DMR ", 4)) {
        dmr_line(l);
        return;
    }
    if (!strncmp(l, "YSF ", 4) || !strncmp(l, "NXDN ", 5) || !strncmp(l, "DSTAR ", 6) || !strncmp(l, "DPMR ", 5)) {
        dv_line(l);
        return;
    }
    if (!strncmp(l, "PAGE ", 5)) {
        page_line(l);
        return;
    }
    if (!strncmp(l, "APRS ", 5)) {
        aprs_line(l);
        return;
    }
    if (!strncmp(l, "STAT level", 10)) {
        tt.locked = strstr(l, " sq open") != NULL;
        return;
    }
    if (sscanf(l, "STAT rx snr %f offset %f", &tt.snr, &tt.offset) == 2 || !strncmp(l, "STAT", 4))
        return;
    if (!strncmp(l, "SQ ", 3)) {
        tt.snr = -99; /* RADE: the first one comes within a second */
        tt.locked = !strncmp(l + 3, "open", 4);
    } else if (!strncmp(l, "TX on", 5)) {
        tt.tx = true;
        tt.tx_hz = 0;
        sscanf(l, "TX on %ld", &tt.tx_hz);
        tt.info[3][0] = '\0';
        fprintf(stderr, "linht-menu: %s TX on %ld Hz\n", modes[st.mode].name, tt.tx_hz); /* the journal */
    } else if (!strncmp(l, "TX off", 6) || !strncmp(l, "RX ", 3)) {
        if (tt.tx)
            fprintf(stderr, "linht-menu: %s TX off\n", modes[st.mode].name);
        tt.tx = false;
    } else if (!strncmp(l, "ERR ", 4)) {
        tt.info_msg = 0;
        snprintf(tt.info[3], sizeof(tt.info[3]), "%.26s", l);
    }
}

/* linht-cari: status lines L0..L6, TX 1|0 */
static char remote_l[7][40];

static void remote_line(char *l)
{
    if (l[0] == 'L' && l[1] >= '0' && l[1] <= '6' && l[2] == ' ')
        snprintf(remote_l[l[1] - '0'], sizeof(remote_l[0]), "%.39s", l + 3);
    else if (!strncmp(l, "TX ", 3))
        tt.tx = l[3] == '1';
}

static void sonde_from(void);

/* linht-sonde: a frame, the counts, an encrypted sonde, an error */
static void sonde_line(char *l)
{
    char ser[16], la[24], lo[24], al[24], vn[16], ve[16], vu[16];
    unsigned fr, sats, ok, bad;
    float batt, off, lev;
    int fixed;

    if (sscanf(l, "SONDE %15s %u %23s %23s %23s %15s %15s %15s %u %f %f %d", ser, &fr, la, lo, al, vn, ve, vu,
               &sats, &batt, &off, &fixed) == 12) {
        sd.have = true;
        snprintf(sd.serial, sizeof(sd.serial), "%.8s", ser);
        sd.frame = fr;
        sd.sats = (int)sats;
        sd.batt = batt;
        sd.offset = off;
        sd.t = now_s();
        sd.pos = strcmp(la, "-") != 0;
        if (sd.pos) {
            sd.lat = atof(la);
            sd.lon = atof(lo);
            sd.alt = atof(al);
            sd.vn = (float)atof(vn);
            sd.ve = (float)atof(ve);
            sd.vu = (float)atof(vu);
            if (sd.alt > sd.max_alt)
                sd.max_alt = sd.alt;
            sonde_from();
        }
    } else if (sscanf(l, "STAT level %f frames %u bad %u", &lev, &ok, &bad) == 3) {
        sd.frames = ok;
        sd.bad = bad;
    } else if (!strncmp(l, "ENC ", 4)) {
        sd.enc = true;
    } else if (!strncmp(l, "ERR ", 4)) {
        tt.info_msg = 0;
        snprintf(tt.info[3], sizeof(tt.info[3]), "%.26s", l);
    }
}

/* linht-ft8: a decode, the counts, an error */
static void ft8_line(char *l)
{
    char md[5], hms[8], text[40]; /* FT8, FT4, WSPR */
    int snr;
    float dt, fq, lev;
    unsigned tot;

    if (sscanf(l, "DEC %4s %7s %d %f %f %39[^\n]", md, hms, &snr, &dt, &fq, text) == 6) {
        if (f8.n == FT8_LINES) {
            memmove(f8.line[0], f8.line[1], sizeof(f8.line[0]) * (FT8_LINES - 1));
            f8.n--;
        }
        /* 26 characters fit on a row: the end of a long message goes */
        snprintf(f8.line[f8.n++], sizeof(f8.line[0]), "%.4s %+d %.26s", hms, snr, text);
    } else if (sscanf(l, "STAT level %f decodes %u", &lev, &tot) == 2) {
        f8.total = tot;
    } else if (!strncmp(l, "ERR ", 4)) {
        tt.info_msg = 0;
        snprintf(tt.info[3], sizeof(tt.info[3]), "%.26s", l);
    }
}

static void tetra_line(char *l)
{
    float v;

    tt.seen = now_s();
    if (tt.mode < M_COUNT && strncmp(l, "LEV ", 4)) { /* LOG, not CARI */
        char own[16];
        long f = is_tetra(tt.mode) && tt.rx_hz > 0 ? tt.rx_hz : tt.tx && tt.tx_hz > 0 ? tt.tx_hz : st.freq[tt.mode];
        if (is_tetra(tt.mode))
            snprintf(own, sizeof(own), "%ld", tt.issi);
        else
            snprintf(own, sizeof(own), "%.15s", cfg.call);
        log_feed(&lgr, modes[tt.mode].name, f, own, tt.mode == M_RADE, l, time(NULL)); /* no FM squelch rows */
    }
    if (sscanf(l, "LEV %f", &v) == 1) {
        tt.level = v;
        tt.has_lev = true;
        bars_level(v);
        return;
    }
    need_draw = true; /* a call, a level, a message: show it */
    if (tt.mode == M_REMOTE) {
        remote_line(l);
        return;
    }
    if (tt.mode == M_RS41) {
        sonde_line(l);
        return;
    }
    if (tt.mode == M_FT8) {
        ft8_line(l);
        return;
    }
    if (tt.mode == M_M17) {
        m17_line(l);
        return;
    }
    if (is_analog(tt.mode)) {
        analog_line(l);
        return;
    }
    if (sscanf(l, "STAT level %*f offset %f", &tt.offset) == 1 || !strncmp(l, "STAT", 4))
        return;
    if (!strncmp(l, "TX on", 5)) {
        tt.tx = true;
    } else if (!strncmp(l, "TX off", 6) || !strncmp(l, "RX ", 3)) {
        tt.tx = false;
        if (l[0] == 'R')
            tt.rx_hz = 0; /* a TUNE follows when it listens elsewhere */
    } else if (sscanf(l, "TUNE %ld %9s", &tt.rx_hz, tt.rx_why) == 2) {
        /* TMO: a call followed, another cell of the network */
    } else if (!strncmp(l, "SYNC ", 5)) {
        tt.locked = l[5] == '1';
    } else if (!strncmp(l, "VOICE ", 6)) {
        tt.voice = l[6] == '1';
    } else if (!strncmp(l, "CELL ", 5)) {
        snprintf(tt.info[0], sizeof(tt.info[0]), "%.18s", l + 5);
    } else if (!strncmp(l, "CHANNEL ", 8)) {
        snprintf(tt.info[0], sizeof(tt.info[0]), "%.18s", l + 8);
    } else if (!strncmp(l, "CALL ", 5)) {
        snprintf(tt.info[1], sizeof(tt.info[1]), "%.20s", l + 5);
    } else if (!strncmp(l, "TALK ", 5)) {
        snprintf(tt.info[2], sizeof(tt.info[2]), "%.20s", l + 5);
    } else if (!strncmp(l, "TEXT ", 5)) {
        long src, dst;
        int n = 0;

        /* TEXT src > dst the text */
        if (sscanf(l + 5, "%ld > %ld %n", &src, &dst, &n) == 2 && n > 0) {
            tt.info_msg = tetra_store(src, dst, l + 5 + n, false);
            snprintf(tt.info[3], sizeof(tt.info[3]), "message"); /* drawn as the envelope */
            say("message received");
            ring_want = now_s();
            msg_wake = true;
        }
    } else if (!strncmp(l, "SENT ", 5)) {
        bool ok = strstr(l, " ok") != NULL;

        if (ok && tt.sending[0])
            tetra_store(tt.issi, tt.sending_dst, tt.sending, true);
        tt.sending[0] = '\0';
        say(ok ? "message sent" : "sending failed");
    } else if (!strncmp(l, "ERR ", 4)) {
        tt.info_msg = 0;
        snprintf(tt.info[3], sizeof(tt.info[3]), "%.26s", l);
        tt.sending[0] = '\0';
    }
}

/* read what it says, notice when it ended or does not answer any more */
static void tetra_poll(void)
{
    ssize_t n;
    int s;
    char *nl;

    if (tt.pid <= 0)
        return;
    while ((n = read(tt.out, tt.buf + tt.len, sizeof(tt.buf) - 1 - tt.len)) > 0) {
        tt.len += (size_t)n;
        tt.buf[tt.len] = '\0';
        while ((nl = strchr(tt.buf, '\n'))) {
            *nl = '\0';
            tetra_line(tt.buf);
            tt.len -= (size_t)(nl + 1 - tt.buf);
            memmove(tt.buf, nl + 1, tt.len + 1);
        }
        if (tt.len == sizeof(tt.buf) - 1)
            tt.len = 0;
    }
    if (!sound_ready())
        tt.seen = now_s(); /* it waits in sound_wait */
    if (waitpid(tt.pid, &s, WNOHANG) == tt.pid) {
        rx_status = WIFEXITED(s) ? WEXITSTATUS(s) : 128 + WTERMSIG(s);
        tetra_gone();
    } else if (now_s() - tt.seen > 6) {
        kill(tt.pid, SIGKILL);
        waitpid(tt.pid, NULL, 0);
        rx_status = 254;
        tetra_gone();
        tt.info_msg = 0;
        snprintf(tt.info[3], sizeof(tt.info[3]), "no answer, stopped");
    }
}

static void tetra_stop(void)
{
    if (tt.pid > 0) {
        tetra_cmd("quit\n");
        kill(tt.pid, SIGTERM);
        for (int i = 0; i < 30 && tt.pid > 0; i++) {
            if (waitpid(tt.pid, NULL, WNOHANG) == tt.pid)
                tt.pid = 0;
            else
                usleep(100 * 1000);
        }
        if (tt.pid > 0) {
            kill(tt.pid, SIGKILL);
            waitpid(tt.pid, NULL, 0);
        }
    }
    tetra_gone();
    sonde_pos = false;
    system("systemctl start linht-zmq-proxy.service");
}

/* ---- screens --------------------------------------------------------- */

enum screen { S_MAIN, S_MODES, S_RX, S_POWER, S_SYSTEM, S_TWRITE, S_TSEND, S_TSET, S_SETUP, S_SPEC, S_GNSS,
              S_MSET, S_MEDIT, S_SATS, S_SAT, S_CAL, S_MSGS, S_MSG, S_MDEL, S_MVIA, S_FSET, S_REMOTE,
              S_FART, S_DEMO, S_LSD, S_EXTRA, S_XRUN, S_SIG, S_TONE, S_PICS, S_DSET, S_TKEYS, S_TKEY, S_TCWARN, S_MKEYS, S_MKEY,
              S_LOG, S_LOGV, S_LDEL, S_CHLIST, S_MEMNONE };

static sms_edit_t tsms;   /* TETRA text message being written */
static char tsend_to[10]; /* its destination, digits */

static enum screen scr = S_MAIN;
static int sel_main;     /* 0..11, the 4th row is below the screen */
static int sel_mode;     /* 0..M_COUNT-1 */
/*
 * The keypad lock, the padlock printed on the * key: * held 1.5 s asks, ENT
 * locks (any other key: no), and the same unlocks. While it is on, all
 * keys and PTT do nothing, in every screen and mode but Extra (the radio
 * programs get PTT only from the menu), and a key lights the display and
 * says how to unlock. The release of PTT always passes, so that a transmission that
 * runs when the lock comes ends. The file keeps it over a restart of the
 * menu (FART, the games), not over a reboot.
 */
#define LOCK_FILE "/run/linht-keylock"
#define LOCK_ASK_S 5.0 /* the question waits this long for ENT */
static bool keylock;
static double lock_ask; /* when * held asked, 0: no question */

/* Extra (apps, tests, games) is not locked: its keys work with the lock on */
static bool in_extra(void)
{
    return scr == S_EXTRA || scr == S_XRUN || scr == S_SIG || scr == S_TONE || scr == S_PICS;
}

/*
 * The speed of the chip (imx93-lpm), set by the menu alone, not by hand:
 * LD/625 (A55 at 0.9 GHz, memory at 625 MT/s, a lower voltage: 450 mW
 * instead of 618 mW while the menu waits, measured 2027-01-01) while the
 * menu waits and for the light radio modes, OD (1.7 GHz, 3733 MT/s) for the
 * heavy ones (tt.heavy), while transmitting, in Extra (tests and games), on
 * the spectrum and for the programs the menu hands over to (FART, Doom). A switch takes 6 to
 * 11 ms, the audio of a running mode keeps going.
 */
enum { LPM_OD, LPM_ND, LPM_LD, LPM_LD625 };
static int lpm_now = -1;

static void lpm_set(int m)
{
    if (m == lpm_now)
        return;
    FILE *f = fopen(LPM_MODE, "w");
    if (!f)
        return;
    fprintf(f, "%d\n", m);
    if (fclose(f) == 0)
        lpm_now = m;
}

static void lpm_update(void)
{
    /* the screens that draw all the time (the spectrum at 25 frames a
     * second, the demo at 30) need it as much as a heavy mode */
    const bool full = in_extra() || scr == S_SPEC || scr == S_DEMO || scr == S_FART ||
                      scr == S_REMOTE || key_held(K_PTT) ||
                      (tt.pid > 0 && (tt.heavy || tt.tx));
    lpm_set(full ? LPM_OD : LPM_LD625);
}

static void lock_set(bool on)
{
    keylock = on;
    key_lock(on && !in_extra());
    if (on) {
        int fd = open(LOCK_FILE, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0)
            close(fd);
    } else {
        unlink(LOCK_FILE);
    }
    say(on ? "Keys locked" : "Keys unlocked");
}

static char toast[32];
static double toast_until;
static char entry[16];   /* frequency being typed on the RX screen */
static int step_idx = 5; /* 12.5 kHz */
static const long steps[] = { 100, 500, 1000, 6250, 10000, 12500, 25000, 100000, 250000, 500000, 1000000 };
#define STEPS_N (int)(sizeof(steps) / sizeof(steps[0]))
static volatile sig_atomic_t quit;

static void say(const char *s)
{
    snprintf(toast, sizeof(toast), "%s", s);
    toast_until = now_s() + 2.0;
    need_draw = true;
}

static void header(const char *title)
{
    char clk[12], b[8];
    struct timespec now;
    struct tm tm;

    /* not time(): it can be some ms behind, and right after the start of a
     * second, when this is drawn, it would still say the one before */
    clock_gettime(CLOCK_REALTIME, &now);
    localtime_r(&now.tv_sec, &tm);
    /* with seconds in the main menu, next to a callsign of up to 8 characters */
    strftime(clk, sizeof(clk), scr == S_MAIN && strlen(title) < 9 ? "%H:%M:%S" : "%H:%M", &tm);
    rect(0, 0, W, 12, C_BAR);
    text(2, 0, C_TXT, title);
    ctext(0, C_TXT, clk);

    int bx = 158;
    /* chargerd has no estimate yet (NaN) right after its start */
    if ((chg.ok || chg.early) && !isnan(chg.soc)) {
        snprintf(b, sizeof(b), "%.0f%%", chg.soc);
        rtext(bx, 0, batt_col(chg.soc), b);
        bx -= FW * (int)strlen(b);
    } else {
        rtext(bx, 0, C_DIM, "--");
        bx -= 2 * FW;
    }
    if (keylock) { /* left of the battery, then the envelope, GNSS and MEM */
        int lx = bx - 3 - ICON_LOCK_W;
        icon_draw(&icon_lock[0][0], ICON_LOCK_W, ICON_LOCK_H, lx, 1, C_WARN); /* yellow, as in FART */
        bx = lx;
    }
    if (msg_unread > 0) { /* left of the battery, the GNSS icon left of it */
        int ex = bx - 3 - 9;
        for (int r = 0; r < 7; r++)
            for (int c = 0; c < 9; c++)
                if (env_icon[r][c] == '#')
                    DrawPixel(ex + c, 3 + r, C_TXT); /* white, as the title and the clock */
        bx = ex;
    }
    /* no icon while GNSS is off: in the settings (gnssd reports "on" for
     * a moment after its start, until the receiver is in standby), in
     * standby, or off */
    if (cfg.gnss_on && gns.ok && strcmp(gns.power, "standby") && strcmp(gns.power, "off")) {
        Color sc = gnss_fix() ? C_OK : C_WARN;
        int sx = bx - 3 - ICON_PIN_W;
        icon_draw(&icon_pin[0][0], ICON_PIN_W, ICON_PIN_H, sx, 1, sc);
        bx = sx;
    }
    /* MEM: a white M on the selection blue, one pixel of blue around it */
    if (mem.on && (scr == S_RX || scr == S_CHLIST)) {
        const unsigned char *g = fu_font6x12['M' - FU_FONT_FIRST];
        int r0 = 12, r1 = -1, c0 = 6, c1 = -1;
        for (int r = 0; r < FU_FONT_H; r++)
            for (int c = 0; c < FU_FONT_W; c++)
                if (g[r] & (0x80 >> c)) {
                    r0 = r < r0 ? r : r0, r1 = r > r1 ? r : r1;
                    c0 = c < c0 ? c : c0, c1 = c > c1 ? c : c1;
                }
        int bw = c1 - c0 + 3, bh = r1 - r0 + 3, x0 = bx - 3 - bw, y0 = (12 - bh) / 2;
        rect(x0, y0, bw, bh, C_SEL);
        for (int r = r0; r <= r1; r++)
            for (int c = c0; c <= c1; c++)
                if (g[r] & (0x80 >> c))
                    DrawPixel(x0 + 1 + c - c0, y0 + 1 + r - r0, C_TXT);
    }
}

/* the bottom line of a mode window: a new message as the envelope and a
 * hint, not its text (that is in MSG), else what info[3] says */
static void info_line(int y)
{
    if (tt.info_msg && tt.info[3][0]) {
        for (int r = 0; r < 7; r++)
            for (int c = 0; c < 9; c++)
                if (env_icon[r][c] == '#')
                    DrawPixel(2 + c, y + 3 + r, C_WARN);
        text(2 + 12, y, C_WARN, "new message, ENT read");
        return;
    }
    text(2, y, C_WARN, tt.info[3]);
}

static void footer(const char *hint, const char *right)
{
    rect(0, 116, W, 12, C_BAR);
    if (toast[0] && now_s() < toast_until)
        text(2, 116, C_WARN, toast);
    else
        text(2, 116, C_DIM, hint);
    if (right)
        rtext(158, 116, C_DIM, right);
}

static void kv(int row, bool selected, const char *label, Color vc, const char *fmt, ...)
{
    char v[40];
    va_list ap;
    int y = 14 + 12 * row;

    va_start(ap, fmt);
    vsnprintf(v, sizeof(v), fmt, ap);
    va_end(ap);
    if (selected)
        rect(0, y - 1, W, 12, C_SEL);
    text(2, y, selected ? C_TXT : C_DIM, label);
    rtext(158, y, selected ? C_TXT : vc, v);
}

/* main menu: 3 x 3 cells */
static void cell_status(int i, char *s, size_t n, Color *c)
{
    *c = C_DIM;
    snprintf(s, n, "later");
    switch (i) {
    case 0:
        snprintf(s, n, "%s", modes[st.mode].tile);
        *c = C_VAL;
        break;
    case 1:
        snprintf(s, n, "%s", access(FART_BIN, X_OK) == 0 ? "off" : "n/a");
        break;
    case 2:
        if (msg_unread > 0) {
            snprintf(s, n, "%d new", msg_unread > 999 ? 999 : msg_unread);
            *c = C_WARN;
        } else {
            snprintf(s, n, "%s", msg_unread == 0 ? "no new" : "--");
        }
        break;
    case 3:
        if (!gns.ok) {
            snprintf(s, n, "--");
        } else if (!strcmp(gns.power, "standby")) {
            snprintf(s, n, "off");
        } else if (gnss_fix()) {
            snprintf(s, n, "%.0f sats", gns.used);
            *c = C_OK;
        } else if (!strcmp(gns.ant, "OPEN")) {
            snprintf(s, n, "no ant");
            *c = C_WARN;
        } else {
            snprintf(s, n, "no fix");
            *c = C_WARN;
        }
        break;
    case 4:
        snprintf(s, n, "%d.%03d", (int)(st.f_spec / 1000000 % 1000), (int)(st.f_spec / 1000 % 1000));
        *c = C_VAL;
        break;
    case 6: /* the calibration of Setup > Calibration: 1 TX DC, 2 RX DC, 5 IQ */
        if (cfg.tx_cal_ok && cfg.rx_dc[0] && cfg.iq_rx[0] && cfg.iq_tx[0]) {
            snprintf(s, n, "CAL OK");
            *c = C_OK;
        } else {
            snprintf(s, n, "no CAL");
            *c = C_WARN;
        }
        break;
    case 7:
        /* a nightly is 261217104016Z-dev: its first digits say nothing */
        if (strstr(image_version(), "-dev"))
            snprintf(s, n, "dev");
        else
            snprintf(s, n, "%.8s", image_version());
        *c = C_VAL;
        break;
    case 8:
        if ((chg.ok || chg.early) && !isnan(chg.soc)) {
            snprintf(s, n, "%.0f%%", chg.soc);
            *c = batt_col(chg.soc);
        } else {
            snprintf(s, n, "--");
        }
        break;
    case 9:
        snprintf(s, n, "passes");
        *c = C_DIM;
        break;
    case 10:
        snprintf(s, n, "enable");
        *c = C_VAL;
        break;
    case 5: { /* LOG: the rows of today, looked up every 10 s */
        static double at = -100;
        static int today = -1;
        if (now_s() - at > 10) {
            time_t t = time(NULL);
            struct tm m;
            localtime_r(&t, &m);
            m.tm_hour = m.tm_min = m.tm_sec = 0;
            today = log_count_since(NULL, mktime(&m));
            at = now_s();
        }
        if (today >= 0) {
            snprintf(s, n, "%d today", today < 99999 ? today : 99999);
            *c = today ? C_VAL : C_DIM;
        } else
            snprintf(s, n, "empty");
        break;
    }
    case 11:
        snprintf(s, n, "apps");
        break;
    default:
        break;
    }
}

#define CELLS 12
static const char *cell_name[CELLS] = { "RADIO", "FART", "MSG", "GNSS", "SPECTR",
                                        "LOG", "SETUP", "SYSTEM", "POWER",
                                        "SATS", "CARI", "EXTRA" };
static const char *const cell_key[CELLS] = { "1", "2", "3", "4", "5", "6", "7", "8", "9",
                                             "*", "0", "#" };

static void draw_main(void)
{
    static const int xs[4] = { 0, 53, 106, 160 };
    static const int ys[4] = { 12, 46, 80, 116 };
    /* three rows at a time: the 4th scrolls in when it is selected */
    int top = sel_main / 3 == 3 ? 1 : 0;

    header(cfg.call);
    for (int i = top * 3; i < top * 3 + 9; i++) {
        int r = i / 3 - top, c = i % 3;
        int x0 = xs[c], x1 = xs[c + 1], y0 = ys[r], y1 = ys[r + 1];
        char s[16];
        Color sc;

        if (i == sel_main)
            rect(x0, y0, x1 - x0, y1 - y0, C_SEL);
        int tx = x0 + 3, ty = y0 + (y1 - y0 - 24) / 2;
        text(tx, ty, C_WARN, cell_key[i]);
        text(tx + 2 * FW, ty, C_TXT, cell_name[i]);
        s[0] = '\0';
        sc = C_DIM;
        cell_status(i, s, sizeof(s), &sc);
        text(tx, ty + 12, sc, s);
    }
    for (int k = 1; k < 3; k++) {
        rect(xs[k], 12, 1, 104, C_BAR);
        rect(0, ys[k], W, 1, C_BAR);
    }
    footer(top ? "ENT select  \u25b2 more" : "ENT select  \u25bc more", NULL);
}

static void start_mode(int m);

/* GNSS: what linht-gnssd knows, read once a second while this is open */
static void draw_gnss(void)
{
    char a[24];

    header("GNSS");
    if (!gns.ok) {
        kv(0, false, "Receiver", C_BAD, "no linht-gnssd");
        footer("ESC back", NULL);
        return;
    }
    if (!strcmp(gns.power, "standby")) {
        kv(0, false, "Receiver", C_DIM, "off");
        text(2, 14 + 12 * 2, C_DIM, "Turn it on in Setup.");
        footer("ESC back", NULL);
        return;
    }
    bool fix = gnss_fix();
    /* the time of day of the ISO 8601 UTC, "2026-12-05T08:12:34Z" */
    const char *tp = strchr(gns.utc, 'T');
    kv(0, false, "Fix", fix ? C_OK : C_WARN, "%s  %.8s", gns.fix, tp ? tp + 1 : "--");
    if (fix && !isnan(gns.lat)) {
        kv(1, false, "Latitude", C_VAL, "%.5f %c", fabs(gns.lat), gns.lat < 0 ? 'S' : 'N');
        kv(2, false, "Longitude", C_VAL, "%.5f %c", fabs(gns.lon), gns.lon < 0 ? 'W' : 'E');
    } else {
        kv(1, false, "Latitude", C_DIM, "--");
        kv(2, false, "Longitude", C_DIM, "--");
    }
    if (fix && !isnan(gns.alt))
        kv(3, false, "Altitude", C_VAL, "%.0f m", gns.alt);
    else
        kv(3, false, "Altitude", C_DIM, "--");
    if (fix && !isnan(gns.speed)) {
        if (isnan(gns.course))
            snprintf(a, sizeof(a), "%.1f km/h", gns.speed * 3.6);
        else
            snprintf(a, sizeof(a), "%.1f km/h %03.0f", gns.speed * 3.6, gns.course);
        kv(4, false, "Speed", C_VAL, "%s", a);
    } else {
        kv(4, false, "Speed", C_DIM, "--");
    }
    kv(5, false, "Satellites", C_VAL, "%.0f / %.0f", gns.used, gns.inview);
    if (isnan(gns.hdop))
        snprintf(a, sizeof(a), "--");
    else
        snprintf(a, sizeof(a), "%.1f", gns.hdop);
    if (isnan(gns.cno))
        kv(6, false, "HDOP, C/N0", C_VAL, "%s  --", a);
    else
        kv(6, false, "HDOP, C/N0", C_VAL, "%s  %.0f", a, gns.cno);
    kv(7, false, "Antenna", !strcmp(gns.ant, "OPEN") || !strcmp(gns.ant, "SHORT") ? C_WARN : C_VAL,
       "%s", gns.ant[0] ? gns.ant : "--");
    footer("ESC back", NULL);
}

/*
 * SPECTRUM: the receive spectrum around st.f_spec. The menu takes the
 * SX1255 as for FM and SSB (zmq_proxy stopped, receive only), the span is
 * its sample rate. A curve on top, a waterfall below, the scale follows the
 * noise floor. spectrum.c reads and transforms the samples.
 */
static const struct {
    sx1255_rate_t rate;
    long hz;
    const char *name;
} spans[] = {
    { SX1255_RATE_500K, 500000, "500k" },
    { SX1255_RATE_250K, 250000, "250k" },
    { SX1255_RATE_125K, 125000, "125k" },
};
#define SP_Y 26  /* the drawing area, below line 1 */
#define SP_H 88
#define WF_ROWS SP_H /* waterfall history, the full height */
#define SPEC_DIVS 5 /* divisions of the scale, 10 dB each */
#define SPEC_RANGE (10.0f * SPEC_DIVS) /* dB of the waterfall's colours */
#define SPEC_BACK_S 2.0 /* that long without a strong signal: back to 10 dB */
static int span_idx;
static float spec_db[SPEC_W], spec_floor;
/* the bottom of the scale, a multiple of 10 dB: it moves in whole steps and
 * only when the noise floor leaves its band, so that the grid stays still */
static float spec_lo;
static bool spec_have;
/* the curve's dB per division: 15 while a signal is higher than 10 shows */
static int spec_div = 10;
static double spec_div_t; /* the last time 15 was needed */
static uint8_t wf[WF_ROWS][SPEC_W];
static int spec_view; /* # key: 0 both, 1 the curve only, 2 the waterfall only */
static char spec_entry[16];
static bool spec_on;       /* the samples are being read */
static double spec_try;    /* the next attempt while they are not */

static void spec_begin(void)
{
    spec_on = sound_ready() && spec_start(span_idx) == 0;
    spec_try = now_s() + 0.2;
}

static void spec_restart(void)
{
    spec_stop();
    rf_rx_config(st.f_spec, spans[span_idx].rate);
    rx_agc_reapply(&agc);
    spec_have = false;
    spec_begin();
}

static void spec_open(void)
{
    if (rf_rx_open(st.f_spec) != 0) {
        rf_close();
        say("no receiver");
        return;
    }
    memset(wf, 0, sizeof(wf));
    spec_entry[0] = '\0';
    spec_restart();
    scr = S_SPEC;
}

static void spec_close(void)
{
    spec_stop();
    rf_close();
    save_state();
    scr = S_MAIN;
}

static void spec_tune(long hz)
{
    if (hz < F_MIN || hz > F_MAX) {
        say("356-512 MHz only");
        return;
    }
    st.f_spec = hz;
    sx_tune(hz);
}

static void keys_spec(enum key k)
{
    size_t n = strlen(spec_entry);

    if (n) { /* a frequency being typed, as on the radio screen */
        if (k >= K_0 && k <= K_9 && n < 10) {
            spec_entry[n] = (char)('0' + (k - K_0));
            spec_entry[n + 1] = '\0';
        } else if (k == K_STAR && !strchr(spec_entry, '.') && n < 10) {
            spec_entry[n] = '.';
            spec_entry[n + 1] = '\0';
        } else if (k == K_LEFT) {
            spec_entry[n - 1] = '\0';
        } else if (k == K_ESC) {
            spec_entry[0] = '\0';
        } else if (k == K_ENT) {
            double mhz = atof(spec_entry);
            if (!strchr(spec_entry, '.') && mhz >= 1000) /* typed in kHz */
                mhz /= 1000.0;
            spec_tune(llround(mhz * 1e6));
            spec_entry[0] = '\0';
        }
        return;
    }
    switch (k) {
    case K_UP: spec_tune(st.f_spec + steps[step_idx]); break;
    case K_DOWN: spec_tune(st.f_spec - steps[step_idx]); break;
    case K_LEFT: if (step_idx > 0) step_idx--; break;
    case K_RIGHT: if (step_idx < STEPS_N - 1) step_idx++; break;
    case K_STAR:
        span_idx = (span_idx + 1) % (int)(sizeof(spans) / sizeof(spans[0]));
        spec_restart();
        break;
    case K_HASH: spec_view = (spec_view + 1) % 3; break;
    case K_ESC: spec_close(); break;
    default:
        if (k >= K_0 && k <= K_9) {
            spec_entry[0] = (char)('0' + (k - K_0));
            spec_entry[1] = '\0';
        }
        break;
    }
}

static int cmp_float(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

/* waterfall colours: black, blue, cyan, yellow, red */
static Color wf_color(int v)
{
    static const Color p[5] = { { 0, 0, 0, 255 }, { 0, 0, 200, 255 }, { 0, 220, 255, 255 },
                                { 255, 230, 0, 255 }, { 255, 30, 0, 255 } };
    float x = v / 64.0f;
    int i = x >= 4 ? 3 : (int)x;
    float f = x - i;
    return (Color){ (unsigned char)(p[i].r + f * (p[i + 1].r - p[i].r)),
                    (unsigned char)(p[i].g + f * (p[i + 1].g - p[i].g)),
                    (unsigned char)(p[i].b + f * (p[i + 1].b - p[i].b)), 255 };
}

static void draw_spec(void)
{
    char t[32];
    /* the curve and the waterfall: together, or one of them on the full height */
    int gr_h = spec_view == 0 ? 44 : spec_view == 1 ? SP_H : 0;
    int gr_y = SP_Y, wf_y = SP_Y + (gr_h ? gr_h + 1 : 0), wf_h = SP_Y + SP_H - wf_y;

    header("SPECTRUM");
    if (!spec_on)
        text(2, SP_Y + SP_H / 2 - 6, C_WARN, sound_ready() ? "receiver busy" : "receiver starting...");
    if (spec_take(spec_db)) {
        float sorted[SPEC_W];
        /* the level at the input: the AGC's reduction added back */
        for (int c = 0; c < SPEC_W; c++)
            spec_db[c] += rx_agc_reduction(&agc);
        memcpy(sorted, spec_db, sizeof(sorted));
        qsort(sorted, SPEC_W, sizeof(float), cmp_float);
        float med = sorted[SPEC_W / 2];
        spec_floor = spec_have ? 0.9f * spec_floor + 0.1f * med : med;
        float want = floorf((spec_floor - 3) / 10) * 10;
        if (!spec_have || spec_floor < spec_lo + 1 || spec_floor > spec_lo + 16)
            spec_lo = want;
        spec_have = true;
        float top = sorted[SPEC_W - 1] - spec_lo;
        if (top > SPEC_RANGE || (spec_div > 10 && top > SPEC_RANGE - 3)) {
            spec_div = 15;
            spec_div_t = GetTime();
        } else if (GetTime() - spec_div_t > SPEC_BACK_S) {
            spec_div = 10;
        }
        memmove(wf[1], wf[0], sizeof(wf) - sizeof(wf[0]));
        for (int c = 0; c < SPEC_W; c++) {
            float v = (spec_db[c] - spec_lo) / SPEC_RANGE * 255;
            wf[0][c] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
        }
    }
    if (spec_entry[0]) {
        snprintf(t, sizeof(t), "%s_", spec_entry);
        text(2, 14, C_WARN, t);
    } else {
        snprintf(t, sizeof(t), "%ld.%04ld %s", st.f_spec / 1000000, st.f_spec / 100 % 10000,
                 spans[span_idx].name);
        text(2, 14, C_VAL, t);
        /* the grid lines of the curve: 10 or 15 dB apart */
        snprintf(t, sizeof(t), "%ddB/", spec_div);
        rtext(158, 14, spec_div > 10 ? C_WARN : C_DIM, t);
        if (rx_agc_reduction(&agc) > 0) {
            snprintf(t, sizeof(t), "AGC-%.0f", rx_agc_reduction(&agc));
            rtext(158 - 6 * FW, 14, C_WARN, t);
        }
    }
    if (spec_have) {
        /* grid: every division of the scale, dotted */
        for (int v = 1; gr_h && v < SPEC_DIVS; v++) {
            int y = gr_y + gr_h - v * gr_h / SPEC_DIVS;
            for (int x = 0; x < SPEC_W; x += 3)
                DrawPixel(x, y, C_GRID);
        }
        /* the curve, column to column */
        int prev = 0;
        for (int c = 0; gr_h && c < SPEC_W; c++) {
            float h = (spec_db[c] - spec_lo) / (spec_div * SPEC_DIVS) * gr_h;
            int y = gr_y + gr_h - (h < 0 ? 0 : h > gr_h ? gr_h : (int)h);
            if (c)
                DrawLine(c - 1, prev, c, y, C_VAL);
            prev = y;
        }
    }
    /* grid: a quarter, the middle and three quarters of the span */
    for (int q = 1; q <= 3; q++)
        for (int y = SP_Y; y < SP_Y + SP_H; y += 3)
            DrawPixel(q * SPEC_W / 4, y, C_GRID);
    if (wf_h > 0) {
        /* one texture for the waterfall, not a quad per pixel: the software
         * renderer spends its time on the quads */
        static Texture2D wf_tex;
        static Color wf_px[WF_ROWS][SPEC_W], wf_lut[256];
        if (!wf_tex.id) {
            Image im = GenImageColor(SPEC_W, WF_ROWS, BLANK);
            wf_tex = LoadTextureFromImage(im);
            UnloadImage(im);
            SetTextureFilter(wf_tex, TEXTURE_FILTER_POINT);
            for (int v = 1; v < 256; v++)
                wf_lut[v] = wf_color(v);
            wf_lut[0] = BLANK; /* nothing there: the grid shows through */
        }
        for (int r = 0; r < wf_h; r++)
            for (int c = 0; c < SPEC_W; c++)
                wf_px[r][c] = wf_lut[wf[r][c]];
        UpdateTexture(wf_tex, wf_px);
        DrawTextureRec(wf_tex, (Rectangle){ 0, 0, SPEC_W, (float)wf_h }, (Vector2){ 0, (float)wf_y }, WHITE);
    }
    /* the step of up and down */
    long sp = steps[step_idx];
    if (sp >= 1000000)
        snprintf(t, sizeof(t), "%ldM", sp / 1000000);
    else if (sp >= 1000 && sp % 100)
        snprintf(t, sizeof(t), "%.2fk", sp / 1000.0);
    else if (sp >= 1000 && sp % 1000)
        snprintf(t, sizeof(t), "%.1fk", sp / 1000.0);
    else if (sp >= 1000)
        snprintf(t, sizeof(t), "%ldk", sp / 1000);
    else
        snprintf(t, sizeof(t), "%ld", sp);
    footer(spec_entry[0] ? "* .  ENT tune  ESC cancel" : "*span #view " AR_LR "step", spec_entry[0] ? NULL : t);
}

/*
 * SETUP: settings of the LinHT, saved in settings.yaml on ESC and applied
 * at once. GNSS goes to linht-gnssd (Wake, Standby), which reads the same
 * setting at its start.
 */
enum { SU_CALL, SU_DMR, SU_DISP, SU_DBRIGHT, SU_KBD, SU_BRIGHT, SU_RXL, SU_RING, SU_AGC, SU_GNSS, SU_TSYNC, SU_CLOCK,
       SU_TZ,
       SU_QTH, SU_ALT, SU_CAL, SU_N };
static const int su_disp[] = { 0, 10, 15, 30, 60, 120, 300 };
static const int su_bright[] = { 32, 64, 128, 192, 255 };      /* the keypad */
static const int su_dbright[] = { 13, 26, 64, 128, 192, 255 }; /* the display: 5 % and 10 % too */
#define SU_DBRIGHT_N (int)(sizeof(su_dbright) / sizeof(su_dbright[0]))

static struct {
    bool gnss, kbd, agc;
    bool rxl, rxl0;              /* light on reception */
    int disp, bright; /* indices into su_disp, su_bright */
    bool gnss0, kbd0, agc0;
    int disp0, bright0;
    int sel;
    bool tsync, tsync0;          /* the clock and RTC set from GNSS (gnss: time_sync) */
    char ppm_entry[12];          /* a number being typed (altitude, DMR ID) */
    char call[10], call0[10];    /* the station's callsign */
    long dmr, dmr0;              /* DMR ID, 0: not set */
    char loc[10], loc0[10];      /* QTH locator */
    int dbright, dbright0;       /* display brightness, index into su_dbright */
    char zone[64], zone0[64];    /* time zone: a region of /usr/share/zoneinfo */
    int tz_min;                  /* its offset now, minutes */
    int alt, alt0;               /* QTH altitude, m */
    int ring, ring0, ring_n;     /* the ringtone, index into ring_name */
    char ring_name[RING_MAX + 1][RING_NAME];
} su;

static void qth_edit(void);  /* the locator in the text editor, below */
static void call_edit(void); /* the callsign */
static bool mset_key(const char *opt);

/* Maidenhead locator of 4, 6 or 8 characters */
static bool loc_valid(const char *l)
{
    size_t n = strlen(l);

    if (n != 4 && n != 6 && n != 8)
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = (char)toupper((unsigned char)l[i]);
        bool ok = (i < 2) ? (c >= 'A' && c <= 'R') : (i % 4 == 2 || i % 4 == 3) && i < 4 ? isdigit((unsigned char)c) :
                  i < 6 ? (c >= 'A' && c <= 'X') : isdigit((unsigned char)c);
        if (!ok)
            return false;
    }
    return true;
}

/* the centre of the locator's square */
static void loc_to_ll(const char *l, double *lat, double *lon)
{
    size_t n = strlen(l);
    double lo = (toupper((unsigned char)l[0]) - 'A') * 20.0 - 180, la = (toupper((unsigned char)l[1]) - 'A') * 10.0 - 90;
    double wlo = 20, wla = 10;

    lo += (l[2] - '0') * 2.0, la += (l[3] - '0') * 1.0, wlo = 2, wla = 1;
    if (n >= 6) {
        lo += (toupper((unsigned char)l[4]) - 'A') * (2.0 / 24), la += (toupper((unsigned char)l[5]) - 'A') * (1.0 / 24);
        wlo = 2.0 / 24, wla = 1.0 / 24;
    }
    if (n >= 8) {
        lo += (l[6] - '0') * (2.0 / 240), la += (l[7] - '0') * (1.0 / 240);
        wlo = 2.0 / 240, wla = 1.0 / 240;
    }
    *lon = lo + wlo / 2;
    *lat = la + wla / 2;
}

static int su_nearest(const int *v, int n, int x)
{
    int best = 0;
    for (int i = 1; i < n; i++)
        if (abs(v[i] - x) < abs(v[best] - x))
            best = i;
    return best;
}

static int clock_res; /* Time from network. 1: it was set, -1: no answer, until Setup is opened again */

static void setup_open(void)
{
    char *t = read_file(SETTINGS_FILE), v[16];
    char *g = t ? yaml_block(t, "gnss") : NULL;
    char *d = t ? yaml_block(t, "display") : NULL;
    char *k = t ? yaml_block(t, "keyboard") : NULL;

    snprintf(su.call, sizeof(su.call), "%.9s", cfg.call);
    memcpy(su.call0, su.call, sizeof(su.call));
    /* older settings have the DMR ID only as the ISSI */
    tetra_ident_load();
    su.dmr = su.dmr0 = tid.dmr ? tid.dmr : tid.v[TI_ISSI];
    su.gnss = g && yaml_first(g, "enabled", v, sizeof(v)) && !strcmp(v, "true");
    /* on unless switched off, as linht-gnssd reads it */
    su.tsync = su.tsync0 = !(g && yaml_first(g, "time_sync", v, sizeof(v)) && strcmp(v, "true"));
    su.disp = su_nearest(su_disp, 7, (int)yaml_num(d, "timeout", 15));
    su.kbd = !(k && yaml_first(k, "backlight", v, sizeof(v)) && !strcmp(v, "false"));
    su.bright = su_nearest(su_bright, 5, (int)yaml_num(k, "brightness", 255));
    {
        char *r = t ? yaml_block(t, "rf") : NULL, *q = t ? yaml_block(t, "qth") : NULL;
        su.ppm_entry[0] = '\0';
        su.loc[0] = '\0';
        if (q && yaml_first(q, "locator", v, sizeof(v)))
            snprintf(su.loc, sizeof(su.loc), "%.8s", v);
        memcpy(su.loc0, su.loc, sizeof(su.loc));
        su.alt = su.alt0 = (int)lround(yaml_num(q, "alt", 0));
        su.dbright = su.dbright0 = su_nearest(su_dbright, SU_DBRIGHT_N, (int)yaml_num(d, "brightness", 255));
        tz_of(t, su.zone, sizeof(su.zone));
        memcpy(su.zone0, su.zone, sizeof(su.zone));
        su.tz_min = tz_offset(su.zone);
        free(r);
        free(q);
    }
    su.agc = agc.enabled;
    su.agc0 = su.agc;
    su.rxl = su.rxl0 = cfg.rx_light;
    snprintf(su.ring_name[0], RING_NAME, "off");
    su.ring_n = 1 + ring_list(su.ring_name + 1, RING_MAX);
    su.ring = 0; /* a file that is gone: no sound, and Setup says so */
    for (int i = 1; i < su.ring_n; i++)
        if (!strcmp(su.ring_name[i], cfg.ring))
            su.ring = i;
    su.ring0 = su.ring;
    su.gnss0 = su.gnss;
    su.disp0 = su.disp;
    su.kbd0 = su.kbd;
    su.bright0 = su.bright;
    su.sel = 0;
    clock_res = 0;
    free(g);
    free(d);
    free(k);
    free(t);
    scr = S_SETUP;
}

/* time sync of linht-gnssd on or off, and when on a sync at once (if it
 * has a stable GNSS time), without waiting for the answers */
static void gnss_time_sync(bool on)
{
    if (!bus && sd_bus_open_system(&bus) < 0)
        return;
    sd_bus_call_method_async(bus, NULL, GNS, "SetTimeSync", NULL, NULL, "b", (int)on);
    if (on)
        sd_bus_call_method_async(bus, NULL, GNS, "SyncTimeNow", NULL, NULL, "");
    sd_bus_flush(bus);
}

/* Wake or Standby of linht-gnssd, without waiting for its answer */
static void gnss_power(bool on)
{
    if (!bus && sd_bus_open_system(&bus) < 0)
        return;
    sd_bus_call_method_async(bus, NULL, GNS, on ? "Wake" : "Standby", NULL, NULL, "");
    sd_bus_flush(bus);
}

static void setup_save(void)
{
    char v[16];
    bool ok = true;

    if (strcmp(su.call, su.call0)) {
        snprintf(v, sizeof(v), "\"%s\"", su.call);
        if (yaml_set("settings", "callsign", v,
                     "#station callsign, for all modes, up to 9 characters") == 0) {
            snprintf(cfg.call, sizeof(cfg.call), "%s", su.call);
            mset_key("-U"); /* the own M17 key under the new callsign, if there is one */
        } else {
            ok = false;
        }
    }
    if (su.dmr != su.dmr0) {
        snprintf(v, sizeof(v), "%ld", su.dmr);
        ok &= yaml_set("settings", "dmr_id", v, "#DMR ID, 0: not set") == 0;
        /* an ISSI that was the DMR ID follows it, another one stays */
        if (ok && tid.v[TI_ISSI] && tid.v[TI_ISSI] == su.dmr0)
            ok &= yaml_set("settings", ti[TI_ISSI].key, "0", ti[TI_ISSI].comment) == 0;
        tetra_ident_load();
    }
    if (su.gnss != su.gnss0) {
        ok &= yaml_set_sub("gnss", "enabled", su.gnss ? "true" : "false",
                           "#GNSS receiver on, false keeps it in standby") == 0;
        gnss_power(su.gnss);
        cfg.gnss_on = su.gnss;
    }
    if (su.disp != su.disp0) {
        snprintf(v, sizeof(v), "%d", su_disp[su.disp]);
        ok &= yaml_set_sub("display", "timeout", v, "#seconds before auto-off") == 0;
        cfg.disp_timeout = su_disp[su.disp];
    }
    if (su.rxl != su.rxl0) {
        ok &= yaml_set_sub("display", "on_rx", su.rxl ? "true" : "false",
                           "#light on while receiving, display and keypad as enabled") == 0;
        cfg.rx_light = su.rxl;
    }
    if (su.ring != su.ring0) {
        snprintf(v, sizeof(v), "\"%s\"", su.ring_name[su.ring]);
        ok &= yaml_set_sub("sms", "ringtone", v, "#off, or a name as in Setup") == 0;
        snprintf(cfg.ring, sizeof(cfg.ring), "%s", su.ring_name[su.ring]);
    }
    if (su.kbd != su.kbd0)
        ok &= yaml_set_sub("keyboard", "backlight", su.kbd ? "true" : "false", "#keypad light") == 0;
    if (su.bright != su.bright0) {
        snprintf(v, sizeof(v), "%d", su_bright[su.bright]);
        ok &= yaml_set_sub("keyboard", "brightness", v, "#0..255") == 0;
    }
    if (su.agc != su.agc0) {
        ok &= yaml_set_sub("rx_agc", "enabled", su.agc ? "true" : "false",
                           "#receive AGC, false keeps the gains above") == 0;
        /* off: back to the gains of the settings */
        agc.enabled = true;
        if (rf_open)
            rx_agc_set(&agc, 0);
        else
            agc.i = 0;
        agc.enabled = su.agc;
    }
    if (su.tsync != su.tsync0) {
        ok &= yaml_set_sub("gnss", "time_sync", su.tsync ? "true" : "false",
                           "#set the clock and the RTC from GNSS") == 0;
        gnss_time_sync(su.tsync);
    }
    if (su.dbright != su.dbright0) {
        snprintf(v, sizeof(v), "%d", su_dbright[su.dbright]);
        ok &= yaml_set_sub("display", "brightness", v, "#0..255") == 0;
    }
    if (su.alt != su.alt0) {
        snprintf(v, sizeof(v), "%d", su.alt);
        ok &= yaml_set_sub("qth", "alt", v, "#observer altitude, metres") == 0;
    }
    if (strcmp(su.zone, su.zone0)) {
        snprintf(v, sizeof(v), "%.2f", su.tz_min / 60.0);
        if (v[strlen(v) - 1] == '0') /* 2.0, 5.5, 5.75 */
            v[strlen(v) - 1] = '\0';
        ok &= yaml_set("settings", "timezone_name", su.zone, "#region of /usr/share/zoneinfo, Setup shows its offset") == 0;
        ok &= yaml_set("settings", "timezone", v, "#UTC-referenced timezone offset, hours") == 0;
        ok &= tz_apply(su.zone); /* the system and the clock in the header */
    }
    if (strcmp(su.loc, su.loc0)) {
        double lat = 0, lon = 0;
        char q[16];
        if (su.loc[0])
            loc_to_ll(su.loc, &lat, &lon);
        snprintf(q, sizeof(q), "\"%s\"", su.loc);
        ok &= yaml_set_sub("qth", "locator", q, "#Maidenhead locator, sets lat and lon") == 0;
        snprintf(v, sizeof(v), "%.5f", lat);
        ok &= yaml_set_sub("qth", "lat", v, "#observer latitude for SATS without a GNSS fix, degrees north") == 0;
        snprintf(v, sizeof(v), "%.5f", lon);
        ok &= yaml_set_sub("qth", "lon", v, "#observer longitude, degrees east (0.0 0.0: not set)") == 0;
    }
    kbd_backlight_config(su.kbd, su_bright[su.bright]);
    lcd_backlight(true); /* the keypad with its new brightness */
    lcd_backlight_config(su_dbright[su.dbright]);
    lcd_backlight(true);
    if (su.gnss != su.gnss0 || su.disp != su.disp0 || su.kbd != su.kbd0 || su.bright != su.bright0 ||
        su.agc != su.agc0 || su.rxl != su.rxl0 || su.tsync != su.tsync0 || strcmp(su.loc, su.loc0) ||
        strcmp(su.call, su.call0) || su.dmr != su.dmr0 ||
        su.dbright != su.dbright0 || su.alt != su.alt0 || strcmp(su.zone, su.zone0))
        say(ok ? "saved" : "saving failed");
}

/* the time from the network over USB, when the PC shares its own: linht-clock
 * asks a time server, sets the clock and the RTC, and says what it did */
static FILE *clock_p;

static void clock_ask(void)
{
    if (clock_p)
        return;
    clock_p = popen("exec linht-clock ntp 2>/dev/null", "re");
    if (clock_p)
        fcntl(fileno(clock_p), F_SETFL, O_NONBLOCK);
    else
        say("linht-clock is missing");
}

static void clock_poll(void)
{
    char b[96], t[40];
    double ahead;

    if (!clock_p)
        return;
    const ssize_t n = read(fileno(clock_p), b, sizeof(b) - 1);
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    b[n > 0 ? n : 0] = '\0';
    pclose(clock_p);
    clock_p = NULL;
    if (n > 0 && sscanf(b, "%*s %lf s set", &ahead) == 1) {
        snprintf(t, sizeof(t), fabs(ahead) < 100 ? "clock set, was %+.2f s" : "clock set", ahead);
        clock_res = 1;
        say(t);
    } else {
        clock_res = -1;
        say("no time server");
    }
}

static void keys_setup(enum key k)
{
    int d = k == K_RIGHT ? 1 : k == K_LEFT ? -1 : 0;
    size_t pe = strlen(su.ppm_entry);

    /* the DMR ID typed: digits only, 0 is none */
    if (su.sel == SU_DMR && (pe || (k >= K_0 && k <= K_9))) {
        if (k >= K_0 && k <= K_9 && pe < 8) {
            su.ppm_entry[pe] = (char)('0' + (k - K_0));
            su.ppm_entry[pe + 1] = '\0';
        } else if (k == K_LEFT) {
            su.ppm_entry[pe - 1] = '\0';
        } else if (k == K_ESC) {
            su.ppm_entry[0] = '\0';
        } else if (k == K_ENT) {
            long x = atol(su.ppm_entry);
            if (x <= DMR_ID_MAX)
                su.dmr = x;
            else
                say("not a DMR ID");
            su.ppm_entry[0] = '\0';
        }
        return;
    }
    /* a number typed (the altitude): digits, * the point, # the sign */
    if (su.sel == SU_ALT && (pe || (k >= K_0 && k <= K_9) || k == K_ENT)) {
        if (k >= K_0 && k <= K_9 && pe < 8) {
            su.ppm_entry[pe] = (char)('0' + (k - K_0));
            su.ppm_entry[pe + 1] = '\0';
        } else if (k == K_STAR && !strchr(su.ppm_entry, '.') && pe < 8) {
            su.ppm_entry[pe] = '.';
            su.ppm_entry[pe + 1] = '\0';
        } else if (k == K_HASH) {
            if (su.ppm_entry[0] == '-')
                memmove(su.ppm_entry, su.ppm_entry + 1, pe);
            else if (pe < 8) {
                memmove(su.ppm_entry + 1, su.ppm_entry, pe + 1);
                su.ppm_entry[0] = '-';
            }
        } else if (k == K_LEFT && pe) {
            su.ppm_entry[pe - 1] = '\0';
        } else if (k == K_ESC) {
            su.ppm_entry[0] = '\0';
        } else if (k == K_ENT && pe) {
            double x = atof(su.ppm_entry);
            if (x >= -500 && x <= 9000)
                su.alt = (int)lround(x);
            else
                say("-500..9000 m");
            su.ppm_entry[0] = '\0';
        }
        return;
    }
    if (k == K_ENT && su.sel == SU_CALL) {
        call_edit();
        return;
    }
    if (k == K_ENT && su.sel == SU_QTH) {
        qth_edit();
        return;
    }
    if (k == K_ENT && su.sel == SU_CLOCK) {
        clock_ask();
        return;
    }
    if (k == K_ENT && su.sel == SU_CAL) {
        scr = S_CAL;
        return;
    }
    if (k == K_UP || k == K_DOWN) {
        su.sel = (su.sel + (k == K_UP ? SU_N - 1 : 1)) % SU_N;
    } else if (d) {
        switch (su.sel) {
        case SU_GNSS: su.gnss = !su.gnss; break;
        case SU_TSYNC:
            if (su.gnss)
                su.tsync = !su.tsync;
            else
                say("GNSS is off");
            break;
        case SU_KBD: su.kbd = !su.kbd;
            kbd_backlight_config(su.kbd, su_bright[su.bright]); /* seen at once */
            lcd_backlight(true);
            break;
        case SU_AGC: su.agc = !su.agc; break;
        case SU_RXL: su.rxl = !su.rxl; break;
        case SU_RING: /* heard at once */
            su.ring = (su.ring + d + su.ring_n) % su.ring_n;
            if (su.ring && !ring_play(su.ring_name[su.ring]))
                say("not a melody (RTTTL)");
            break;
        case SU_DISP: su.disp = su.disp + d < 0 ? 0 : su.disp + d > 6 ? 6 : su.disp + d; break;
        case SU_BRIGHT: su.bright = su.bright + d < 0 ? 0 : su.bright + d > 4 ? 4 : su.bright + d;
            kbd_backlight_config(su.kbd, su_bright[su.bright]); /* seen at once */
            lcd_backlight(true);
            break;
        case SU_DBRIGHT:
            su.dbright = su.dbright + d < 0 ? 0 : su.dbright + d > SU_DBRIGHT_N - 1 ? SU_DBRIGHT_N - 1 : su.dbright + d;
            lcd_backlight_config(su_dbright[su.dbright]); /* seen at once */
            lcd_backlight(true);
            break;
        case SU_TZ: { /* the next offset: from a region of the web page, the nearest in tz_list */
            int i = -1;
            for (int k = 0; k < TZ_N; k++)
                if (!strcmp(tz_list[k].zone, su.zone))
                    i = k;
            if (i < 0) { /* right: the next above its offset, left: the next below */
                int k = 0;
                while (k < TZ_N - 1 && tz_list[k].min < su.tz_min)
                    k++;
                i = d > 0 ? (tz_list[k].min > su.tz_min ? k : k + 1) : k - 1;
            } else {
                i += d;
            }
            i = i < 0 ? 0 : i > TZ_N - 1 ? TZ_N - 1 : i;
            snprintf(su.zone, sizeof(su.zone), "%s", tz_list[i].zone);
            su.tz_min = tz_offset(su.zone);
            break;
        }
        case SU_ALT: su.alt = su.alt + 10 * d < -500 ? -500 : su.alt + 10 * d > 9000 ? 9000 : su.alt + 10 * d; break;
        }
    } else if (k == K_ESC) {
        setup_save();
        scr = S_MAIN;
    }
}

/* one row of Setup, scrolled so that the selected one is in view */
static void su_row(int i, const char *label, Color c, const char *fmt, ...)
{
    int first = su.sel > 7 ? su.sel - 7 : 0;
    char b[40];
    va_list ap;

    if (i < first || i > first + 7)
        return;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    kv(i - first, su.sel == i, label, c, "%s", b);
}

static void draw_setup(void)
{
    bool typing = su.ppm_entry[0] != '\0';

    header("SETUP");
    su_row(SU_CALL, "Callsign", C_VAL, "%s", su.call);
    if (typing && su.sel == SU_DMR)
        su_row(SU_DMR, "DMR ID", C_WARN, "%s_", su.ppm_entry);
    else if (su.dmr)
        su_row(SU_DMR, "DMR ID", C_VAL, "%ld", su.dmr);
    else
        su_row(SU_DMR, "DMR ID", C_DIM, "not set");
    su_row(SU_GNSS, "GNSS", su.gnss ? C_OK : C_DIM, "\u25c0 %s \u25b6", su.gnss ? "on" : "off");
    if (su_disp[su.disp])
        su_row(SU_DISP, "Display off", C_VAL, su_disp[su.disp] >= 60 ? "\u25c0 %d min \u25b6" : "\u25c0 %d s \u25b6",
               su_disp[su.disp] >= 60 ? su_disp[su.disp] / 60 : su_disp[su.disp]);
    else
        su_row(SU_DISP, "Display off", C_VAL, "\u25c0 never \u25b6");
    su_row(SU_DBRIGHT, "Display light", C_VAL, "\u25c0 %d%% \u25b6", (su_dbright[su.dbright] * 100 + 127) / 255);
    su_row(SU_KBD, "Keypad light", su.kbd ? C_OK : C_DIM, "\u25c0 %s \u25b6", su.kbd ? "on" : "off");
    su_row(SU_BRIGHT, "Keypad brightness", C_VAL, "\u25c0 %d%% \u25b6", (su_bright[su.bright] * 100 + 127) / 255);
    su_row(SU_RXL, "Light on RX", su.rxl ? C_OK : C_DIM, "\u25c0 %s \u25b6", su.rxl ? "on" : "off");
    su_row(SU_RING, "SMS tone", su.ring ? C_VAL : C_DIM, "\u25c0 %s \u25b6", su.ring_name[su.ring]);
    su_row(SU_AGC, "RX AGC", su.agc ? C_OK : C_DIM, "\u25c0 %s \u25b6", su.agc ? "on" : "off");
    if (su.gnss)
        su_row(SU_TSYNC, "Time from GNSS", su.tsync ? C_OK : C_DIM, "\u25c0 %s \u25b6", su.tsync ? "on" : "off");
    else
        su_row(SU_TSYNC, "Time from GNSS", C_DIM, "--");
    su_row(SU_CLOCK, "Time from network", clock_p ? C_WARN : clock_res > 0 ? C_OK : clock_res ? C_BAD : C_DIM, "%s",
           clock_p ? "asking" : clock_res > 0 ? "set" : clock_res ? "failed" : "ENT");
    {
        char zt[16];
        tz_text(zt, sizeof(zt), su.tz_min);
        su_row(SU_TZ, "Time zone", C_VAL, "\u25c0 %s \u25b6", zt);
    }
    su_row(SU_QTH, "QTH", su.loc[0] ? C_VAL : C_DIM, "%s", su.loc[0] ? su.loc : "not set");
    if (typing && su.sel == SU_ALT)
        su_row(SU_ALT, "QTH altitude", C_WARN, "%s_ m", su.ppm_entry);
    else
        su_row(SU_ALT, "QTH altitude", C_VAL, "%d m", su.alt);
    su_row(SU_CAL, "Calibration", C_DIM, "\u25b6");
    footer(typing && su.sel == SU_DMR ? "0-9  P1 del  ENT ok  ESC" :
           typing ? "* .  # -  ENT ok  ESC" :
           su.sel == SU_DMR ? "0-9 type  ESC save" :
           su.sel == SU_TSYNC && !su.gnss ? "needs GNSS on  ESC save" :
           su.sel == SU_ALT ? AR_LR " 10 m  ENT type  ESC save" :
           su.sel == SU_TZ ? AR_LR " 1 h, no DST  ESC save" :
           su.sel == SU_CALL ? "ENT edit  ESC save" :
           su.sel == SU_CLOCK ? "ENT set clock  ESC save" :
           su.sel == SU_QTH ? "ENT locator  ESC save" :
           su.sel == SU_CAL ? "ENT show  ESC save" : AR_LR " change  ESC save", NULL);
}

/*
 * Calibration (Setup > Calibration): what settings.yaml rf: holds, and the
 * measurements. Each runs as a child program while no radio mode, CARI or
 * spectrum has the SX1255, has a time limit, its result is checked and
 * saved only on ENT:
 *   1  TX LO leakage: linht-cal lo, through the chip's loopback, nothing
 *      goes out, for each mixer gain -37.5..-7.5 dB (about 20 s): saved as
 *      tx_dc_mix (MIX:I:Q,...), and its value at the mixer gain of the
 *      settings as i_dc q_dc (for the programs without caltab.h).
 *   2  RX DC offset: linht-cal rxdc, attenuators at their maximum, the mean
 *      I/Q over 1.2 s at 10 frequencies 360-510 MHz (about 14 s), saved as
 *      rx_dc (MHZ:I:Q,...). All the programs on the SX1255 read the tables (rx_dc,
 *      iq_rx, iq_tx) from settings.yaml themselves (../linht-cal/caltab.h).
 *   5  IQ imbalance: linht-cal iq through the chip's loopback (board PA off,
 *      nothing goes out, also outside 420-450 MHz: allowed by the user for
 *      this), RX at 10 frequencies 360-510 MHz, TX at 4 frequencies 420-450
 *      MHz, saved as iq_rx and iq_tx (MHZ:RE:IM,...), then over the gain
 *      that changes it (the PGA on RX, the mixer on TX), saved as the
 *      difference iq_rx_pga and iq_tx_mix (DB:RE:IM,...), about 90 s.
 *      (iq_bal and iq_theta are those of the old SSB flowgraph.)
 *   4  DPD: linht-cal dpd, after a confirmation (it transmits at full
 *      power: a dummy load on the antenna), a closed loop through the copy
 *      of the PA's output the SX1255's receiver sees, for each DPD entry of
 *      factory/tx_cal.yaml and each point of the TX power levels of TETRA
 *      and SSB (about 12 s each). ENT writes their dpd_re and dpd_im there,
 *      a new point as a new entry, the file as it was kept once as
 *      tx_cal.yaml.factory.
 *      An entry whose PA saturates is shown: there no DPD can help.
 *   6  Clear: after a confirmation, i_dc q_dc 0 (calibrated false), rx_dc,
 *      iq_rx and iq_tx empty, freq_corr 0. factory/tx_cal.yaml stays: it
 *      cannot be measured again here.
 *   3  Frequency correction freq_corr: by hand, up/down 0.1 ppm, left/right
 *      0.01 ppm, or # measures it (linht-cal freq, the antenna on): GNSS (PPS,
 *      not measured yet), DVB-T/T2 on channels 21-25, then the others to come
 *      (LTE450, a TETRA or P25 base station, NTP). A result with an
 *      uncertainty below 0.1 ppm lands in the editor, ENT saves it (the only
 *      place to set it).
 * The DPD of the transmitters is per unit in factory/tx_cal.yaml (first
 * measured with a B210, now by CAL 4). A radio without that file uses the
 * DPD of one unit, /usr/share/linht/tx_cal.yaml (LinHT-share), with no LO
 * correction, until CAL 4 writes its own.
 */
#define CAL_RXDC_N 10 /* as RXDC_POINTS of linht-cari */
#define CAL_IQ_RX_N 10 /* as IQ_RX_POINTS */
#define CAL_IQ_TX_N 4  /* as IQ_TX_POINTS */
#define TX_CAL_FILE "/var/lib/linht/factory/tx_cal.yaml"

enum { CAL_NONE, CAL_LO, CAL_RXDC, CAL_FREQ, CAL_DPD, CAL_IQ, CAL_RTC, CAL_CLEAR };

/* The battery-backed clock: the frequency of its crystal, mHz. The driver
 * starts with the one of the device tree, so it is set again at each start. */
#define RTC_XT "/sys/class/rtc/rtc1/xt_frequency"
#define RTC_WARM 36 /* degrees C of the charger: warmer than a radio that is off */

static bool rtc_set_xt(double xt)
{
    FILE *f;

    if (xt < 32768000 * 0.9995 || xt > 32768000 * 1.0005 || !(f = fopen(RTC_XT, "w")))
        return false;
    fprintf(f, "%.0f\n", xt);
    return fclose(f) == 0;
}

/* the system clock against a crystal that is ppm too fast */
static bool clock_set_rate(double ppm)
{
    struct timex t = { .modes = ADJ_FREQUENCY, .freq = lround(-ppm * 65536) };

    return fabs(ppm) < 400 && adjtimex(&t) != -1;
}

static struct {
    int what;           /* CAL_* */
    bool done, ok;
    pid_t pid;          /* the measuring program */
    int out;
    char buf[256];
    size_t len;
    long t0, limit;     /* start, seconds allowed */
    float i, q, db;     /* LO result at the mixer gain of the settings */
    int ln;             /* LO: mixer gains measured */
    float lmix[16], li[16], lq[16];
    int rn;             /* RX DC: points measured */
    float rf[16], ri[16], rq[16];
    int fc;             /* Freq: the correction being set, 0.01 ppm */
    char fline[2][28];  /* Freq: what the measurement said, the last two */
    float fppm, func;   /* Freq: its result and uncertainty */
    float ftemp;        /* Freq: the charger's die temperature then, NAN unknown */
    bool fmeas;         /* Freq: measured (not only by hand) */
    int qr, qt;         /* IQ: RX and TX points measured */
    float qrf[16], qrre[16], qrim[16], qr0[16], qr1[16];
    float qtf[8], qtre[8], qtim[8], qt0[8], qt1[8];
    bool ask;           /* DPD: waiting for ENT (the dummy load) */
    int dn;             /* DPD: entries done */
    float dmix[16], damp[16], dc6[16][6]; /* linht-cal's CAL_DPD_MAX */
    bool dsat[16];
    char dline[28];     /* DPD: the round in progress */
    int qpn, qmn;       /* IQ over the PGA and over the mixer gain */
    float qpg[16], qpre[16], qpim[16], qmx[16], qmre[16], qmim[16];
    float rppm, runc;   /* RTC: how fast it is now, the uncertainty */
    float rcpu;         /* RTC: the processor's crystal, NAN none */
    double rxt;         /* RTC: what RTC_XT gets */
    int rsec;           /* RTC: seconds measured */
    char note[32];
} cal;

/* run a measurement: argv[0] the program, its stdout read by cal_tick */
static void cal_spawn(int what, long limit, char *const argv[])
{
    int p[2];

    memset(&cal, 0, sizeof(cal));
    cal.what = what;
    cal.t0 = now_s();
    cal.limit = limit;
    if (pipe2(p, O_CLOEXEC) != 0) {
        cal.done = true;
        snprintf(cal.note, sizeof(cal.note), "cannot start");
        return;
    }
    system("systemctl stop linht-zmq-proxy.service");
    cal.pid = fork();
    if (cal.pid == 0) {
        dup2(p[1], STDOUT_FILENO);
        sound_wait();
        execv(argv[0], argv);
        _exit(127);
    }
    close(p[1]);
    cal.out = p[0];
    fcntl(cal.out, F_SETFL, O_NONBLOCK);
    if (cal.pid < 0) {
        close(cal.out);
        cal.pid = 0;
        cal.done = true;
        snprintf(cal.note, sizeof(cal.note), "cannot start");
        system("systemctl start linht-zmq-proxy.service");
    }
}

static void cal_lo_start(void)
{
    char ppm[16], lna[8], pga[8], mix[16], dac[8], dc[40];

    snprintf(ppm, sizeof(ppm), "%.3f", cfg.freq_corr);
    snprintf(lna, sizeof(lna), "%d", (int)cfg.lna);
    snprintf(pga, sizeof(pga), "%d", (int)cfg.pga);
    snprintf(mix, sizeof(mix), "%.1f", cfg.mix);
    snprintf(dac, sizeof(dac), "%d", (int)cfg.dac);
    snprintf(dc, sizeof(dc), "%.4f%+.4fj", cfg.i_dc, cfg.q_dc);
    char *const argv[] = { CAL_BIN, "lo", "-x", ppm, "-l", CAL_LNA, "-p", pga, "-M", mix,
                           "-d", dac, "-o", dc, NULL };
    cal_spawn(CAL_LO, 40, argv);
}

static void cal_rxdc_start(void)
{
    char ppm[16], pga[8];

    snprintf(ppm, sizeof(ppm), "%.3f", cfg.freq_corr);
    snprintf(pga, sizeof(pga), "%d", (int)cfg.pga);
    char *const argv[] = { CAL_BIN, "rxdc", "-x", ppm, "-p", pga, NULL };
    cal_spawn(CAL_RXDC, 40, argv);
}

static void cal_iq_start(void)
{
    char ppm[16], lna[8], pga[8], mix[16], dac[8], dc[40];

    snprintf(ppm, sizeof(ppm), "%.3f", cfg.freq_corr);
    snprintf(lna, sizeof(lna), "%d", (int)cfg.lna);
    snprintf(pga, sizeof(pga), "%d", (int)cfg.pga);
    snprintf(mix, sizeof(mix), "%.1f", cfg.mix);
    snprintf(dac, sizeof(dac), "%d", (int)cfg.dac);
    snprintf(dc, sizeof(dc), "%.4f%+.4fj", cfg.i_dc, cfg.q_dc);
    char *const argv[] = { CAL_BIN, "iq", "-x", ppm, "-l", CAL_LNA, "-p", pga, "-M", mix,
                           "-d", dac, "-o", dc, NULL };
    cal_spawn(CAL_IQ, 150, argv);
}

/* CAL 4, after the confirmation: in 420-450 MHz (it transmits), the M17
 * frequency if it is there */
static void cal_dpd_start(void)
{
    char ppm[16], dac[8], f[16];
    long hz = st.freq[M_M17] >= 420000000 && st.freq[M_M17] <= 450000000 ? st.freq[M_M17]
                                                                        : 433500000;

    snprintf(ppm, sizeof(ppm), "%.3f", cfg.freq_corr);
    snprintf(dac, sizeof(dac), "%d", (int)cfg.dac);
    snprintf(f, sizeof(f), "%ld", hz);
    char *const argv[] = { CAL_BIN, "dpd", "-x", ppm, "-d", dac, "-f", f, NULL };
    cal_spawn(CAL_DPD, 120, argv);
}

/* 3: the frequency correction measured on air, into the editor */
static void cal_freq_measure(void)
{
    char lna[8], pga[8];
    int fc = cal.fc;

    snprintf(lna, sizeof(lna), "%d", (int)cfg.lna);
    snprintf(pga, sizeof(pga), "%d", (int)cfg.pga);
    char *const argv[] = { CAL_BIN, "freq", "-x", "0", "-l", CAL_LNA, "-p", pga, NULL };
    cal_spawn(CAL_FREQ, 60, argv);
    cal.fc = fc; /* kept if nothing is found */
    cal.ftemp = NAN;
}

/* 6: the battery-backed clock against the crystal of the SX1255 (CAL 3) */
static void cal_rtc_start(void)
{
    char ppm[16];

    snprintf(ppm, sizeof(ppm), "%.3f", cfg.freq_corr);
    char *const argv[] = { CAL_BIN, "rtc", "-x", ppm, "-l", CAL_LNA, NULL };
    cal_spawn(CAL_RTC, 120, argv);
    cal.ftemp = cal.rcpu = NAN;
}

/* the measuring program ended or is ended: back to the idle state */
static void cal_reap(bool kill_it)
{
    if (cal.pid > 0) {
        if (kill_it) {
            kill(cal.pid, SIGTERM);
            for (int i = 0; i < 20 && waitpid(cal.pid, NULL, WNOHANG) != cal.pid; i++)
                usleep(100 * 1000);
            kill(cal.pid, SIGKILL); /* no effect once it ended */
            waitpid(cal.pid, NULL, 0); /* or ECHILD at once if reaped above */
        }
        close(cal.out);
        cal.pid = 0;
        system("systemctl start linht-zmq-proxy.service");
    }
}

static void cal_stop(void)
{
    cal_reap(true);
    cal.what = CAL_NONE;
}

/* the method's name for the screen */
static const char *cal_method(const char *m)
{
    return !strncmp(m, "gnss", 4) ? "GNSS" : !strncmp(m, "dvbt", 4) ? "DVB-T" : m;
}

/* a line of linht-cal freq (after "CAL freq ") shortened for the screen,
 * at most 26 characters: built from its parts, not cut */
static void cal_pretty(const char *l, char *out, size_t n)
{
    char m[16] = "", f[8] = "", g[8] = "";
    int ch = 0;
    double mhz;

    if (sscanf(l, "try %15s", m) == 1)
        snprintf(out, n, "Trying %s", cal_method(m));
    else if (sscanf(l, "found %15s ch%d %lf MHz %7s %7s", m, &ch, &mhz, f, g) == 5)
        snprintf(out, n, "%s CH%d %s %s", cal_method(m), ch, f, g);
    else if (sscanf(l, "fail %15s", m) == 1)
        snprintf(out, n, "%s: %s", cal_method(m),
                 strstr(l, "no PPS") ? "no PPS" :
                 strstr(l, "PPS present") ? "PPS, not used yet" :
                 strstr(l, "no multiplex") ? "no MUX" :
                 strstr(l, "lost") ? "lost it" :
                 strstr(l, "ambiguous") ? "ambiguous" : "failed");
    else if (!strncmp(l, "none", 4))
        snprintf(out, n, "No signal found");
    else
        snprintf(out, n, "%.26s", l);
}

/* one line of the measuring program */
static void cal_line(char *l)
{
    float f, i, q, d0, d1;

    if (cal.what == CAL_LO && cal.ln < 16 &&
        sscanf(l, "CAL lo %f %f %f %f", &f, &i, &q, &d0) == 4) {
        cal.lmix[cal.ln] = f;
        cal.li[cal.ln] = i;
        cal.lq[cal.ln++] = q;
        if (fabsf(f - (float)cfg.mix) < 0.05f) {
            cal.i = i;
            cal.q = q;
            cal.db = d0;
            cal.ok = true;
        }
    } else if (cal.what == CAL_DPD && !strncmp(l, "CAL dpd ", 8)) {
        float m, a, c[6], rg, rp;
        int rd;
        char sat[16] = "";
        if (cal.dn < 16 && sscanf(l, "CAL dpd %f %f result %f %f %f %f %f %f %15s", &m, &a, c,
                                 c + 1, c + 2, c + 3, c + 4, c + 5, sat) >= 8) {
            cal.dmix[cal.dn] = m;
            cal.damp[cal.dn] = a;
            memcpy(cal.dc6[cal.dn], c, sizeof(c));
            cal.dsat[cal.dn++] = !strcmp(sat, "saturated");
        } else if (sscanf(l, "CAL dpd %f %f round %d %*f dBFS fit %*f dB rest %f dB %f", &m, &a,
                          &rd, &rg, &rp) == 5) {
            snprintf(cal.dline, sizeof(cal.dline), "%.1f/%.2f #%d %.2fdB", m, a, rd, rg);
        }
    } else if (cal.what == CAL_IQ && cal.qpn < 16 &&
               sscanf(l, "CAL iq rxpga %f %f %f", &f, &i, &q) == 3) {
        cal.qpg[cal.qpn] = f;
        cal.qpre[cal.qpn] = i;
        cal.qpim[cal.qpn++] = q;
    } else if (cal.what == CAL_IQ && cal.qmn < 16 &&
               sscanf(l, "CAL iq txmix %f %f %f", &f, &i, &q) == 3) {
        cal.qmx[cal.qmn] = f;
        cal.qmre[cal.qmn] = i;
        cal.qmim[cal.qmn++] = q;
    } else if (cal.what == CAL_RXDC && cal.rn < 16 &&
               sscanf(l, "CAL rxdc %f %f %f", &f, &i, &q) == 3) {
        cal.rf[cal.rn] = f;
        cal.ri[cal.rn] = i;
        cal.rq[cal.rn++] = q;
    } else if (cal.what == CAL_IQ && cal.qr < 16 &&
               sscanf(l, "CAL iq rx %f %f %f %f %f", &f, &i, &q, &d0, &d1) == 5) {
        cal.qrf[cal.qr] = f;
        cal.qrre[cal.qr] = i;
        cal.qrim[cal.qr] = q;
        cal.qr0[cal.qr] = d0;
        cal.qr1[cal.qr++] = d1;
    } else if (cal.what == CAL_IQ && cal.qt < 8 &&
               sscanf(l, "CAL iq tx %f %f %f %f %f", &f, &i, &q, &d0, &d1) == 5) {
        cal.qtf[cal.qt] = f;
        cal.qtre[cal.qt] = i;
        cal.qtim[cal.qt] = q;
        cal.qt0[cal.qt] = d0;
        cal.qt1[cal.qt++] = d1;
    } else if (cal.what == CAL_FREQ && !strncmp(l, "CAL freq ", 9)) {
        char m[16], b[64];
        float p, u, t;
        if (sscanf(l, "CAL freq temp %f", &t) == 1) {
            cal.ftemp = t;
        } else if (sscanf(l, "CAL freq result %f %f %15s", &p, &u, m) == 3) {
            cal.fppm = p;
            cal.func = u;
            cal.ok = u < 0.1f && fabsf(p) < 100;
            snprintf(cal.fline[0], sizeof(cal.fline[0]), "%s %+.3f ppm", cal_method(m), p);
            if (isnan(cal.ftemp))
                snprintf(cal.fline[1], sizeof(cal.fline[1]), "\u00b1%.3f ppm%s", u, cal.ok ? "" : " too much");
            else
                snprintf(cal.fline[1], sizeof(cal.fline[1]), "\u00b1%.3f ppm %.1f\u00b0C%s", u, cal.ftemp,
                         cal.ok ? "" : " !");
        } else if (!strncmp(l + 9, "try ", 4) || !strncmp(l + 9, "fail ", 5) ||
                   !strncmp(l + 9, "found ", 6) || !strncmp(l + 9, "none", 4)) {
            memcpy(cal.fline[0], cal.fline[1], sizeof(cal.fline[0]));
            cal_pretty(l + 9, b, sizeof(b));
            utf8_cut(cal.fline[1], sizeof(cal.fline[1]), b, 26); /* fits already */
        }
    } else if (cal.what == CAL_RTC && !strncmp(l, "CAL rtc ", 8)) {
        float p, u;
        double xt;
        int n;
        if (sscanf(l, "CAL rtc result %f %f %lf", &p, &u, &xt) == 3) {
            cal.rppm = p;
            cal.runc = u;
            cal.rxt = xt;
            cal.ok = u < 3 && fabsf(p) < 200;
            snprintf(cal.note, sizeof(cal.note), cal.ok ? "" : "not steady");
        } else if (sscanf(l, "CAL rtc temp %f", &p) == 1) {
            cal.ftemp = p;
        } else if (sscanf(l, "CAL rtc cpu %f", &p) == 1) {
            cal.rcpu = p;
        } else if (sscanf(l, "CAL rtc %d %f", &n, &p) == 2) {
            cal.rsec = n;
            cal.rppm = p;
        }
    } else if (!strncmp(l, "ERR", 3)) {
        snprintf(cal.note, sizeof(cal.note), "%.26s", l);
    }
}

/* from the main loop while the page is open */
static void cal_tick(void)
{
    char *nl;
    ssize_t n;
    int st_;

    if (cal.pid <= 0 || cal.done)
        return;
    while ((n = read(cal.out, cal.buf + cal.len, sizeof(cal.buf) - 1 - cal.len)) > 0) {
        cal.len += (size_t)n;
        cal.buf[cal.len] = '\0';
        while ((nl = strchr(cal.buf, '\n'))) {
            *nl = '\0';
            cal_line(cal.buf);
            cal.len -= (size_t)(nl + 1 - cal.buf);
            memmove(cal.buf, nl + 1, cal.len + 1);
            need_draw = true;
        }
        if (cal.len == sizeof(cal.buf) - 1) /* a line too long: drop it */
            cal.len = 0;
    }
    bool ended = waitpid(cal.pid, &st_, WNOHANG) == cal.pid;
    bool late = now_s() - cal.t0 > cal.limit;
    if (!ended && !late)
        return;
    if (ended)
        cal.pid = -cal.pid; /* reaped: cal_reap must not wait for it */
    if (cal.pid < 0) {
        close(cal.out);
        cal.pid = 0;
        system("systemctl start linht-zmq-proxy.service");
    } else {
        cal_reap(true);
    }
    cal.done = true;
    need_draw = true;
    /* the checks: complete and plausible, else nothing to save */
    if (late && !ended) {
        cal.ok = false;
        snprintf(cal.note, sizeof(cal.note), "timeout (%ld s)", cal.limit);
    } else if (cal.what == CAL_LO) {
        /* all 16 mixer gains, the one of the settings among them (the
         * lowest gains need up to about 0.6) */
        cal.ok = cal.ok && cal.ln == 16 && fabsf(cal.i) < 0.5f && fabsf(cal.q) < 0.5f;
        for (int i = 0; i < cal.ln; i++)
            if (!(fabsf(cal.li[i]) < 0.8f && fabsf(cal.lq[i]) < 0.8f))
                cal.ok = false;
    } else if (cal.what == CAL_RXDC) {
        cal.ok = cal.rn == CAL_RXDC_N;
        for (int i = 0; i < cal.rn; i++)
            if (!(fabsf(cal.ri[i]) < 0.01f && fabsf(cal.rq[i]) < 0.01f)) /* 1 % of full scale */
                cal.ok = false;
    } else if (cal.what == CAL_FREQ) {
        /* the editor stays: a result goes into it, else the value as it was */
        if (cal.ok) {
            cal.fc = (int)lround(cal.fppm * 100);
            cal.fmeas = true;
        } else if (!cal.fline[1][0]) {
            snprintf(cal.fline[1], sizeof(cal.fline[1]), "%s", late ? "timeout" : "failed");
        }
        cal.ok = true; /* ENT saves the editor's value either way */
    } else if (cal.what == CAL_DPD) {
        /* every entry with finite coefficients of a sane size */
        cal.ok = cal.dn > 0;
        for (int i = 0; i < cal.dn; i++)
            for (int k = 0; k < 6; k++)
                if (!(fabsf(cal.dc6[i][k]) < 20))
                    cal.ok = false;
    } else if (cal.what == CAL_IQ) {
        /* all points, corrections of a few percent at most (an image 30 dB
         * down needs 0.03), and each one an improvement */
        cal.ok = cal.qr == CAL_IQ_RX_N && cal.qt == CAL_IQ_TX_N && cal.qpn == 16 &&
                 cal.qmn == 16;
        /* the differences over the gain: a few 0.001 measured */
        for (int i = 0; i < cal.qpn; i++)
            if (!(hypotf(cal.qpre[i], cal.qpim[i]) < 0.02f))
                cal.ok = false;
        for (int i = 0; i < cal.qmn; i++)
            if (!(hypotf(cal.qmre[i], cal.qmim[i]) < 0.02f))
                cal.ok = false;
        for (int i = 0; i < cal.qr; i++)
            if (!(hypotf(cal.qrre[i], cal.qrim[i]) < 0.05f && cal.qr1[i] > cal.qr0[i]))
                cal.ok = false;
        for (int i = 0; i < cal.qt; i++)
            if (!(hypotf(cal.qtre[i], cal.qtim[i]) < 0.05f && cal.qt1[i] > cal.qt0[i]))
                cal.ok = false;
        if (!cal.ok && cal.qr + cal.qt > 0 && !cal.note[0])
            snprintf(cal.note, sizeof(cal.note), "implausible, not saved");
    }
    if (!cal.ok && !cal.note[0])
        snprintf(cal.note, sizeof(cal.note), "failed");
}

#define CAL_RXPGA_NOTE "#receiver IQ correction against the PGA gain, DB:RE:IM, added to iq_rx, from CAL 5"
#define CAL_TXMIX_NOTE "#transmitter IQ correction against the mixer gain, DB:RE:IM, added to iq_tx, from CAL 5"
#define CAL_TXDC_NOTE "#transmitter LO leakage correction against the mixer gain, DB:I:Q, from CAL 1"

/* "X:RE:IM,..." of n points, ascending in x as caltab.h needs it */
static void cal_tab_str(char *v, size_t size, int n, const float *x, const float *re,
                        const float *im, const char *fmt)
{
    int idx[16], k = 0;
    size_t len = 0;

    for (int i = 0; i < n && i < 16; i++) {
        int j = i;
        while (j > 0 && x[idx[j - 1]] > x[i]) {
            idx[j] = idx[j - 1];
            j--;
        }
        idx[j] = i;
        k++;
    }
    v[0] = '\0';
    for (int i = 0; i < k && len < size; i++) {
        if (i)
            len += (size_t)snprintf(v + len, size - len, ",");
        if (len < size)
            len += (size_t)snprintf(v + len, size - len, fmt, x[idx[i]], re[idx[i]], im[idx[i]]);
    }
}

/* the dpd lines of entry i */
static void tx_cal_dpd_lines(FILE *o, int i)
{
    fprintf(o, "    dpd_re: [%.4f, %.4f, %.4f]  # CAL 4\n    dpd_im: [%.4f, %.4f, %.4f]\n",
            cal.dc6[i][0], cal.dc6[i][2], cal.dc6[i][4], cal.dc6[i][1], cal.dc6[i][3],
            cal.dc6[i][5]);
}

/* CAL 4 into factory/tx_cal.yaml: the dpd_re/dpd_im lines of each entry
 * measured replaced (or added at the end of an entry without them),
 * entries not there appended with the LO correction of CAL 1, the file as
 * it was kept once */
static bool tx_cal_write_dpd(void)
{
    FILE *in = fopen(TX_CAL_FILE, "r"), *o;
    char l[256], tmp[] = TX_CAL_FILE ".tmp";
    bool done[16] = { false }, ok;
    int cur = -1;

    if (in && access(TX_CAL_FILE ".factory", F_OK) != 0) {
        FILE *b = fopen(TX_CAL_FILE ".factory", "w");
        while (b && fgets(l, sizeof(l), in))
            fputs(l, b);
        if (b) {
            fflush(b);
            fsync(fileno(b));
            fclose(b);
        }
        rewind(in);
    }
    o = fopen(tmp, "w");
    if (!o) {
        if (in)
            fclose(in);
        return false;
    }
    if (!in)
        fputs("# TX calibration of this LinHT. dpd_re, dpd_im: the measured gain of the\n"
              "# transmitter G(a) = 1 + c2*a^2 + c4*a^4 + c6*a^6, a = |baseband| / amplitude,\n"
              "# the predistorter is its inverse (CAL 4). i_dc, q_dc: LO correction (CAL 1).\n"
              "tx_cal:\n", o);
    float m = 0, a = 0;
    while (in && fgets(l, sizeof(l), in)) {
        float v;
        if (sscanf(l, " - mix_gain: %f", &v) == 1) {
            if (cur >= 0 && !done[cur]) { /* the entry before had none */
                tx_cal_dpd_lines(o, cur);
                done[cur] = true;
            }
            m = v;
            cur = -1;
        } else if (sscanf(l, " amplitude: %f", &v) == 1) {
            a = v;
            cur = -1;
            for (int i = 0; i < cal.dn; i++)
                if (fabsf(cal.dmix[i] - m) < 0.05f && fabsf(cal.damp[i] - a) < 0.005f)
                    cur = i;
        }
        if (cur >= 0 && strstr(l, "dpd_re:")) {
            if (!done[cur])
                tx_cal_dpd_lines(o, cur);
            done[cur] = true;
            continue;
        }
        if (cur >= 0 && strstr(l, "dpd_im:"))
            continue; /* written with dpd_re */
        fputs(l, o);
    }
    if (cur >= 0 && !done[cur]) { /* the last entry had none */
        tx_cal_dpd_lines(o, cur);
        done[cur] = true;
    }
    for (int i = 0; i < cal.dn; i++)
        if (!done[i]) {
            float complex dc = cal_tx_dc(&ctab, cal.dmix[i], 0);
            fprintf(o, "  - mix_gain: %.1f\n    amplitude: %.2f\n", cal.dmix[i], cal.damp[i]);
            /* no CAL 1: no LO correction (a 0 would stop TETRA's coarse LO round) */
            if (ctab.txdc_mix.n)
                fprintf(o, "    i_dc: %.4f\n    q_dc: %.4f\n", crealf(dc), cimagf(dc));
            tx_cal_dpd_lines(o, i);
        }
    if (in)
        fclose(in);
    ok = fflush(o) == 0 && fsync(fileno(o)) == 0;
    ok &= fclose(o) == 0;
    return ok && rename(tmp, TX_CAL_FILE) == 0;
}

static void cal_save(void)
{
    bool ok = true;

    if (cal.what == CAL_FREQ) {
        char v[16];
        /* nothing measured (no DVB-T signal) and nothing set by hand: the
         * last calibration stays, its temperature too */
        if (!cal.fmeas && cal.fc == (int)lround(cfg.freq_corr * 100)) {
            say("unchanged");
            cal.what = CAL_NONE;
            return;
        }
        snprintf(v, sizeof(v), "%.2f", cal.fc / 100.0);
        ok = yaml_set_sub("rf", "freq_corr", v, "#reference frequency correction, ppm") == 0;
        /* measured: the temperature then (the charger's die, near the TCXO),
         * set by hand: none */
        if (cal.fmeas && !isnan(cal.ftemp))
            snprintf(v, sizeof(v), "%.1f", cal.ftemp);
        else
            snprintf(v, sizeof(v), "null");
        cfg.freq_corr_temp = cal.fmeas ? cal.ftemp : NAN;
        ok &= yaml_set_sub("rf", "freq_corr_temp", v,
                           "#degrees C at the calibration (charger die), null by hand") == 0;
        /* from the next tuning on: the menu, the radio programs */
        if (ok)
            cfg.freq_corr = cal.fc / 100.0;
        say(ok ? "saved" : "saving failed");
        cal.what = CAL_NONE;
        return;
    }
    if (cal.what == CAL_RTC) {
        char v[16];
        const bool warm = cal.ftemp > RTC_WARM;
        ok = !isnan(cal.rcpu) && clock_set_rate(cal.rcpu);
        if (ok) {
            snprintf(v, sizeof(v), "%.2f", cal.rcpu);
            ok = yaml_set_sub("rf", "cpu_ppm", v, "#crystal of the processor, ppm, from CAL: the time while the radio is on") == 0;
            cfg.cpu_ppm = cal.rcpu;
        }
        if (!warm)
            ok = rtc_set_xt(cal.rxt) && ok;
        if (ok && !warm) {
            snprintf(v, sizeof(v), "%.0f", cal.rxt);
            ok &= yaml_set_sub("rf", "rtc_xt", v, "#crystal of the battery-backed clock, mHz, from CAL, 0 not measured") == 0;
            snprintf(v, sizeof(v), isnan(cal.ftemp) ? "null" : "%.1f", (double)cal.ftemp);
            ok &= yaml_set_sub("rf", "rtc_temp", v, "#degrees C at its calibration (charger die)") == 0;
            cfg.rtc_xt = cal.rxt;
            cfg.rtc_temp = cal.ftemp;
        }
        say(ok ? "saved" : "saving failed");
        cal.what = CAL_NONE;
        return;
    }
    if (cal.what == CAL_CLEAR) {
        ok &= yaml_set_sub("rf", "i_dc", "0.0", "#baseband DC compensation - real component (-1.0..+1.0)") == 0;
        ok &= yaml_set_sub("rf", "q_dc", "0.0", "#baseband DC compensation - imaginary component (-1.0..+1.0)") == 0;
        ok &= yaml_set_sub("rf", "calibrated", "false", "#set to true if the baseband compensation parameters are valid") == 0;
        ok &= yaml_set_sub("rf", "rx_dc", "\"\"", "#receiver DC offset, MHZ:I:Q per point, from CAL (CARI)") == 0;
        ok &= yaml_set_sub("rf", "iq_rx", "\"\"", "#receiver IQ correction, MHZ:RE:IM per point, from CAL (CARI)") == 0;
        ok &= yaml_set_sub("rf", "iq_tx", "\"\"", "#transmitter IQ correction, MHZ:RE:IM per point, from CAL (CARI)") == 0;
        ok &= yaml_set_sub("rf", "iq_rx_pga", "\"\"", CAL_RXPGA_NOTE) == 0;
        ok &= yaml_set_sub("rf", "iq_tx_mix", "\"\"", CAL_TXMIX_NOTE) == 0;
        ok &= yaml_set_sub("rf", "tx_dc_mix", "\"\"", CAL_TXDC_NOTE) == 0;
        ok &= yaml_set_sub("rf", "freq_corr", "0.0", "#reference frequency correction, ppm") == 0;
        cfg.i_dc = cfg.q_dc = 0;
        cfg.tx_cal_ok = false;
        cfg.rx_dc[0] = cfg.iq_rx[0] = cfg.iq_tx[0] = '\0';
        cfg.freq_corr = 0;
        cfg.freq_corr_temp = NAN;
        ok &= yaml_set_sub("rf", "freq_corr_temp", "null",
                           "#degrees C at the calibration (charger die), null by hand") == 0;
        say(ok ? "calibration cleared" : "clearing failed");
        cal.what = CAL_NONE;
        cal_tables_load(&ctab, SETTINGS_FILE);
        return;
    }
    if (cal.what == CAL_DPD) {
        ok = tx_cal_write_dpd();
        say(ok ? "saved" : "saving failed");
        cal.what = CAL_NONE;
        return;
    }
    if (cal.what == CAL_RXDC) {
        char v[640], q[644];
        int n = 0;
        for (int i = 0; i < cal.rn; i++)
            n += snprintf(v + n, sizeof(v) - (size_t)n, "%s%.1f:%+.7f:%+.7f", i ? "," : "",
                          cal.rf[i], cal.ri[i], cal.rq[i]);
        snprintf(q, sizeof(q), "\"%s\"", v);
        ok = yaml_set_sub("rf", "rx_dc", q,
                          "#receiver DC offset, MHZ:I:Q per point, from CAL (CARI)") == 0;
        if (ok)
            snprintf(cfg.rx_dc, sizeof(cfg.rx_dc), "%s", v);
    } else if (cal.what == CAL_IQ) {
        char v[640], q[644];
        int n = 0;
        for (int i = 0; i < cal.qr; i++)
            n += snprintf(v + n, sizeof(v) - (size_t)n, "%s%.1f:%+.6f:%+.6f", i ? "," : "",
                          cal.qrf[i], cal.qrre[i], cal.qrim[i]);
        snprintf(q, sizeof(q), "\"%s\"", v);
        ok &= yaml_set_sub("rf", "iq_rx", q,
                           "#receiver IQ correction, MHZ:RE:IM per point, from CAL (CARI)") == 0;
        if (ok)
            snprintf(cfg.iq_rx, sizeof(cfg.iq_rx), "%s", v);
        n = 0;
        for (int i = 0; i < cal.qt; i++)
            n += snprintf(v + n, sizeof(v) - (size_t)n, "%s%.1f:%+.6f:%+.6f", i ? "," : "",
                          cal.qtf[i], cal.qtre[i], cal.qtim[i]);
        snprintf(q, sizeof(q), "\"%s\"", v);
        ok &= yaml_set_sub("rf", "iq_tx", q,
                           "#transmitter IQ correction, MHZ:RE:IM per point, from CAL (CARI)") == 0;
        if (ok)
            snprintf(cfg.iq_tx, sizeof(cfg.iq_tx), "%s", v);
        cal_tab_str(v, sizeof(v), cal.qpn, cal.qpg, cal.qpre, cal.qpim, "%.0f:%+.6f:%+.6f");
        snprintf(q, sizeof(q), "\"%s\"", v);
        ok &= yaml_set_sub("rf", "iq_rx_pga", q, CAL_RXPGA_NOTE) == 0;
        cal_tab_str(v, sizeof(v), cal.qmn, cal.qmx, cal.qmre, cal.qmim, "%.1f:%+.6f:%+.6f");
        snprintf(q, sizeof(q), "\"%s\"", v);
        ok &= yaml_set_sub("rf", "iq_tx_mix", q, CAL_TXMIX_NOTE) == 0;
    } else if (cal.what == CAL_LO) {
        char v[16];
        snprintf(v, sizeof(v), "%.4f", cal.i);
        ok &= yaml_set_sub("rf", "i_dc", v, "#baseband DC compensation - real component (-1.0..+1.0)") == 0;
        snprintf(v, sizeof(v), "%.4f", cal.q);
        ok &= yaml_set_sub("rf", "q_dc", v, "#baseband DC compensation - imaginary component (-1.0..+1.0)") == 0;
        ok &= yaml_set_sub("rf", "calibrated", "true", "#set to true if the baseband compensation parameters are valid") == 0;
        {
            char t[640], tq[644];
            cal_tab_str(t, sizeof(t), cal.ln, cal.lmix, cal.li, cal.lq, "%.1f:%+.4f:%+.4f");
            snprintf(tq, sizeof(tq), "\"%s\"", t);
            ok &= yaml_set_sub("rf", "tx_dc_mix", tq, CAL_TXDC_NOTE) == 0;
        }
        cfg.tx_cal_ok = ok;
        if (ok) {
            cfg.i_dc = cal.i;
            cfg.q_dc = cal.q;
        }
    }
    say(ok ? "saved" : "saving failed");
    cal.what = CAL_NONE;
    cal_tables_load(&ctab, SETTINGS_FILE); /* the spectrum view from now on */
}

static void keys_cal(enum key k)
{
    bool idle = tt.pid <= 0 && !rf_open && rx_pid <= 0;
    bool busy = cal.what && !cal.done;

    if (cal.what == CAL_FREQ && cal.done && k == K_HASH && idle) {
        cal_freq_measure();
        return;
    }
    if (cal.what == CAL_FREQ && cal.done) { /* by hand: +-100 ppm */
        int d = k == K_UP ? 10 : k == K_DOWN ? -10 : k == K_RIGHT ? 1 : k == K_LEFT ? -1 : 0;
        if (d) {
            cal.fc = cal.fc + d > 10000 ? 10000 : cal.fc + d < -10000 ? -10000 : cal.fc + d;
            return;
        }
    }
    if (k == K_ESC) {
        if (busy || cal.what) { /* cancel, or drop the result, first */
            cal_stop();
            return;
        }
        scr = S_SETUP;
    } else if (k >= K_1 && k <= K_7) {
        if (busy) {
            say("measuring, ESC cancels");
        } else if (!idle) {
            say("stop the radio mode first");
        } else if (k == K_1) {
            cal_lo_start();
        } else if (k == K_2) {
            cal_rxdc_start();
        } else if (k == K_3) {
            memset(&cal, 0, sizeof(cal));
            cal.what = CAL_FREQ;
            cal.done = cal.ok = true; /* nothing to measure: set by hand */
            cal.fc = (int)lround(cfg.freq_corr * 100);
            cal.ftemp = NAN;
        } else if (k == K_4) { /* asks first, ENT starts */
            memset(&cal, 0, sizeof(cal));
            cal.what = CAL_DPD;
            cal.ask = true;
            cal.done = true;
        } else if (k == K_5) {
            cal_iq_start();
        } else if (k == K_6) {
            cal_rtc_start();
        } else { /* 7: asks first, ENT clears */
            memset(&cal, 0, sizeof(cal));
            cal.what = CAL_CLEAR;
            cal.done = cal.ok = true;
        }
    } else if (k == K_ENT && cal.what == CAL_DPD && cal.ask) {
        if (!idle)
            say("stop the radio mode first");
        else
            cal_dpd_start();
    } else if (k == K_ENT && cal.done && cal.ok) {
        cal_save();
    }
}

/* the entries of factory/tx_cal.yaml, and how many have a DPD */
static void tx_cal_count(int *entries, int *dpd)
{
    FILE *f = fopen(TX_CAL_FILE, "r");
    char l[160];

    *entries = *dpd = 0;
    while (f && fgets(l, sizeof(l), f)) {
        if (strstr(l, "- mix_gain:"))
            (*entries)++;
        else if (strstr(l, "dpd_re:"))
            (*dpd)++;
    }
    if (f)
        fclose(f);
}

static void draw_cal(void)
{
    char *t = read_file(SETTINGS_FILE), *r = t ? yaml_block(t, "rf") : NULL, v[24], b[40];
    int ne, nd;

    header("CAL");
    bool txc = r && yaml_first(r, "calibrated", v, sizeof(v)) && !strcmp(v, "true");
    kv(0, false, "1 TX DC", txc ? C_VAL : C_DIM, "%+.4f %+.4f", yaml_num(r, "i_dc", 0),
       yaml_num(r, "q_dc", 0));
    kv(1, false, "2 RX DC", cfg.rx_dc[0] ? C_VAL : C_DIM, "%s",
       cfg.rx_dc[0] ? "table" : "not set");
    if (isnan(cfg.freq_corr_temp))
        kv(2, false, "3 F corr.", C_VAL, "%+.2f ppm", cfg.freq_corr);
    else
        kv(2, false, "3 F corr.", C_VAL, "%+.2f ppm (%.0f\u00b0C)", cfg.freq_corr, cfg.freq_corr_temp);
    tx_cal_count(&ne, &nd);
    kv(3, false, "4 DPD", nd ? C_VAL : C_WARN, nd ? "%d power levels" : "none", nd);
    kv(4, false, "5 IQ", cfg.iq_rx[0] && cfg.iq_tx[0] ? C_VAL : C_DIM, "%s",
       cfg.iq_rx[0] && cfg.iq_tx[0] ? "RX, TX tables" : "not set");
    if (!cal.what) { /* else the measurement has this row */
        if (cfg.rtc_xt <= 0)
            kv(5, false, "6 Clock", isnan(cfg.cpu_ppm) ? C_DIM : C_WARN, "%s", isnan(cfg.cpu_ppm) ? "not measured" : "again when cold");
        else if (isnan(cfg.rtc_temp))
            kv(5, false, "6 Clock", C_VAL, "%+.0f ppm", (cfg.rtc_xt / 32768000 - 1) * 1e6);
        else
            kv(5, false, "6 Clock", C_VAL, "%+.0f ppm (%.0f\u00b0C)", (cfg.rtc_xt / 32768000 - 1) * 1e6, cfg.rtc_temp);
    }
    free(r);
    free(t);

    static const char *const name[] = { "", "TX LO", "RX DC", "Freq", "DPD", "IQ", "Clock", "Clear" };
    if (cal.what && !cal.done) {
        if (cal.what == CAL_RXDC)
            snprintf(b, sizeof(b), "%s: measuring %d/%d", name[cal.what], cal.rn, CAL_RXDC_N);
        else if (cal.what == CAL_IQ)
            snprintf(b, sizeof(b), "%s: measuring %d/%d", name[cal.what], cal.qr + cal.qt,
                     CAL_IQ_RX_N + CAL_IQ_TX_N);
        else
            snprintf(b, sizeof(b), "%s: measuring %lds", name[cal.what], (long)(now_s() - cal.t0));
        text(2, 14 + 12 * 6, C_WARN, b);
        if (cal.what == CAL_FREQ) {
            text(2, 14 + 12 * 5, C_DIM, "antenna connected?");
            text(2, 14 + 12 * 7, C_VAL, cal.fline[1]);
        }
        if (cal.what == CAL_RTC) {
            /* its reference is the correction of 3 */
            text(2, 14 + 12 * 5, isnan(cfg.freq_corr_temp) ? C_WARN : C_DIM,
                 isnan(cfg.freq_corr_temp) ? "do 3 first, it needs it" : "takes 100 s");
            if (cal.rsec > 40) {
                snprintf(b, sizeof(b), "%+.1f ppm so far", cal.rppm);
                text(2, 14 + 12 * 7, C_VAL, b);
            }
        }
        if (cal.what == CAL_DPD) {
            text(2, 14 + 12 * 5, C_WARN, "TX full power: dummy load");
            text(2, 14 + 12 * 7, C_VAL, cal.dline);
        }
        if (cal.what == CAL_RXDC && cal.rn > 0) {
            int k = cal.rn - 1;
            snprintf(b, sizeof(b), "%.1f %+.1f %+.1f e-4", cal.rf[k], cal.ri[k] * 1e4, cal.rq[k] * 1e4);
            text(2, 14 + 12 * 7, C_VAL, b);
        }
    } else if (cal.what == CAL_DPD && cal.ask) {
        text(2, 14 + 12 * 5, C_WARN, "Dummy load on the antenna?");
        text(2, 14 + 12 * 6, C_WARN, "TX full power, about 2 min");
        text(2, 14 + 12 * 7, C_DIM, "into tx_cal.yaml on ENT");
    } else if (cal.what == CAL_DPD && cal.ok) {
        int ns = 0, first = -1;
        for (int i = 0; i < cal.dn; i++)
            if (cal.dsat[i]) {
                ns++;
                if (first < 0)
                    first = i;
            }
        snprintf(b, sizeof(b), "DPD: %d power level%s", cal.dn, cal.dn == 1 ? "" : "s");
        text(2, 14 + 12 * 6, C_OK, b);
        if (ns) {
            snprintf(b, sizeof(b), "%.1f/%.2f saturates%s", cal.dmix[first], cal.damp[first],
                     ns > 1 ? " +" : "");
            text(2, 14 + 12 * 7, C_WARN, b);
        }
    } else if (cal.what && !cal.ok) {
        snprintf(b, sizeof(b), "%s: %s", name[cal.what], cal.note);
        text(2, 14 + 12 * 6, cal.what == CAL_FREQ || cal.what == CAL_DPD ? C_WARN : C_BAD, b);
        if (cal.what == CAL_FREQ)
            text(2, 14 + 12 * 7, C_DIM, "set it by hand in Setup");
        else if (cal.what == CAL_DPD)
            text(2, 14 + 12 * 7, C_DIM, "factory tx_cal.yaml used");
    } else if (cal.what == CAL_LO) {
        snprintf(b, sizeof(b), "%+.4f %+.4f %.0fdB", cal.i, cal.q, cal.db);
        text(2, 14 + 12 * 6, C_OK, b);
    } else if (cal.what == CAL_FREQ) {
        snprintf(b, sizeof(b), "Freq. corr. %+.2f ppm", cal.fc / 100.0);
        text(2, 14 + 12 * 5, C_WARN, b);
        text(2, 14 + 12 * 6, cal.fmeas ? C_OK : C_DIM, cal.fline[0][0] ? cal.fline[0] : "# - start calibration");
        text(2, 14 + 12 * 7, cal.fmeas ? C_OK : C_DIM, cal.fline[1][0] ? cal.fline[1] : "(antenna connected)");
    } else if (cal.what == CAL_RTC) {
        /* what is left with the corrections that are set now */
        const float on = cal.rcpu - (isnan(cfg.cpu_ppm) ? 0 : (float)cfg.cpu_ppm);
        snprintf(b, sizeof(b), "Off %+.1f ppm %+.1f s/day", cal.rppm, cal.rppm * 0.0864f);
        text(2, 14 + 12 * 5, C_OK, b);
        snprintf(b, sizeof(b), "On %+.1f ppm %+.1f s/day", on, on * 0.0864f);
        text(2, 14 + 12 * 6, C_OK, b);
        if (cal.ftemp > RTC_WARM) /* the crystal of the clock will be faster when it is cold */
            snprintf(b, sizeof(b), "Warm, %.0f\u00b0C: saves only On", cal.ftemp);
        else
            snprintf(b, sizeof(b), isnan(cfg.freq_corr_temp) ? "3 is not done: do it first" : "\u00b1%.1f ppm", cal.runc);
        text(2, 14 + 12 * 7, cal.ftemp > RTC_WARM || isnan(cfg.freq_corr_temp) ? C_WARN : C_DIM, b);
    } else if (cal.what == CAL_CLEAR) {
        text(2, 14 + 12 * 6, C_WARN, "Clear 1, 2, 3 and 5?");
        text(2, 14 + 12 * 7, C_DIM, "DPD and the clock stay");
    } else if (cal.what == CAL_IQ) {
        /* the worst point before and after */
        float r0 = 999, r1 = 999, t0 = 999, t1 = 999;
        for (int i = 0; i < cal.qr; i++) {
            r0 = fminf(r0, cal.qr0[i]);
            r1 = fminf(r1, cal.qr1[i]);
        }
        for (int i = 0; i < cal.qt; i++) {
            t0 = fminf(t0, cal.qt0[i]);
            t1 = fminf(t1, cal.qt1[i]);
        }
        snprintf(b, sizeof(b), "RX image %.0f \u25b6 %.0f dB", r0, r1);
        text(2, 14 + 12 * 6, C_OK, b);
        snprintf(b, sizeof(b), "TX image %.0f \u25b6 %.0f dB", t0, t1);
        text(2, 14 + 12 * 7, C_OK, b);
    } else if (cal.what == CAL_RXDC) {
        float i0 = cal.ri[0], i1 = cal.ri[0], q0 = cal.rq[0], q1 = cal.rq[0];
        for (int i = 1; i < cal.rn; i++) {
            i0 = fminf(i0, cal.ri[i]);
            i1 = fmaxf(i1, cal.ri[i]);
            q0 = fminf(q0, cal.rq[i]);
            q1 = fmaxf(q1, cal.rq[i]);
        }
        snprintf(b, sizeof(b), "I %+.1f..%+.1f e-4", i0 * 1e4, i1 * 1e4);
        text(2, 14 + 12 * 6, C_OK, b);
        snprintf(b, sizeof(b), "Q %+.1f..%+.1f e-4", q0 * 1e4, q1 * 1e4);
        text(2, 14 + 12 * 7, C_OK, b);
    }
    footer(cal.what && !cal.done ? "ESC cancel" :
           cal.what == CAL_CLEAR ? "ENT clear  ESC keep" :
           cal.what == CAL_DPD && cal.ask ? "ENT start  ESC back" :
           cal.what == CAL_FREQ ? "# auto " AR_UD AR_LR " ENT ESC" :
           cal.what && cal.ok ? "ENT save  ESC drop" :
           cal.what ? "1-7  ESC" : "1-6 measure 7 clear ESC", NULL);
}

/* ---- SATS: passes, the live position and Doppler-tuned reception ----- */

static struct {
    int order[SATS_MAX], n, sel, cur;
    double next_calc, next_tune;
    bool listed;           /* the satellite list was found */
    bool have_pos;
    double lat, lon, alt;
    const char *src;       /* "GNSS" or "QTH" */
    bool rx;               /* receiving the downlink */
    pid_t fetch;           /* linht-tle-fetch running */
    bool table;            /* the numbers instead of the sky view */
    /* the track of the pass in the sky, from AOS to LOS */
    float trk_az[128], trk_el[128];
    time_t trk_t[128];
    int trk_n, trk_sat;
    time_t trk_aos;
} sv;

/* the observer: GNSS with a fix, else settings: qth: lat lon alt */
static void sats_pos(void)
{
    sv.have_pos = false;
    if (gnss_fix() && !isnan(gns.lat) && !isnan(gns.lon)) {
        sv.lat = gns.lat;
        sv.lon = gns.lon;
        sv.alt = isnan(gns.alt) ? 0 : gns.alt;
        sv.src = "GNSS";
        sv.have_pos = true;
        return;
    }
    char *t = read_file(SETTINGS_FILE);
    char *q = t ? yaml_block(t, "qth") : NULL;
    if (q) {
        sv.lat = yaml_num(q, "lat", 0);
        sv.lon = yaml_num(q, "lon", 0);
        sv.alt = yaml_num(q, "alt", 0);
        sv.src = "QTH";
        sv.have_pos = sv.lat != 0 || sv.lon != 0;
    }
    free(q);
    free(t);
}

/* RS41: distance, bearing and elevation from here (as SATS: GNSS, else QTH) */
static void sonde_from(void)
{
    const double r = 6371e3;

    sats_pos();
    sd.from = sv.have_pos;
    if (!sd.from)
        return;
    double p1 = sv.lat * M_PI / 180, p2 = sd.lat * M_PI / 180, dl = (sd.lon - sv.lon) * M_PI / 180;
    double a = pow(sin((p2 - p1) / 2), 2) + cos(p1) * cos(p2) * pow(sin(dl / 2), 2);
    double d = 2 * r * atan2(sqrt(a), sqrt(1 - a));
    sd.km = d / 1000;
    sd.az = fmod(atan2(sin(dl) * cos(p2), cos(p1) * sin(p2) - sin(p1) * cos(p2) * cos(dl)) * 180 / M_PI + 360, 360);
    /* over the curved earth: the drop d^2 / 2r */
    sd.el = d < 1 ? 90 : atan2(sd.alt - sv.alt - d * d / (2 * r), d) * 180 / M_PI;
}

/* the distance (km) and bearing (degrees) from the own GNSS position, false
 * without one */
static bool own_bearing(double lat, double lon, double *km, double *az)
{
    sats_pos();
    if (!sv.have_pos)
        return false;
    double p1 = sv.lat * M_PI / 180, p2 = lat * M_PI / 180, dl = (lon - sv.lon) * M_PI / 180;
    double a = pow(sin((p2 - p1) / 2), 2) + cos(p1) * cos(p2) * pow(sin(dl / 2), 2);
    *km = 2 * 6371 * atan2(sqrt(a), sqrt(1 - a));
    *az = fmod(atan2(sin(dl) * cos(p2), cos(p1) * sin(p2) - sin(p1) * cos(p2) * cos(dl)) * 180 / M_PI + 360, 360);
    return true;
}

static void sats_calc(bool now)
{
    if (!now && now_s() < sv.next_calc)
        return;
    sv.next_calc = now_s() + 30;
    sats_pos();
    sv.n = sv.have_pos ? sats_passes(sv.lat, sv.lon, sv.alt, time(NULL), sv.order) : 0;
    if (sv.sel >= sv.n)
        sv.sel = sv.n ? sv.n - 1 : 0;
}

static void sats_open(void)
{
    gns.detail = true; /* the position is read while SATS is open */
    refresh_live();
    sv.listed = sats_load() >= 0;
    sv.sel = 0;
    sats_calc(true);
    scr = S_SATS;
}

static int sats_with_tle(double *oldest_days)
{
    int n = 0;

    *oldest_days = 0;
    for (int i = 0; i < sats_n; i++)
        if (sats[i].el) {
            double d = (time(NULL) - sats[i].epoch) / 86400.0;
            n++;
            if (d > *oldest_days)
                *oldest_days = d;
        }
    return n;
}

static void tle_fetch(void)
{
    if (sv.fetch > 0)
        return;
    sv.fetch = fork();
    if (sv.fetch == 0) {
        int fd = open(RUN_DIR "/tle.log", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
        }
        execl(TLE_FETCH, "linht-tle-fetch", (char *)NULL);
        _exit(127);
    }
    say(sv.fetch > 0 ? "fetching TLEs" : "cannot fetch TLEs");
    if (sv.fetch < 0)
        sv.fetch = 0;
}

static void hhmm(time_t t, char *out, size_t n)
{
    struct tm tm;

    localtime_r(&t, &tm);
    strftime(out, n, "%H:%M", &tm);
}

static void draw_sats(void)
{
    double old;
    int with = sats_with_tle(&old);
    time_t now = time(NULL);

    header("SATS");
    if (!sv.listed) {
        text(2, 14, C_BAD, "No satellite list");
        text(2, 26, C_DIM, SATS_LIST);
    } else if (!with) {
        text(2, 14, C_WARN, "No TLEs: # fetches them,");
        text(2, 26, C_DIM, "or copy them to");
        text(2, 38, C_DIM, SATS_TLE);
    } else if (!sv.have_pos) {
        text(2, 14, C_WARN, "No position: a GNSS fix,");
        text(2, 26, C_DIM, "or settings: qth: lat lon");
    } else if (!sv.n) {
        text(2, 14, C_DIM, "No pass in two days");
    }
    if (sv.n) { /* the header, its columns over those of the rows */
        text(2, 14, C_DIM, "Name");
        rtext(158, 14, C_DIM, "  AOS El Dur");
    }
    for (int r = 0; r < sv.n && r < 6; r++) {
        /* scrolls with the selection, under the header */
        int first = sv.sel > 5 ? sv.sel - 5 : 0, k = first + r;
        if (k >= sv.n)
            break;
        struct sat *s = &sats[sv.order[k]];
        bool on = s->aos <= now && now < s->los;
        char t[8];

        if (on)
            snprintf(t, sizeof(t), "now");
        else
            hhmm(s->aos, t, sizeof(t));
        kv(r + 1, k == sv.sel, s->name, on ? C_OK : C_VAL, "%5s %2.0f %2ldm", t, s->max_el,
           (long)((s->los - s->aos + 59) / 60));
    }
    if (sv.listed && with && sv.have_pos) {
        char b[30];
        if (old > 14)
            snprintf(b, sizeof(b), "TLEs %.0f days old: #", old);
        else
            snprintf(b, sizeof(b), "%s %.2f %.2f", sv.src, sv.lat, sv.lon);
        text(2, 14 + 12 * 7, old > 14 ? C_WARN : C_DIM, b);
    }
    footer(sv.fetch > 0 ? "fetching TLEs ..." : "ENT track  # TLE  ESC", NULL);
}

static void keys_sats(enum key k)
{
    switch (k) {
    case K_UP: if (sv.sel > 0) sv.sel--; break;
    case K_DOWN: if (sv.sel + 1 < sv.n) sv.sel++; break;
    case K_HASH: tle_fetch(); break;
    case K_ENT:
        if (sv.n) {
            sv.cur = sv.order[sv.sel];
            sv.trk_n = 0;
            sv.table = true; /* the numbers first, # draws the pass */
            scr = S_SAT;
        }
        break;
    case K_ESC:
        gns.detail = false;
        scr = S_MAIN;
        break;
    default: break;
    }
}

static int sat_mode(const struct sat *s)
{
    return !strcasecmp(s->mode, "USB") ? M_USB : !strcasecmp(s->mode, "LSB") ? M_LSB : M_FM;
}

static void sat_rx_stop(void)
{
    if (sv.rx)
        rx_stop();
    sv.rx = false;
}

/* the pass from AOS to LOS, computed once per pass */
static void sky_track(void)
{
    struct sat *s = &sats[sv.cur];
    struct sat_look l;

    if (sv.trk_sat == sv.cur && sv.trk_aos == s->aos && sv.trk_n)
        return;
    sv.trk_sat = sv.cur;
    sv.trk_aos = s->aos;
    sv.trk_n = 0;
    long len = (long)(s->los - s->aos), dt = len / 126 + 1;
    for (time_t t = s->aos; t <= s->los + dt && sv.trk_n < 128; t += dt)
        if (sats_look(sv.cur, sv.lat, sv.lon, sv.alt, t, &l)) {
            sv.trk_az[sv.trk_n] = (float)l.az;
            sv.trk_el[sv.trk_n] = (float)(l.el < 0 ? 0 : l.el);
            sv.trk_t[sv.trk_n++] = t;
        }
}

/* azimuth and elevation to the polar plot: the zenith in the middle */
#define SKY_X 49
#define SKY_Y 65
#define SKY_R 46
static void sky_xy(double az, double el, int *x, int *y)
{
    double r = SKY_R * (90 - (el < 0 ? 0 : el)) / 90, a = az * M_PI / 180;

    *x = SKY_X + (int)lround(r * sin(a));
    *y = SKY_Y - (int)lround(r * cos(a));
}

/* an antialiased circle line: each pixel's alpha falls off with its
 * distance from the radius (DrawCircleLines draws it aliased) */
static void aa_circle(int cx, int cy, float r, Color c)
{
    int n = (int)ceilf(r) + 2;

    for (int dy = -n; dy <= n; dy++)
        for (int dx = -n; dx <= n; dx++) {
            float e = fabsf(sqrtf((float)(dx * dx + dy * dy)) - r);
            if (e < 1.0f) {
                Color p = c;
                p.a = (unsigned char)lroundf(c.a * (1.0f - e));
                DrawPixel(cx + dx, cy + dy, p);
            }
        }
}

/* an antialiased filled disc, its edge pixels partly covered */
static void aa_disc(int cx, int cy, float r, Color c)
{
    int n = (int)ceilf(r) + 1;

    for (int dy = -n; dy <= n; dy++)
        for (int dx = -n; dx <= n; dx++) {
            float a = r + 0.5f - sqrtf((float)(dx * dx + dy * dy));
            if (a > 0) {
                Color p = c;
                p.a = (unsigned char)lroundf(c.a * (a > 1 ? 1 : a));
                DrawPixel(cx + dx, cy + dy, p);
            }
        }
}

/* a dashed line, 3 pixels on and 3 off, the pattern continued from *ph
 * across the segments of a track */
static void dash_line(int x0, int y0, int x1, int y1, Color c, float *ph)
{
    float dx = (float)(x1 - x0), dy = (float)(y1 - y0), len = sqrtf(dx * dx + dy * dy);
    int n = (int)ceilf(len);

    for (int i = 0; i <= n; i++) {
        float t = n ? (float)i / (float)n : 0;
        if (fmodf(*ph + t * len, 6.0f) < 3.0f)
            DrawPixel(x0 + (int)lroundf(t * dx), y0 + (int)lroundf(t * dy), c);
    }
    *ph += len;
}

static void draw_sky(const struct sat *s, const struct sat_look *l, time_t now)
{
    char b[32];
    int x, y, px = 0, py = 0;

    /* horizon, 30 and 60 degrees, the cross */
    aa_circle(SKY_X, SKY_Y, SKY_R, C_GRID);
    aa_circle(SKY_X, SKY_Y, SKY_R * 2.0f / 3, C_GRID);
    aa_circle(SKY_X, SKY_Y, SKY_R / 3.0f, C_GRID);
    for (int d = -SKY_R; d <= SKY_R; d += 3) {
        DrawPixel(SKY_X + d, SKY_Y, C_GRID);
        DrawPixel(SKY_X, SKY_Y + d, C_GRID);
    }
    text(SKY_X - 2, SKY_Y - SKY_R + 1, C_DIM, "N");
    text(SKY_X + SKY_R - 6, SKY_Y - 6, C_DIM, "E");
    text(SKY_X - 2, SKY_Y + SKY_R - 12, C_DIM, "S");
    text(SKY_X - SKY_R + 2, SKY_Y - 6, C_DIM, "W");
    /* the track: what was flown dashed and dim, what comes solid */
    sky_track();
    float ph = 0;
    for (int i = 0; i < sv.trk_n; i++) {
        sky_xy(sv.trk_az[i], sv.trk_el[i], &x, &y);
        if (i && sv.trk_t[i] < now)
            dash_line(px, py, x, y, C_DIM, &ph);
        else if (i)
            DrawLine(px, py, x, y, C_VAL);
        px = x, py = y;
    }
    /* the Sun and the Moon while they are up: an orange ring with rays, a
     * grey crescent, not to be taken for the satellite or its AOS */
    double baz, bel;
    if (sats_body(sv.lat, sv.lon, sv.alt, now, false, &baz, &bel) && bel > 0) {
        sky_xy(baz, bel, &x, &y);
        aa_circle(x, y, 2.5f, (Color){ 255, 140, 0, 255 });
        for (int k = 0; k < 4; k++) {
            int ux = k == 0 ? 1 : k == 1 ? -1 : 0, uy = k == 2 ? 1 : k == 3 ? -1 : 0;
            DrawPixel(x + 4 * ux, y + 4 * uy, (Color){ 255, 140, 0, 255 });
            DrawPixel(x + 5 * ux, y + 5 * uy, (Color){ 255, 140, 0, 255 });
        }
    }
    if (sats_body(sv.lat, sv.lon, sv.alt, now, true, &baz, &bel) && bel > 0) {
        sky_xy(baz, bel, &x, &y);
        DrawCircle(x, y, 3, C_DIM);
        DrawCircle(x + 2, y - 1, 3, C_BG);
    }
    if (l->el > 0) { /* the satellite */
        sky_xy(l->az, l->el, &x, &y);
        aa_disc(x, y, 1.8f, C_OK);
    }

    /* the numbers on the right */
    int tx = 100;
    if (now < s->aos)
        snprintf(b, sizeof(b), "AOS %ld:%02ld", (long)(s->aos - now) / 60, (long)(s->aos - now) % 60);
    else if (now < s->los)
        snprintf(b, sizeof(b), "LOS %ld:%02ld", (long)(s->los - now) / 60, (long)(s->los - now) % 60);
    else
        snprintf(b, sizeof(b), "over");
    text(tx, 14, now >= s->aos && now < s->los ? C_OK : C_VAL, b);
    snprintf(b, sizeof(b), "Az %3.0f", l->az);
    text(tx, 26, C_VAL, b);
    snprintf(b, sizeof(b), "El %4.1f", l->el);
    text(tx, 38, l->el > 0 ? C_OK : C_DIM, b);
    snprintf(b, sizeof(b), "max %2.0f", s->max_el);
    text(tx, 50, C_DIM, b);
    snprintf(b, sizeof(b), "%+.2fk", l->doppler / 1000);
    text(tx, 62, C_VAL, b);
    if (s->down >= F_MIN && s->down <= F_MAX) {
        long f = s->down + lround(l->doppler);
        snprintf(b, sizeof(b), "%ld.%04ld", f / 1000000, f / 100 % 10000);
        text(tx, 74, sv.rx ? C_OK : C_VAL, b);
        text(tx, 86, sv.rx ? C_OK : C_DIM, sv.rx ? (rx_pid > 0 ? "receiving" : "stopped") : s->mode);
    } else {
        text(tx, 74, C_BAD, "no RX");
    }
}

static void draw_sat(void)
{
    struct sat *s = &sats[sv.cur];
    struct sat_look l;
    time_t now = time(NULL);
    char b[32];

    header(s->name);
    if (!sv.have_pos || !sats_look(sv.cur, sv.lat, sv.lon, sv.alt, now, &l)) {
        text(2, 14, C_BAD, "No position or TLE");
        footer("ESC back", NULL);
        return;
    }
    if (!sv.table) {
        draw_sky(s, &l, now);
        footer(sv.rx ? "ENT stop  # table  ESC" : "ENT rx  # table  ESC", NULL);
        return;
    }
    if (now < s->aos)
        snprintf(b, sizeof(b), "AOS in %ld:%02ld", (long)(s->aos - now) / 60, (long)(s->aos - now) % 60);
    else if (now < s->los)
        snprintf(b, sizeof(b), "LOS in %ld:%02ld", (long)(s->los - now) / 60, (long)(s->los - now) % 60);
    else
        snprintf(b, sizeof(b), "pass over");
    kv(0, false, "Pass", now >= s->aos && now < s->los ? C_OK : C_VAL, "%s", b);
    kv(1, false, "Az / El", l.el > 0 ? C_OK : C_DIM, "%3.0f / %4.1f", l.az, l.el);
    kv(2, false, "Range", C_VAL, "%.0f km", l.range);
    kv(3, false, "Doppler", C_VAL, "%+.2f kHz", l.doppler / 1000);
    if (s->down >= F_MIN && s->down <= F_MAX) {
        long f = s->down + lround(l.doppler);
        kv(4, false, s->mode, sv.rx ? C_OK : C_VAL, "%ld.%06ld", f / 1000000, f % 1000000);
    } else {
        kv(4, false, "Downlink", C_BAD, "outside 356-512");
    }
    if (s->up)
        kv(5, false, "Uplink", C_DIM, "%ld.%06ld", s->up / 1000000, s->up % 1000000);
    if (sv.rx)
        kv(6, false, "State", rx_pid > 0 ? C_OK : C_BAD, rx_pid > 0 ? "receiving" : "stopped (%d)",
           rx_status);
    footer(sv.rx ? "ENT stop  # sky  ESC back" : "ENT receive  # sky  ESC", NULL);
}

static void keys_sat(enum key k)
{
    struct sat *s = &sats[sv.cur];
    struct sat_look l;

    if (k == K_ESC) {
        sat_rx_stop();
        scr = S_SATS;
    } else if (k == K_HASH) {
        sv.table = !sv.table;
    } else if (k == K_ENT && sv.rx) {
        sat_rx_stop();
    } else if (k == K_ENT && s->down >= F_MIN && s->down <= F_MAX && sv.have_pos &&
               sats_look(sv.cur, sv.lat, sv.lon, sv.alt, time(NULL), &l)) {
        if (rf_rx_open(s->down + lround(l.doppler)) != 0) {
            rf_close();
            say("SX1255 init failed");
            return;
        }
        rx_spawn(sat_mode(s));
        sv.rx = true;
        sv.next_tune = now_s() + 0.5;
    }
}

/* from the main loop: passes, Doppler, the TLE download */
static void sats_tick(void)
{
    int st_;

    if (sv.fetch > 0 && waitpid(sv.fetch, &st_, WNOHANG) == sv.fetch) {
        sv.fetch = 0;
        bool ok = WIFEXITED(st_) && WEXITSTATUS(st_) == 0;
        say(ok ? "TLEs updated" : "TLE fetch failed");
        if (ok) {
            sv.listed = sats_load() >= 0;
            sats_calc(true);
        }
    }
    if (scr == S_SATS || scr == S_SAT)
        sats_calc(false);
    if (scr == S_SAT && sv.rx && rf_open && now_s() >= sv.next_tune) {
        struct sat_look l;
        sv.next_tune = now_s() + 0.5;
        if (sats_look(sv.cur, sv.lat, sv.lon, sv.alt, time(NULL), &l))
            sx_tune(sats[sv.cur].down + lround(l.doppler));
    }
}

/* ---- MSG: the messages of M17 and TETRA, in the database ---- */

#define ML_MAX 50  /* newest messages in the list */
#define ML_ROWS 8

static struct {
    int id;
    bool read, sent;
    char proto[8], src[16], dst[16];
    char text[40];   /* the start */
    long long ts;
} ml[ML_MAX];
static int ml_n, ml_sel, ml_top; /* row 0 is "New message" */
static struct {
    int id;
    char proto[8], src[16], dst[16];
    char text[SMS_MAX * 6 + 1];
    long long ts;
    int scroll;       /* first line shown */
    bool sent;
} mv;
static char reply_to[10]; /* a reply: the M17 callsign or the TETRA ISSI it goes to */

/* control characters become spaces, UTF-8 stays: the font has Latin and
 * Cyrillic, text_s draws '?' for what it lacks */
static void printable(char *s)
{
    for (unsigned char *p = (unsigned char *)s; *p; p++)
        if (*p < 0x20)
            *p = ' ';
}

static bool own_src(const char *proto, const char *src)
{
    if (!strcmp(proto, "TETRA")) {
        tetra_ident_load();
        return tetra_issi() && atol(src) == tetra_issi();
    }
    return !strcasecmp(src, cfg.call);
}

static void ml_load(void)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *q = NULL;

    ml_n = 0;
    if (sqlite3_open_v2(MSG_DB, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT id, protocol, source, destination, message, read, timestamp "
                           "FROM messages ORDER BY id DESC LIMIT ?", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int(q, 1, ML_MAX);
        while (ml_n < ML_MAX && sqlite3_step(q) == SQLITE_ROW) {
            const char *c[4];
            for (int k = 0; k < 4; k++) {
                c[k] = (const char *)sqlite3_column_text(q, k + 1);
                if (!c[k])
                    c[k] = "";
            }
            ml[ml_n].id = sqlite3_column_int(q, 0);
            snprintf(ml[ml_n].proto, sizeof(ml[0].proto), "%.7s", c[0]);
            snprintf(ml[ml_n].src, sizeof(ml[0].src), "%.15s", c[1]);
            snprintf(ml[ml_n].dst, sizeof(ml[0].dst), "%.15s", c[2]);
            utf8_cut(ml[ml_n].text, sizeof(ml[0].text), c[3], 39);
            printable(ml[ml_n].text);
            ml[ml_n].read = sqlite3_column_int(q, 4) != 0;
            ml[ml_n].ts = sqlite3_column_int64(q, 5);
            ml[ml_n].sent = own_src(ml[ml_n].proto, ml[ml_n].src);
            ml_n++;
        }
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
    if (ml_sel > ml_n)
        ml_sel = ml_n;
}

static void msgs_open(void)
{
    ml_sel = 0;
    ml_top = 0;
    ml_load();
    scr = S_MSGS;
}

/* one message: loaded, and marked read */
static int msg_back = 0; /* where ESC leaves a message: S_RX if opened from there, else the list */

static bool mv_open(int id)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *q = NULL;
    bool ok = false;

    if (sqlite3_open(MSG_DB, &db) != SQLITE_OK) {
        sqlite3_close(db);
        return false;
    }
    if (sqlite3_prepare_v2(db, "SELECT protocol, source, destination, message, timestamp FROM messages "
                           "WHERE id = ?", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int(q, 1, id);
        if (sqlite3_step(q) == SQLITE_ROW) {
            const char *c[4];
            for (int k = 0; k < 4; k++) {
                c[k] = (const char *)sqlite3_column_text(q, k);
                if (!c[k])
                    c[k] = "";
            }
            mv.id = id;
            snprintf(mv.proto, sizeof(mv.proto), "%.7s", c[0]);
            snprintf(mv.src, sizeof(mv.src), "%.15s", c[1]);
            snprintf(mv.dst, sizeof(mv.dst), "%.15s", c[2]);
            snprintf(mv.text, sizeof(mv.text), "%s", c[3]);
            printable(mv.text);
            mv.ts = sqlite3_column_int64(q, 4);
            mv.sent = own_src(mv.proto, mv.src);
            mv.scroll = 0;
            ok = true;
        }
    }
    sqlite3_finalize(q);
    q = NULL;
    if (ok && sqlite3_prepare_v2(db, "UPDATE messages SET read = 1 WHERE id = ?", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int(q, 1, id);
        sqlite3_step(q);
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
    refresh_msg(); /* the count on the tile */
    return ok;
}

static bool mv_delete(int id)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *q = NULL;
    bool ok = false;

    if (sqlite3_open(MSG_DB, &db) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "DELETE FROM messages WHERE id = ?", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_int(q, 1, id);
        ok = sqlite3_step(q) == SQLITE_DONE;
    }
    sqlite3_finalize(q);
    sqlite3_close(db);
    refresh_msg();
    return ok;
}

static void when(long long ts, char *out, size_t n)
{
    time_t t = (time_t)ts, now = time(NULL);
    struct tm a, b;

    localtime_r(&t, &a);
    localtime_r(&now, &b);
    if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday)
        strftime(out, n, "%H:%M", &a);
    else
        strftime(out, n, "%d.%m. %H:%M", &a);
}

static void draw_msgs(void)
{
    header("MSG");
    if (ml_sel < ml_top)
        ml_top = ml_sel;
    if (ml_sel >= ml_top + ML_ROWS)
        ml_top = ml_sel - ML_ROWS + 1;
    for (int r = 0; r < ML_ROWS && ml_top + r <= ml_n; r++) {
        int i = ml_top + r, y = 14 + 12 * r;
        char line[40];

        if (i == ml_sel)
            rect(0, y - 1, W, 12, C_SEL);
        if (i == 0) {
            text(2, y, C_OK, tsms.text[0] ? "Continue draft" : "New message");
            continue;
        }
        const typeof(ml[0]) *it = &ml[i - 1];
        snprintf(line, sizeof(line), "%s%.9s", it->sent ? "\u25b6" : "", it->sent ? it->dst : it->src);
        text(2, y, it->read ? C_DIM : C_WARN, line);
        utf8_cut(line, sizeof(line), it->text, 15);
        text(2 + 11 * FW, y, i == ml_sel || !it->read ? C_TXT : C_DIM, line);
    }
    footer(ml_sel ? "ENT read  P1 del  ESC" : "ENT write  ESC back", NULL);
}

/* the text wrapped at words, 26 columns: the lines, or how many */
static int wrap(const char *t, int first, int rows, int y0)
{
    const int cols = 26;
    const char *p = t;
    int line = 0;
    char b[26 * 4 + 1];

    while (*p) {
        while (*p == ' ')
            p++;
        if (!*p)
            break;
        /* cols characters at most (UTF-8), broken at the last space */
        const char *e = p, *sp = NULL;
        for (int c = 0; *e && *e != '\n' && c < cols; c++) {
            if (*e == ' ')
                sp = e;
            e = utf8_next(e);
        }
        if (*e && *e != '\n' && *e != ' ' && sp)
            e = sp;
        int n = (int)(e - p);
        if (line >= first && line < first + rows) {
            utf8_cut(b, sizeof(b), p, n); /* n bytes hold at most n characters */
            b[n < (int)sizeof(b) ? n : (int)sizeof(b) - 1] = '\0';
            text(2, y0 + 12 * (line - first), C_TXT, b);
        }
        line++;
        p += n;
        if (*p == '\n')
            p++;
    }
    return line;
}

static bool tetra_reply_ok(void);

static void draw_msg(void)
{
    char w[24];

    header(mv.proto[0] == 'T' ? "SDS" : mv.proto[0] == 'D' ? "PAGE" : "SMS");
    when(mv.ts, w, sizeof(w));
    kv(0, false, mv.sent ? "To" : "From", C_VAL, "%s", mv.sent ? mv.dst : mv.src);
    if (mv.sent) {
        kv(1, false, "Sent", C_DIM, "%s", w);
    } else { /* the destination left, the time right: not one over the other */
        text(2, 14 + 12, C_DIM, "To");
        text(2 + 3 * FW, 14 + 12, C_DIM, mv.dst);
        rtext(158, 14 + 12, C_DIM, w);
    }
    int lines = wrap(mv.text, 0, 0, 0); /* counted only */
    if (mv.scroll > lines - 6)
        mv.scroll = lines > 6 ? lines - 6 : 0;
    wrap(mv.text, mv.scroll, 6, 14 + 12 * 2);
    bool more = mv.scroll + 6 < lines;
    bool m17 = (!strcmp(mv.proto, "M17") && !mv.sent && sms_call_valid(mv.src)) || tetra_reply_ok();
    footer(m17 ? (more ? "ENT reply P1 del \u25bc more" : "ENT reply  P1 del  ESC")
               : (more ? "P1 del  \u25bc more  ESC" : "P1 del  ESC back"), NULL);
}

static void keys_msgs(enum key k)
{
    switch (k) {
    case K_UP: if (ml_sel > 0) ml_sel--; break;
    case K_DOWN: if (ml_sel < ml_n) ml_sel++; break;
    case K_ENT:
        if (ml_sel == 0) { /* write: first the mode it goes out with */
            via_sel = msg_via;
            scr = S_MVIA;
        } else if (mv_open(ml[ml_sel - 1].id)) {
            scr = S_MSG;
        }
        break;
    case K_LEFT:
        if (ml_sel > 0 && mv_open(ml[ml_sel - 1].id))
            scr = S_MDEL;
        break;
    case K_ESC: scr = S_MAIN; break;
    default: break;
    }
}

/* ---- LOG: what was heard and sent (log.c), newest first ---- */

#define LG_MAX 200 /* rows in the list */
#define LG_ROWS 8
static struct log_row lg_rows[LG_MAX];
static int lg_n, lg_sel, lg_top, lg_scroll;

static void log_open(void)
{
    lg_n = log_list(NULL, 0, LG_MAX, lg_rows);
    if (lg_n < 0)
        lg_n = 0;
    lg_sel = lg_top = 0;
    scr = S_LOG;
}

/* "TETRA TMO" as "T/TMO": the short name of the mode */
static const char *log_mode(const char *m)
{
    for (int i = 0; i < M_COUNT; i++)
        if (!strcmp(m, modes[i].name))
            return modes[i].tile;
    return m;
}

static void log_dur(int d, char *out, size_t n)
{
    if (d < 60)
        snprintf(out, n, "%d s", d);
    else if (d < 3600)
        snprintf(out, n, "%d:%02d", d / 60, d % 60);
    else
        snprintf(out, n, "%d:%02d:%02d", d / 3600, d / 60 % 60, d % 60);
}

static void draw_log(void)
{
    header("LOG");
    if (!lg_n) {
        text(2, 26, C_DIM, "nothing logged yet");
        footer("ESC back", NULL);
        return;
    }
    if (lg_sel < lg_top)
        lg_top = lg_sel;
    if (lg_sel >= lg_top + LG_ROWS)
        lg_top = lg_sel - LG_ROWS + 1;
    for (int k = 0; k < LG_ROWS && lg_top + k < lg_n; k++) {
        const struct log_row *x = &lg_rows[lg_top + k];
        int y = 14 + 12 * k;
        char t[8], who[40], line[48];
        time_t ts = (time_t)x->ts;
        struct tm m;

        if (lg_top + k == lg_sel)
            rect(0, y - 1, W, 12, C_SEL);
        localtime_r(&ts, &m);
        strftime(t, sizeof(t), "%H:%M", &m);
        if (!strcmp(x->dir, "tx"))
            snprintf(who, sizeof(who), "\u25b6 sent");
        else if (x->src[0])
            snprintf(who, sizeof(who), "%s", x->src);
        else if (x->text[0])
            snprintf(who, sizeof(who), "%s", x->text);
        else
            snprintf(who, sizeof(who), "signal");
        text(2, y, C_DIM, t);
        snprintf(line, sizeof(line), "%-5.5s", log_mode(x->mode));
        text(2 + 6 * FW, y, C_WARN, line);
        utf8_cut(line, sizeof(line), who, 14);
        text(2 + 12 * FW, y, C_TXT, line);
    }
    footer("ENT details  P1 del  ESC", NULL);
}

/* the rows of one entry: label and value, as many as it has */
static int logv_lines(const struct log_row *x, char lab[][10], char val[][64], int max)
{
    int n = 0;
    char b[64];
    time_t ts = (time_t)x->ts;
    struct tm m;

#define ADD(L, ...)                                                                                           \
    do {                                                                                                      \
        if (n < max) {                                                                                        \
            snprintf(lab[n], 10, "%s", L);                                                                    \
            snprintf(val[n], 64, __VA_ARGS__);                                                                \
            n++;                                                                                              \
        }                                                                                                     \
    } while (0)
    localtime_r(&ts, &m);
    strftime(b, sizeof(b), "%d.%m.%y %H:%M:%S", &m);
    ADD("Time", "%s", b);
    ADD("Mode", "%s %s", x->mode, !strcmp(x->dir, "tx") ? "sent" : "heard");
    if (x->freq > 0)
        ADD("Freq", "%ld.%04ld MHz", x->freq / 1000000, x->freq % 1000000 / 100);
    if (x->src[0])
        ADD(!strcmp(x->dir, "tx") ? "Own" : "From", "%s", x->src);
    if (x->dst[0])
        ADD("To", "%s", x->dst);
    if (x->dur > 0) {
        log_dur(x->dur, b, sizeof(b));
        ADD("Length", "%s", b);
    }
    if (x->can >= 0)
        ADD("CAN", "%d", x->can);
    if (x->kind[0])
        ADD("Type", "%s", x->kind);
    if (x->via[0])
        ADD("Via", "%s", x->via);
    if (x->cell[0])
        ADD("Cell", "%s", x->cell);
    if (x->chan[0])
        ADD("Channel", "%s", x->chan);
    if (x->bad >= 0)
        ADD("Bad fr.", "%.1f %%", x->bad);
    if (x->pos) {
        ADD("Lat", "%.5f%c", fabs(x->lat), x->lat < 0 ? 'S' : 'N');
        ADD("Lon", "%.5f%c", fabs(x->lon), x->lon < 0 ? 'W' : 'E');
        double km, az;
        if (own_bearing(x->lat, x->lon, &km, &az))
            ADD("Dist", km < 10 ? "%.1f km %03.0f\u00b0" : "%.0f km %03.0f\u00b0", km, az);
    }
#undef ADD
    return n;
}

static void draw_logv(void)
{
    char lab[20][10], val[20][64];
    const struct log_row *x = &lg_rows[lg_sel];
    int n = logv_lines(x, lab, val, 20);
    int text_rows = x->text[0] ? wrap(x->text, 0, 0, 0) : 0; /* counted only */
    int total = n + text_rows;

    header("LOG");
    if (lg_scroll > total - LG_ROWS)
        lg_scroll = total > LG_ROWS ? total - LG_ROWS : 0;
    for (int k = 0; k < LG_ROWS && lg_scroll + k < n; k++)
        kv(k, false, lab[lg_scroll + k], C_VAL, "%s", val[lg_scroll + k]);
    if (text_rows) { /* the text under the values, wrapped */
        int first = lg_scroll > n ? lg_scroll - n : 0, at = n - lg_scroll > 0 ? n - lg_scroll : 0;
        if (at < LG_ROWS)
            wrap(x->text, first, LG_ROWS - at, 14 + 12 * at);
    }
    footer(lg_scroll + LG_ROWS < total ? "P1 del  \u25bc more  ESC" : "P1 del  ESC back", NULL);
}

static void keys_log(enum key k)
{
    switch (k) {
    case K_UP: if (lg_sel > 0) lg_sel--; break;
    case K_DOWN: if (lg_sel < lg_n - 1) lg_sel++; break;
    case K_ENT:
        if (lg_n) {
            lg_scroll = 0;
            scr = S_LOGV;
        }
        break;
    case K_LEFT:
        if (lg_n)
            scr = S_LDEL;
        break;
    case K_ESC: scr = S_MAIN; break;
    default: break;
    }
}

static void keys_logv(enum key k)
{
    switch (k) {
    case K_UP: if (lg_scroll > 0) lg_scroll--; break;
    case K_DOWN: lg_scroll++; break; /* draw_logv keeps the last rows */
    case K_LEFT: scr = S_LDEL; break;
    case K_ESC: scr = S_LOG; break;
    default: break;
    }
}

/* delete the selected entry? From the list or from its details */
static void draw_ldel(void)
{
    const struct log_row *x = &lg_rows[lg_sel];
    char t[24];
    time_t ts = (time_t)x->ts;
    struct tm m;

    header("DELETE?");
    localtime_r(&ts, &m);
    strftime(t, sizeof(t), "%d.%m.%y %H:%M", &m);
    kv(0, false, "Time", C_VAL, "%s", t);
    kv(1, false, "Mode", C_VAL, "%s", x->mode);
    if (x->src[0] || x->text[0])
        kv(2, false, !strcmp(x->dir, "tx") ? "Own" : "From", C_VAL, "%.20s", x->src[0] ? x->src : x->text);
    footer("ENT delete  ESC keep", NULL);
}

static void keys_ldel(enum key k)
{
    if (k == K_ENT) {
        say(log_delete(NULL, lg_rows[lg_sel].id) ? "deleted" : "delete failed");
        int keep = lg_sel;
        lg_n = log_list(NULL, 0, LG_MAX, lg_rows);
        if (lg_n < 0)
            lg_n = 0;
        lg_sel = keep < lg_n ? keep : lg_n ? lg_n - 1 : 0;
        scr = S_LOG;
    } else if (k == K_ESC) {
        scr = S_LOG;
    }
}

/* an SDS from a station with an ISSI (digits only), not one of ours */
static bool tetra_reply_ok(void)
{
    size_t n = strlen(mv.src);
    if (strcmp(mv.proto, "TETRA") || mv.sent || !n || n > 8)
        return false;
    for (size_t i = 0; i < n; i++)
        if (mv.src[i] < '0' || mv.src[i] > '9')
            return false;
    return atol(mv.src) > 0;
}

static void keys_msg(enum key k)
{
    switch (k) {
    case K_UP: if (mv.scroll > 0) mv.scroll--; break;
    case K_DOWN: mv.scroll++; break; /* draw_msg keeps the last lines */
    case K_LEFT: scr = S_MDEL; break;
    case K_ENT:
        if (!strcmp(mv.proto, "M17") && !mv.sent && sms_call_valid(mv.src)) {
            snprintf(reply_to, sizeof(reply_to), "%.9s", mv.src);
            start_mode(M_M17);
            sms_init_as(&tsms, SMS_MAX, false, "");
            scr = S_TWRITE;
        } else if (tetra_reply_ok()) {
            /* the TETRA mode it came in is not stored: the one running, else
             * the last of SEND WITH, else DMO */
            int m = is_tetra(st.mode) ? st.mode : is_tetra(via_mode[msg_via]) ? via_mode[msg_via] : M_DMO;
            snprintf(reply_to, sizeof(reply_to), "%.8s", mv.src);
            start_mode(m);
            sms_init_as(&tsms, SDS_TEXT_MAX, false, "");
            scr = S_TWRITE;
        }
        break;
    case K_ESC:
        if (msg_back == S_RX && tt.pid > 0) {
            msg_back = 0;
            scr = S_RX;
            break;
        }
        msg_back = 0;
        ml_load();
        scr = S_MSGS;
        break;
    default: break;
    }
}

static void draw_mvia(void)
{
    header("SEND WITH");
    for (int i = 0; i < VIA_N; i++) {
        int y = 14 + 12 * i;
        if (i == via_sel)
            rect(0, y - 1, W, 12, C_SEL);
        text(2, y, via_mode[i] < 0 ? C_DIM : C_TXT, via_name[i]);
        if (via_mode[i] < 0)
            rtext(158, y, C_DIM, "not yet");
        else if (i == msg_via)
            rtext(158, y, C_DIM, "last");
    }
    footer("ENT write  ESC back", NULL);
}

/* the mode starts, and the text is written in it: to M17 the destination of
 * the settings, to TETRA the group, both can be changed before sending */
static void keys_mvia(enum key k)
{
    switch (k) {
    case K_UP: via_sel = (via_sel + VIA_N - 1) % VIA_N; break;
    case K_DOWN: via_sel = (via_sel + 1) % VIA_N; break;
    case K_ENT:
        if (via_mode[via_sel] < 0) {
            say("DAPNET: not yet");
            break;
        }
        msg_via = via_sel;
        reply_to[0] = '\0';
        start_mode(via_mode[via_sel]); /* saves msg_via with the mode */
        scr = S_TWRITE;
        break;
    case K_ESC: scr = S_MSGS; break;
    default: break;
    }
}

static void draw_mdel(void)
{
    header("DELETE?");
    kv(0, false, mv.sent ? "To" : "From", C_VAL, "%s", mv.sent ? mv.dst : mv.src);
    wrap(mv.text, 0, 6, 14 + 12);
    footer("ENT delete  ESC keep", NULL);
}

static void keys_mdel(enum key k)
{
    if (k == K_ENT) {
        say(mv_delete(mv.id) ? "deleted" : "delete failed");
        if (mv.id == tt.info_msg) { /* the bottom line of the mode window was it */
            tt.info_msg = 0;
            tt.info[3][0] = '\0';
        }
        ml_load();
        scr = msg_back == S_RX && tt.pid > 0 ? S_RX : S_MSGS;
        msg_back = 0;
    } else if (k == K_ESC) {
        scr = S_MSG;
    }
}

/* CARI: linht-cari owns the SX1255 while this screen is open */
static void remote_open(void)
{
    if (tt.pid > 0)
        tetra_stop(); /* the radio mode lets go of the chip */
    memset(remote_l, 0, sizeof(remote_l));
    tetra_start(M_REMOTE);
    scr = S_REMOTE;
}

static void draw_remote(void)
{
    header("CARI");
    if (tt.pid > 0 && tt.mode == M_REMOTE) {
        for (int i = 0; i < 7; i++)
            text(2, 14 + 12 * i, i == 1 ? C_VAL : C_TXT, remote_l[i]);
    } else {
        kv(0, false, "State", C_BAD, "stopped (%d)", rx_status);
    }
    if (tt.tx && tt.pid > 0) {
        rect(0, 116, W, 12, C_BAD);
        text(2, 116, C_TXT, "TX  (from the master)");
        return;
    }
    footer(tt.pid > 0 ? "CARI slave  ESC stop" : "ENT start  ESC back", NULL);
}

static void keys_remote(enum key k)
{
    if (k == K_ESC) {
        if (tt.pid > 0 && tt.mode == M_REMOTE)
            tetra_stop();
        scr = S_MAIN;
    } else if (k == K_ENT && tt.pid <= 0) {
        remote_open();
    }
}

/* a callsign to transmit with, not the one of a fresh image */
static bool call_set(void)
{
    return sms_call_valid(cfg.call) && isalnum((unsigned char)cfg.call[0]) &&
           strcmp(cfg.call, "L1NHT") && strcmp(cfg.call, "N0CALL");
}

/*
 * FART: its own screen, fart-field-ui, takes over the display (fart.c).
 * This screen stays until systemd ends the menu. settings: fart of
 * settings.yaml is for the first start, then the UI keeps its settings.
 */
static double fart_since;
static const char *handed = "FART"; /* who gets the display */

static void fart_open(void)
{
    struct fart_set s;
    const char *why = "";

    if (access(FART_BIN, X_OK) != 0 || access(FART_UI_BIN, X_OK) != 0) {
        say("FART is not in this image");
        return;
    }
    if (!call_set()) {
        say("set the callsign in Setup");
        return;
    }
    if (tt.pid > 0)
        tetra_stop(); /* the radio mode lets go of the chip */
    char *t = read_file(SETTINGS_FILE), *b = t ? yaml_block(t, "fart") : NULL;
    s.hz = (long)yaml_num(b, "freq", 438100000);
    s.profile = (int)yaml_num(b, "profile", 1);
    s.level = (int)yaml_num(b, "tx_level", 0);
    free(b);
    free(t);
    if (!fart_start(cfg.call, cfg.freq_corr, &s, &why)) {
        say(why);
        return;
    }
    handed = "FART";
    fart_since = now_s();
    scr = S_FART;
}

static void draw_fart(void)
{
    header(handed);
    text(2, 14 + 12 * 2, C_DIM, "starting...");
    footer("", NULL);
}

/*
 * EXTRA > Signal: linht-siggen, controlled over pipes. Its output stays on
 * until ENT, ESC or the end of the menu, without a time limit: the display
 * stays lit and says so in red.
 */
#define SIG_BIN "/usr/bin/linht-siggen"
static const char *const sig_kind[] = { "cw", "fm", "sweep" }, *const sig_label[] = { "carrier", "FM tone", "sweep" };
static const int sig_tone[] = { 100, 400, 700, 1000, 1750, 2000, 3000 }, sig_dev[] = { 500, 1000, 1500, 2500, 3000, 5000 },
                 sig_span[] = { 5000, 10000, 25000, 50000, 100000 };
static const float sig_time[] = { 0.1f, 0.2f, 0.5f, 1, 2, 5, 10 };
#define COUNT(a) (int)(sizeof(a) / sizeof((a)[0]))
static struct {
    pid_t pid;
    int in, out;
    char buf[512], err[28];
    size_t len;
    double seen, since; /* its last line, the output on since */
    bool on, want;      /* on the air, ENT has switched it on */
    /* what is set, it stays while the menu runs */
    int sel, kind, power, tone, dev, span, time;
    long hz;
    char typed[12];
} sig = { .in = -1, .out = -1, .tone = 3, .dev = 3, .span = 2, .time = 3, .hz = 433500000 };

static void sig_cmd(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void sig_cmd(const char *fmt, ...)
{
    char b[128];
    va_list ap;

    if (sig.in < 0)
        return;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (write(sig.in, b, (size_t)n) != n)
        sig.seen = 0; /* ended in sig_poll */
}

static void sig_send(void)
{
    sig_cmd("kind %s\nfreq %ld\npower %g\n", sig_kind[sig.kind], sig.hz, (double)cal_txlev_w[sig.power]);
    sig_cmd("tone %d\ndev %d\nspan %d\ntime %g\n", sig_tone[sig.tone], sig_dev[sig.dev], sig_span[sig.span],
            (double)sig_time[sig.time]);
}

/* it is gone: the transmitter off, whatever happened to it */
static void sig_gone(void)
{
    if (sig.in >= 0)
        close(sig.in);
    if (sig.out >= 0)
        close(sig.out);
    sig.in = sig.out = -1;
    sig.pid = 0;
    sig.on = sig.want = false;
    sig.len = 0;
    system(TX_OFF);
}

static void sig_open(void)
{
    int a[2], b[2];
    char ppm[16], mix[16], dac[8], dc[40];

    if (access(SIG_BIN, X_OK) != 0) {
        say("not in this image");
        return;
    }
    if (tt.pid > 0)
        tetra_stop(); /* the radio mode lets go of the chip */
    system("systemctl stop linht-zmq-proxy.service");
    sig.err[0] = sig.typed[0] = '\0';
    sig.on = sig.want = false;
    if (pipe2(a, O_CLOEXEC) != 0)
        return;
    if (pipe2(b, O_CLOEXEC) != 0) {
        close(a[0]);
        close(a[1]);
        return;
    }
    snprintf(ppm, sizeof(ppm), "%.3f", cfg.freq_corr);
    snprintf(mix, sizeof(mix), "%.1f", cfg.mix);
    snprintf(dac, sizeof(dac), "%d", (int)cfg.dac);
    snprintf(dc, sizeof(dc), "%.4f%+.4fj", cfg.i_dc, cfg.q_dc);
    sig.pid = fork();
    if (sig.pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        sound_wait();
        dup2(a[0], STDIN_FILENO);
        dup2(b[1], STDOUT_FILENO);
        execl(SIG_BIN, "linht-siggen", "-x", ppm, "-M", mix, "-d", dac, "-o", dc, (char *)NULL);
        _exit(127);
    }
    close(a[0]);
    close(b[1]);
    sig.in = a[1];
    sig.out = b[0];
    fcntl(sig.in, F_SETFL, O_NONBLOCK);
    fcntl(sig.out, F_SETFL, O_NONBLOCK);
    sig.seen = now_s();
    scr = S_SIG;
    if (sig.pid < 0) {
        sig_gone();
        snprintf(sig.err, sizeof(sig.err), "cannot start");
        return;
    }
    sig_send();
}

static void sig_close(void)
{
    if (sig.pid > 0) {
        sig_cmd("out 0\nquit\n");
        kill(sig.pid, SIGTERM);
        for (int i = 0; i < 60 && sig.pid > 0; i++) {
            if (waitpid(sig.pid, NULL, WNOHANG) == sig.pid)
                sig.pid = 0;
            else
                usleep(50 * 1000);
        }
        if (sig.pid > 0) {
            kill(sig.pid, SIGKILL);
            waitpid(sig.pid, NULL, 0);
        }
    }
    sig_gone();
    system("systemctl start linht-zmq-proxy.service");
}

static void sig_line(const char *l)
{
    bool was = sig.on;

    sig.seen = now_s();
    if (!strncmp(l, "TX on", 5) || !strcmp(l, "STAT on")) {
        sig.on = true;
    } else if (!strncmp(l, "TX off", 6)) {
        sig.on = sig.want = false;
    } else if (!strcmp(l, "STAT off")) {
        sig.on = false;
    } else if (!strncmp(l, "ERR ", 4)) {
        snprintf(sig.err, sizeof(sig.err), "%.26s", l + 4);
        if (!sig.on)
            sig.want = false;
    }
    if (sig.on && !was)
        sig.since = now_s();
    if (sig.on != was)
        need_draw = true;
}

static void sig_poll(void)
{
    ssize_t n;
    char *nl;

    if (sig.pid <= 0)
        return;
    while ((n = read(sig.out, sig.buf + sig.len, sizeof(sig.buf) - 1 - sig.len)) > 0) {
        sig.len += (size_t)n;
        sig.buf[sig.len] = '\0';
        while ((nl = strchr(sig.buf, '\n'))) {
            *nl = '\0';
            sig_line(sig.buf);
            sig.len -= (size_t)(nl + 1 - sig.buf);
            memmove(sig.buf, nl + 1, sig.len + 1);
        }
        if (sig.len == sizeof(sig.buf) - 1)
            sig.len = 0;
    }
    if (!sound_ready())
        sig.seen = now_s(); /* it waits in sound_wait */
    if (waitpid(sig.pid, NULL, WNOHANG) == sig.pid) {
        sig_gone();
        if (!sig.err[0])
            snprintf(sig.err, sizeof(sig.err), "it has stopped");
        need_draw = true;
    } else if (now_s() - sig.seen > 6) {
        kill(sig.pid, SIGKILL);
        waitpid(sig.pid, NULL, 0);
        sig_gone();
        snprintf(sig.err, sizeof(sig.err), "no answer, stopped");
        need_draw = true;
    }
}

static int sig_rows(void)
{
    return sig.kind ? 5 : 3;
}

static void draw_sig(void)
{
    header("SIGNAL");
    kv(0, sig.sel == 0, "Signal", C_VAL, "\u25c0 %s \u25b6", sig_label[sig.kind]);
    if (sig.typed[0])
        kv(1, sig.sel == 1, "Frequency", C_WARN, "%s_", sig.typed);
    else
        kv(1, sig.sel == 1, "Frequency", C_VAL, "%ld.%04ld", sig.hz / 1000000, sig.hz % 1000000 / 100);
    kv(2, sig.sel == 2, "Power", C_VAL, "\u25c0 %g W \u25b6", (double)cal_txlev_w[sig.power]);
    if (sig.kind == 1) {
        kv(3, sig.sel == 3, "Tone", C_VAL, "\u25c0 %d Hz \u25b6", sig_tone[sig.tone]);
        kv(4, sig.sel == 4, "Deviation", C_VAL, "\u25c0 %g kHz \u25b6", sig_dev[sig.dev] / 1e3);
    } else if (sig.kind == 2) {
        kv(3, sig.sel == 3, "Span", C_VAL, "\u25c0 %d kHz \u25b6", sig_span[sig.span] / 1000);
        kv(4, sig.sel == 4, "Time", C_VAL, "\u25c0 %g s \u25b6", (double)sig_time[sig.time]);
    }
    if (sig.on) {
        char t[32];
        unsigned s = (unsigned)(now_s() - sig.since);
        /* red all the time, the border blinks */
        rect(0, 78, W, 34, (int)(now_s() * 2) % 2 ? C_TXT : C_BAD);
        rect(2, 80, W - 4, 30, (Color){ 190, 0, 0, 255 });
        ctext(83, C_TXT, "! TRANSMITTING !");
        snprintf(t, sizeof(t), "no time limit  %u:%02u", s / 60 % 10000, s % 60);
        ctext(96, C_TXT, t);
    } else if (sig.err[0]) {
        text(2, 90, C_BAD, sig.err);
    } else if (sig.want) {
        text(2, 90, C_WARN, "starting...");
    } else {
        text(2, 84, C_BAD, "ENT transmits until you");
        text(2, 96, C_BAD, "stop it. Antenna or load!");
    }
    footer(sig.typed[0] ? "* .  P1 del  ENT ok  ESC" : sig.on ? "ENT off  " AR_LR " change  ESC" : "ENT on  " AR_LR " change  ESC",
           NULL);
}

static void keys_sig(enum key k)
{
    size_t n = strlen(sig.typed);

    if (n || (k >= K_0 && k <= K_9)) {
        sig.sel = 1;
        if (k >= K_0 && k <= K_9 && n < 8) {
            sig.typed[n] = (char)('0' + (k - K_0));
            sig.typed[n + 1] = '\0';
        } else if (k == K_STAR && !strchr(sig.typed, '.') && n < 8) {
            sig.typed[n] = '.';
            sig.typed[n + 1] = '\0';
        } else if (k == K_LEFT) {
            sig.typed[n - 1] = '\0';
        } else if (k == K_ESC) {
            sig.typed[0] = '\0';
        } else if (k == K_ENT) {
            long hz = lround(atof(sig.typed) * 1e6);
            if (hz < 420000000 || hz > 450000000) {
                say("420-450 MHz only");
            } else {
                sig.hz = hz;
                sig_cmd("freq %ld\n", hz);
            }
            sig.typed[0] = '\0';
        }
        return;
    }
    int d = k == K_RIGHT ? 1 : k == K_LEFT ? -1 : 0;
    if (k == K_ESC) {
        sig_close();
        scr = S_EXTRA;
    } else if (k == K_ENT) {
        if (sig.pid <= 0) {
            sig_open();
        } else {
            sig.err[0] = '\0';
            sig.want = !(sig.on || sig.want);
            sig_cmd("out %d\n", sig.want);
        }
    } else if (k == K_UP || k == K_DOWN) {
        sig.sel = (sig.sel + (k == K_DOWN ? 1 : sig_rows() - 1)) % sig_rows();
    } else if (d) {
#define STEP(v, count) v = v + d < 0 ? 0 : v + d >= (count) ? (count) - 1 : v + d
        switch (sig.sel) {
        case 0: sig.kind = (sig.kind + d + 3) % 3; break;
        case 1:
            sig.hz += d * 12500;
            sig.hz = sig.hz < 420000000 ? 420000000 : sig.hz > 450000000 ? 450000000 : sig.hz;
            break;
        case 2: STEP(sig.power, CAL_TXLEV_N); break;
        case 3:
            if (sig.kind == 1)
                STEP(sig.tone, COUNT(sig_tone));
            else
                STEP(sig.span, COUNT(sig_span));
            break;
        case 4:
            if (sig.kind == 1)
                STEP(sig.dev, COUNT(sig_dev));
            else
                STEP(sig.time, COUNT(sig_time));
            break;
        }
        sig_send();
    }
}

/* EXTRA > Tone: tonegen.c, to the speaker */
static struct {
    int sel, wave, hz;
    char typed[8];
} tone = { .hz = 1000 };

static void draw_tone(void)
{
    static const char *const w[TW_N] = { "sine", "square", "sweep" };

    header("TONE");
    kv(0, tone.sel == 0, "Wave", C_VAL, "\u25c0 %s \u25b6", w[tone.wave]);
    if (tone.typed[0])
        kv(1, tone.sel == 1, tone.wave == TW_SWEEP ? "100 Hz to" : "Frequency", C_WARN, "%s_ Hz", tone.typed);
    else
        kv(1, tone.sel == 1, tone.wave == TW_SWEEP ? "100 Hz to" : "Frequency", C_VAL, "%d Hz", tone.hz);
    if (tonegen_on())
        kv(3, false, "Speaker", C_OK, "on");
    else
        kv(3, false, "Speaker", C_DIM, "off");
    text(2, 14 + 12 * 6, C_DIM, "Volume: the knob");
    footer(tone.typed[0] ? "P1 del  ENT ok  ESC" : tonegen_on() ? "ENT off  " AR_LR " change  ESC" : "ENT on  " AR_LR " change  ESC",
           NULL);
}

static void keys_tone(enum key k)
{
    size_t n = strlen(tone.typed);
    int d = k == K_RIGHT ? 1 : k == K_LEFT ? -1 : 0;

    if (n || (k >= K_0 && k <= K_9)) {
        tone.sel = 1;
        if (k >= K_0 && k <= K_9 && n < 5) {
            tone.typed[n] = (char)('0' + (k - K_0));
            tone.typed[n + 1] = '\0';
        } else if (k == K_LEFT) {
            tone.typed[n - 1] = '\0';
        } else if (k == K_ESC) {
            tone.typed[0] = '\0';
        } else if (k == K_ENT) {
            int hz = atoi(tone.typed);
            if (hz < TONE_HZ_MIN || hz > TONE_HZ_MAX)
                say("20 to 20000 Hz");
            else
                tone.hz = hz;
            tone.typed[0] = '\0';
        }
    } else if (k == K_ESC) {
        tonegen_stop();
        scr = S_EXTRA;
        return;
    } else if (k == K_ENT) {
        if (tonegen_on())
            tonegen_stop();
        else if (!tonegen_start())
            say("no sound card");
    } else if (k == K_UP || k == K_DOWN) {
        tone.sel = !tone.sel;
    } else if (d && tone.sel == 0) {
        tone.wave = (tone.wave + d + TW_N) % TW_N;
    } else if (d && tone.sel == 1) {
        /* in steps of about a tenth: 10 Hz, from 1 kHz on 100 Hz ... */
        int st = tone.hz + (d < 0 ? -1 : 0) < 1000 ? 10 : tone.hz + (d < 0 ? -1 : 0) < 10000 ? 100 : 1000;
        tone.hz += d * st;
        tone.hz = tone.hz < TONE_HZ_MIN ? TONE_HZ_MIN : tone.hz > TONE_HZ_MAX ? TONE_HZ_MAX : tone.hz;
    }
    tonegen_set((enum tone_wave)tone.wave, tone.hz);
}

/*
 * EXTRA > Pictures: the screenshots (the button below PTT held, then up), the
 * newest first, and other PNG files copied to PICS.
 */
#define PICS "/var/lib/linht/pictures"
static struct {
    struct dirent **list;
    int n, at;
    bool ask;       /* delete? */
    double info;    /* the name is shown until then */
    Texture2D tex;
    int loaded;     /* which one is in tex, -1 none */
} pics = { .loaded = -1 };

static int is_png(const struct dirent *d)
{
    const char *e = strrchr(d->d_name, '.');
    return e && !strcasecmp(e, ".png");
}

static int newest_first(const struct dirent **a, const struct dirent **b)
{
    return strcmp((*b)->d_name, (*a)->d_name);
}

static void pics_free(void)
{
    for (int i = 0; i < pics.n; i++)
        free(pics.list[i]);
    free(pics.list);
    pics.list = NULL;
    pics.n = 0;
    if (pics.loaded >= 0 && pics.tex.id)
        UnloadTexture(pics.tex);
    pics.loaded = -1;
}

static void pics_open(int at)
{
    pics_free();
    pics.n = scandir(PICS, &pics.list, is_png, newest_first);
    if (pics.n < 0)
        pics.n = 0;
    pics.at = at < pics.n ? at : pics.n ? pics.n - 1 : 0;
    pics.ask = false;
    pics.info = now_s() + 2;
    scr = S_PICS;
}

static void pics_path(char *b, size_t n)
{
    snprintf(b, n, "%s/%s", PICS, pics.list[pics.at]->d_name);
}

static void draw_pics(void)
{
    char p[320];

    if (!pics.n) {
        header("PICTURES");
        text(2, 38, C_TXT, "No pictures yet.");
        text(2, 56, C_DIM, "Hold the button below PTT");
        text(2, 68, C_DIM, "and press \u25b2 on any screen.");
        footer("ESC back", NULL);
        return;
    }
    if (pics.loaded != pics.at) {
        if (pics.loaded >= 0 && pics.tex.id)
            UnloadTexture(pics.tex);
        pics_path(p, sizeof(p));
        pics.tex = LoadTexture(p);
        pics.loaded = pics.at;
    }
    if (pics.tex.id) {
        float k = fminf(1, fminf((float)W / pics.tex.width, (float)H / pics.tex.height));
        float w = floorf(pics.tex.width * k), h = floorf(pics.tex.height * k);
        DrawTexturePro(pics.tex, (Rectangle){ 0, 0, (float)pics.tex.width, (float)pics.tex.height },
                       (Rectangle){ floorf((W - w) / 2), floorf((H - h) / 2), w, h }, (Vector2){ 0, 0 }, 0, WHITE);
    } else {
        ctext(58, C_BAD, "cannot read it");
    }
    if (pics.ask) {
        rect(0, 50, W, 30, C_BAD);
        ctext(53, C_TXT, "Delete this picture?");
        ctext(66, C_TXT, "ENT yes  ESC no");
    } else if (now_s() < pics.info) {
        rect(0, 104, W, 24, C_BAR);
        snprintf(p, sizeof(p), "%d/%d %.19s", pics.at + 1, pics.n, pics.list[pics.at]->d_name);
        text(2, 104, C_TXT, p);
        text(2, 116, C_DIM, AR_LR " next  # delete  ESC");
    }
}

static void keys_pics(enum key k)
{
    char p[320];

    if (pics.ask) {
        pics.ask = false;
        if (k == K_ENT) {
            pics_path(p, sizeof(p));
            if (unlink(p) != 0)
                fprintf(stderr, "linht-menu: %s: %s\n", p, strerror(errno));
            pics_open(pics.at);
        }
    } else if (k == K_ESC) {
        pics_free();
        scr = S_EXTRA;
    } else if (pics.n && (k == K_RIGHT || k == K_DOWN)) {
        pics.at = (pics.at + 1) % pics.n;
        pics.info = now_s() + 2;
    } else if (pics.n && (k == K_LEFT || k == K_UP)) {
        pics.at = (pics.at + pics.n - 1) % pics.n;
        pics.info = now_s() + 2;
    } else if (pics.n && k == K_HASH) {
        pics.ask = true;
    } else {
        pics.info = now_s() + 2;
    }
}

/* EXTRA: the generators above and what extra.c has, a page for each kind */
enum { X_SIG = 100, X_TONE, X_PICS, X_DOOM };
static const struct {
    const char *name;
    int n;
    struct {
        int app; /* enum extra_app, or X_SIG ... */
        const char *name, *about;
    } item[4];
} xpage[] = {
    /* Signal measured with a B210 behind 70 dB on 2026-12-22: CW 0.1, 1 and
     * 5 W, FM and the sweep as set */
    { "APPS", 3, { { X_SIG, "Signal", "420-450 MHz" }, { X_TONE, "Tone", "speaker" },
                   { X_PICS, "Pictures", "screenshots" } } },
    { "TESTS", 4, { { X_CPU, "CPU A55", "CoreMark" }, { X_M33, "CPU M33", "CoreMark" },
                    { X_MEM, "Memory", "RAM and eMMC" }, { X_STRESS, "Stress", "full load, 3D" } } },
    { "GAMES", 4, { { X_RACER, "FART Racer", "3 laps" }, { X_BLOCKS, "Blocks", "fill the rows" }, { X_SNAKE, "Snake", "eat and grow" },
                    { X_DOOM, "Doom", "3D" } } },
};
#define XPAGES (int)(sizeof(xpage) / sizeof(xpage[0]))
static int xp, xsel[XPAGES];

/* W that the radio uses: from USB without what charges the battery, or from
 * the battery (its power is negative then) */
static double used_power(void)
{
    return chg.ok ? (chg.usb ? chg.up : 0) - chg.bp : NAN;
}

static void draw_extra(void)
{
    header("EXTRA");
    for (int i = 0; i < xpage[xp].n; i++) {
        int y = 16 + 14 * i;
        char k[4];
        if (i == xsel[xp])
            rect(0, y - 1, W, 13, C_SEL);
        snprintf(k, sizeof(k), "%d", i + 1);
        text(2, y, C_WARN, k);
        text(2 + 2 * FW, y, C_TXT, xpage[xp].item[i].name);
        rtext(158, y, i == xsel[xp] ? C_TXT : C_DIM, xpage[xp].item[i].about);
    }
    /* the pages as tabs in the footer, as in FART's field UI (P1/P2 change
     * them), a message in their place while it is shown */
    if (toast[0] && now_s() < toast_until) {
        footer("", NULL);
        return;
    }
    rect(0, 116, W, 12, C_BAR);
    for (int i = 0; i < XPAGES; i++) {
        int x = i * W / XPAGES, w = W / XPAGES;
        if (i == xp)
            rect(x, 116, w, 12, C_SEL);
        text(x + (w - FW * (int)strlen(xpage[i].name)) / 2, 116, i == xp ? C_TXT : C_DIM, xpage[i].name);
    }
}

static void keys_extra(enum key k)
{
    const int n = xpage[xp].n;

    if (k == K_ESC) {
        scr = S_MAIN;
    } else if (k == K_LEFT || k == K_RIGHT) {
        xp = (xp + (k == K_RIGHT ? 1 : XPAGES - 1)) % XPAGES;
    } else if (k == K_UP || k == K_DOWN) {
        xsel[xp] = (xsel[xp] + (k == K_DOWN ? 1 : n - 1)) % n;
    } else if (k == K_ENT || (k >= K_1 && (int)k < K_1 + n)) {
        if (k != K_ENT)
            xsel[xp] = k - K_1;
        const int app = xpage[xp].item[xsel[xp]].app;
        if (app == X_SIG) {
            sig_open();
            return;
        }
        if (app == X_PICS) {
            pics_open(0);
            return;
        }
        if (tt.pid > 0)
            tetra_stop(); /* the speaker and the cores for this */
        if (app == X_DOOM) { /* as FART: systemd ends the menu, and starts it again after it */
            if (access("/usr/bin/linht-doom", X_OK) != 0) {
                say("not in this image");
            } else if (system("systemctl start --no-block linht-doom.service") != 0) {
                say("Doom did not start");
            } else {
                handed = "DOOM";
                fart_since = now_s();
                scr = S_FART;
            }
            return;
        }
        if (app == X_TONE) {
            tonegen_set((enum tone_wave)tone.wave, tone.hz);
            scr = S_TONE;
            return;
        }
        extra_power(sysd.cpu_temp, used_power(), chg.ok ? chg.soc : NAN);
        extra_start((enum extra_app)app);
        scr = S_XRUN;
    }
}

static void draw_xrun(void)
{
    static Texture2D tex;

    if (!tex.id) {
        Image im = GenImageColor(W, H, BLACK);
        tex = LoadTextureFromImage(im);
        UnloadImage(im);
        SetTextureFilter(tex, TEXTURE_FILTER_POINT);
    }
    UpdateTexture(tex, extra_frame());
    DrawTexture(tex, 0, 0, WHITE);
}

static void open_cell(int i)
{
    switch (i) {
    case 0:
        sel_mode = st.mode;
        scr = S_MODES;
        break;
    case 1:
        fart_open();
        break;
    case 3:
        gns.detail = true;
        refresh_live(); /* the values at once, not after a second */
        scr = S_GNSS;
        break;
    case 4:
        spec_open();
        break;
    case 6:
        setup_open();
        break;
    case 7:
        scr = S_SYSTEM;
        break;
    case 8:
        scr = S_POWER;
        break;
    case 2:
        msgs_open();
        break;
    case 9:
        sats_open();
        break;
    case 10:
        remote_open();
        break;
    case 5:
        log_open();
        break;
    case 11:
        scr = S_EXTRA;
        break;
    default:
        say("not yet");
        break;
    }
}

static void keys_main(enum key k)
{
    int r = sel_main / 3, c = sel_main % 3;

    switch (k) {
    case K_UP: r = (r + 3) % 4; break;
    case K_DOWN: r = (r + 1) % 4; break;
    case K_LEFT: c = (c + 2) % 3; break;
    case K_RIGHT: c = (c + 1) % 3; break;
    case K_ENT: open_cell(sel_main); return;
    default:
        /* the keypad's own layout: 1-9, then * 0 # for the 4th row */
        if (k >= K_1 && k <= K_9)
            sel_main = k - K_1;
        else if (k == K_STAR)
            sel_main = 9;
        else if (k == K_0)
            sel_main = 10;
        else if (k == K_HASH)
            sel_main = 11;
        else
            return;
        open_cell(sel_main);
        return;
    }
    sel_main = r * 3 + c;
}

/* RADIO: the list of modes */
static void draw_modes(void)
{
    header("RADIO");
    /* 8 rows: the list scrolls with the selection */
    const int top = sel_mode > 7 ? sel_mode - 7 : 0;
    for (int i = top; i < M_COUNT && i < top + 8; i++) {
        char f[24];
        long hz = st.freq[i];
        snprintf(f, sizeof(f), "%ld.%06ld", hz / 1000000, hz % 1000000);
        kv(i - top, i == sel_mode, modes[i].name, i == st.mode ? C_OK : C_VAL, "%s", f);
    }
    /* the list fills the screen: what the mode does is in the footer */
    char h[27];
    snprintf(h, sizeof(h), "ENT %s", modes[sel_mode].hint);
    footer(h, NULL);
}

static void start_mode(int m)
{
    st.mode = m;
    save_state();
    entry[0] = '\0';
    for (int i = 0; i < STEPS_N; i++) /* the mode's own step */
        if (steps[i] == modes[m].step)
            step_idx = i;
    /* every mode is a program of its own (linht-analog, linht-m17, linht-tetra) */
    if (m == M_M17)
        sms_init_as(&tsms, SMS_MAX, false, tsms.text);
    else if (is_tetra(m) && strlen(tsms.text) > SDS_TEXT_MAX)
        sms_init_as(&tsms, SDS_TEXT_MAX, false, "");
    /* a reply from a message opened in the mode window: its program runs
     * already. Another one is stopped first, never two on the SX1255 */
    if (!(tt.pid > 0 && tt.mode == m)) {
        if (tt.pid > 0)
            tetra_stop();
        tetra_start(m);
    }
    scr = S_RX;
}

/* MEM: use channel i, its mode started with its settings */
static void mem_use(int i)
{
    if (mem.n <= 0)
        return;
    mem.idx = (i % mem.n + mem.n) % mem.n;
    const struct mem_ch *c = &mem.c[mem.idx];
    if (tt.pid > 0)
        tetra_stop();
    st.mode = c->mode;
    st.freq[c->mode] = c->rx;
    entry[0] = '\0';
    for (int k = 0; k < STEPS_N; k++)
        if (steps[k] == modes[c->mode].step)
            step_idx = k;
    if (c->mode == M_FT8) /* the channel's submode, on its frequency */
        f8.sub = c->sub, f8.n = 0;
    mem.last_id = c->id;
    tetra_start(c->mode);
    save_state();
    scr = S_RX;
}

/* VFO -> MEM: from the channel last used */
static void mem_enter(void)
{
    mem_load();
    if (mem.n == 0) {
        scr = S_MEMNONE;
        return;
    }
    if (!mem.on) {
        mem.vfo_mode = st.mode;
        mem.vfo_sub = f8.sub;
        memcpy(mem.vfo_freq, st.freq, sizeof(mem.vfo_freq));
    }
    int start = 0;
    for (int i = 0; i < mem.n; i++)
        if (mem.c[i].id == mem.last_id)
            start = i;
    mem.on = true;
    mem_use(start);
}

/* MEM -> VFO: the mode and the frequencies as they were, started again if
 * restart (else only given back, the caller stops the mode) */
static void mem_leave(bool restart)
{
    if (!mem.on)
        return;
    mem.on = false;
    memcpy(st.freq, mem.vfo_freq, sizeof(mem.vfo_freq));
    f8.sub = mem.vfo_sub;
    st.freq[M_FT8] = f8.freq[f8.sub];
    if (restart) {
        if (tt.pid > 0)
            tetra_stop();
        start_mode(mem.vfo_mode);
    } else {
        st.mode = mem.vfo_mode;
        save_state();
    }
}

/* a channel that only receives: PTT is refused */
static bool mem_rx_only(void)
{
    return mem.on && mem.idx < mem.n && mem.c[mem.idx].tx == 0;
}

/* the short name of a mode in the channel list, 4 characters at most */
static const char *mem_mode_short(int m)
{
    switch (m) {
    case M_DMO: return "DMO";
    case M_TETRA: return "TMO";
    case M_DAPNET: return "DAPN";
    case M_DSTAR: return "DSTR";
    case M_DPMR: return "DPMR";
    default: return modes[m].tile;
    }
}

static int chl_sel, chl_top;

static void draw_chlist(void)
{
    char pos[16];
    header("CHANNELS");
    if (chl_sel < chl_top)
        chl_top = chl_sel;
    if (chl_sel >= chl_top + 8)
        chl_top = chl_sel - 7;
    for (int k = 0; k < 8 && chl_top + k < mem.n; k++) {
        const struct mem_ch *c = &mem.c[chl_top + k];
        int y = 14 + 12 * k;
        bool sel = chl_top + k == chl_sel;
        char n[12], f[24], name[32];
        if (sel)
            rect(0, y - 1, W, 12, C_SEL);
        snprintf(n, sizeof(n), "%02d", chl_top + k + 1);
        text(2, y, sel ? C_TXT : C_DIM, n);
        text(2 + 3 * FW, y, sel ? C_TXT : C_WARN, mem_mode_short(c->mode));
        utf8_cut(name, sizeof(name), c->name, 7);
        text(2 + 8 * FW, y, C_TXT, name);
        snprintf(f, sizeof(f), "%ld.%06ld", c->rx / 1000000, c->rx % 1000000);
        rtext(158, y, sel ? C_TXT : C_VAL, f);
    }
    snprintf(pos, sizeof(pos), "%d/%d", chl_sel + 1, mem.n);
    footer(AR_UD "  ENT use  ESC back", pos);
}

static void keys_chlist(enum key k)
{
    switch (k) {
    case K_UP: chl_sel = (chl_sel + mem.n - 1) % mem.n; break;
    case K_DOWN: chl_sel = (chl_sel + 1) % mem.n; break;
    case K_ENT: mem_use(chl_sel); break;
    case K_ESC: scr = S_RX; break;
    default: break;
    }
}

static void draw_memnone(void)
{
    header("MEM");
    text(2, 14 + 12, C_DIM, "No channels yet.");
    text(2, 14 + 12 * 3, C_DIM, "Add them through the web");
    text(2, 14 + 12 * 4, C_DIM, "UI:");
    text(2 + 4 * FW, 14 + 12 * 4, C_VAL, "Channels (Radio group)");
    footer("ESC back", NULL);
}

static void keys_memnone(enum key k)
{
    if (k == K_ESC || k == K_ENT)
        scr = S_RX;
}

static double ent_since; /* ENT went down in a receive screen, 0 not */

static void keys_modes(enum key k)
{
    switch (k) {
    case K_UP: sel_mode = (sel_mode + M_COUNT - 1) % M_COUNT; break;
    case K_DOWN: sel_mode = (sel_mode + 1) % M_COUNT; break;
    case K_ENT: start_mode(sel_mode); break;
    case K_ESC: scr = S_MAIN; break;
    default:
        /* 1 to 9: the first nine modes (K_PTT follows K_9 in enum key) */
        if (k >= K_1 && k <= K_9 && k - K_1 < M_COUNT) {
            sel_mode = k - K_1;
            start_mode(sel_mode);
        }
        break;
    }
}

/* who talks in an M17 call: behind a reflector or a repeater SRC is the
 * gateway, and the station is Callsign Field 1 of Extended Callsign Data */
static const char *m17_talker(void)
{
    return !strcmp(tt.meta, "ecd") && tt.cf1[0] ? tt.cf1 : tt.heard;
}

/* a callsign for the screen: M17 pads it with spaces in front of the module
 * ("WK9Z    D"), one is enough. Good for two in one line. */
static const char *m17_show(const char *call)
{
    static char b[2][10];
    static int i;
    char *d = b[i ^= 1];

    *d = '\0';
    for (int k = 0; *call && k < 9; call++)
        if (*call != ' ' || (k && d[k - 1] != ' '))
            d[k++] = *call, d[k] = '\0';
    return d;
}

static void m17_pos(char *s, size_t n)
{
    snprintf(s, n, "%.4f%c %.4f%c", fabs((double)tt.pos.lat), tt.pos.lat < 0 ? 'S' : 'N',
             fabs((double)tt.pos.lon), tt.pos.lon < 0 ? 'W' : 'E');
}

/* rows 4 to 6 of the M17 screen: who, over what, to whom, the META */
static void draw_lsd_short(void)
{
    char m[64] = "no META";
    Color c = C_VAL;

    kv(4, false, "From", tt.call ? C_OK : C_VAL, "%s", m17_show(m17_talker()));
    if (!strcmp(tt.meta, "ecd")) {
        kv(5, false, "Via", C_VAL, "%s%s%s", m17_show(tt.heard), tt.cf2[0] ? " " : "",
           m17_show(tt.cf2));
        kv(6, false, "To", C_VAL, "%s  CAN %d", m17_show(tt.to), tt.heard_can);
        return;
    }
    kv(5, false, "To", C_VAL, "%s  CAN %d", m17_show(tt.to), tt.heard_can);
    if (!strcmp(tt.meta, "text"))
        utf8_cut(m, sizeof(m), tt.mtext, 26);
    else if (!strcmp(tt.meta, "pos") && (tt.pos.flags & 8))
        m17_pos(m, sizeof(m));
    else if (!strcmp(tt.meta, "pos"))
        snprintf(m, sizeof(m), "position: no fix");
    else if (!strcmp(tt.meta, "enc"))
        snprintf(m, sizeof(m), "encrypted"), c = C_WARN;
    else if (!strcmp(tt.meta, "raw"))
        snprintf(m, sizeof(m), "META not known: ENT");
    else
        c = C_DIM;
    text(2, 14 + 12 * 6, c, m);
}

/* all of the Link Setup Data of the last call, ENT in the M17 mode */
static void draw_lsd(void)
{
    static const char *const data[] = { "reserved", "data", "voice", "voice+data" };
    static const char *const enc[] = { "", "scrambled", "AES", "encrypted" };
    static const char *const sta[] = { "fixed", "mobile", "handheld" };
    unsigned e = tt.type >> 3 & 3;
    long t = (long)(now_s() - tt.call_t);
    char a[64];

    header("LSD");
    if (!tt.heard[0]) {
        text(2, 26, C_DIM, "nothing heard yet");
        footer("ESC back", NULL);
        return;
    }
    kv(0, false, "Source", tt.call ? C_OK : C_VAL, "%s", m17_show(tt.heard));
    kv(1, false, "Dest", C_VAL, "%s", m17_show(tt.to));
    kv(2, false, "Type", C_VAL, "%04X  CAN %d", tt.type, tt.heard_can);
    kv(3, false, "Payload", e ? (tt.dec > 0 ? C_OK : C_WARN) : C_VAL, "%s%s%s%s%s", data[tt.type >> 1 & 3],
       e ? ", " : "", enc[e], e ? (tt.dec > 0 ? " ok" : " no key") : "", tt.type & 0x800 ? ", signed" : "");
    if (!strcmp(tt.meta, "ecd")) {
        kv(4, false, "META", C_DIM, "ext. callsign data");
        kv(5, false, "Talker", C_OK, "%s", tt.cf1[0] ? m17_show(tt.cf1) : "--");
        kv(6, false, "Reflector", C_VAL, "%s", tt.cf2[0] ? m17_show(tt.cf2) : "--");
    } else if (!strcmp(tt.meta, "text")) {
        size_t n;

        kv(4, false, "META", C_DIM, "text");
        utf8_cut(a, sizeof(a), tt.mtext, 26);
        n = strlen(a);
        text(2, 14 + 12 * 5, C_VAL, a);
        utf8_cut(a, sizeof(a), tt.mtext + n, 26);
        text(2, 14 + 12 * 6, C_VAL, a);
    } else if (!strcmp(tt.meta, "pos")) {
        kv(4, false, "META", C_DIM, "position, %s",
           tt.pos.station >= 0 && tt.pos.station < 3 ? sta[tt.pos.station] : "?");
        m17_pos(a, sizeof(a));
        text(2, 14 + 12 * 5, tt.pos.flags & 8 ? C_VAL : C_DIM, tt.pos.flags & 8 ? a : "no position");
        a[0] = '\0';
        if (tt.pos.flags & 4)
            snprintf(a, sizeof(a), "%.0f m  ", (double)tt.pos.alt);
        if (tt.pos.flags & 2)
            snprintf(a + strlen(a), sizeof(a) - strlen(a), "%.0f km/h  %d\u00B0", (double)tt.pos.speed,
                     tt.pos.course);
        text(2, 14 + 12 * 6, C_VAL, a);
    } else if (!strcmp(tt.meta, "raw")) {
        kv(4, false, "META", C_DIM, "not known");
        snprintf(a, sizeof(a), "%.14s", tt.mtext);
        text(2, 14 + 12 * 5, C_VAL, a);
        text(2, 14 + 12 * 6, C_VAL, strlen(tt.mtext) > 14 ? tt.mtext + 14 : "");
    } else {
        kv(4, false, "META", C_DIM, "%s", !strcmp(tt.meta, "enc") ? "nonce" : "none");
    }
    if (tt.call)
        kv(7, false, "Call", C_OK, "now, %ld s", t);
    else if (t < 7200)
        kv(7, false, "Call", C_DIM, "%.0f s, %ld %s ago", tt.frames * 0.04, t < 120 ? t : t / 60,
           t < 120 ? "s" : "min");
    else
        kv(7, false, "Call", C_DIM, "%.0f s, %ld h ago", tt.frames * 0.04, t / 3600);
    footer("ESC back", NULL);
}

static void keys_rx(enum key k);

static void keys_lsd(enum key k)
{
    if (k == K_ESC || k == K_ENT) {
        scr = S_RX;
    } else if (k == K_PTT || k == K_PTT_UP) { /* PTT works here too */
        scr = S_RX;
        keys_rx(k);
    }
}

/* the receiver screen of the radio modes */
static void draw_rx(void)
{
    char f[24];
    long hz = st.freq[st.mode];

    {
        char t[16]; /* "FM NR": the noise reduction is on, for either direction,
                     * "M17 F": FARGAN speaks */
        const char *nr = cfg.nr[nr_group(st.mode)] ? " NR" : "",
                   *fg = (st.mode == M_M17 && cfg.fargan) || (is_tetra(st.mode) && cfg.tetra_fargan) ? " F" : "";
        snprintf(t, sizeof(t), "%s%s%s", st.mode == M_FT8 ? f8_sub[f8.sub] : modes[st.mode].name, nr, fg);
        if (strlen(t) > 9) /* the clock: "TETRA TMO NR" as "T/TMO NR" */
            snprintf(t, sizeof(t), "%s%s%s", modes[st.mode].tile, nr, fg);
        header(t);
    }
    const struct mem_ch *mc = mem_cur(st.mode); /* MEM: the channel in use */
    if (mc && entry[0]) { /* a channel by its number */
        snprintf(f, sizeof(f), "CH %s_", entry);
        text_s(2, 14, 2, C_WARN, f);
    } else if (mc && !tt.tx) { /* its name where the frequency is */
        char nm[40], pos[32];
        utf8_cut(nm, sizeof(nm), mc->name, 13);
        text_s(2, 14, 2, C_OK, nm);
        snprintf(pos, sizeof(pos), "CH %d/%d", mem.idx + 1, mem.n);
        rtext(158, 26, C_DIM, pos);
    } else if (entry[0]) {
        snprintf(f, sizeof(f), "%s_", entry);
        text_s(2, 14, 2, C_WARN, f);
    } else {
        /* transmitting: where it transmits (FM: RX + shift, as linht-analog
         * reports it) */
        if (tt.tx && tt.tx_hz > 0 && is_analog(st.mode))
            hz = tt.tx_hz;
        snprintf(f, sizeof(f), "%3ld.%06ld", hz / 1000000, hz % 1000000);
        text_s(2, 14, 2, tt.tx ? C_BAD : C_VAL, f);
    }
    if (!(mc && !tt.tx && !entry[0]))
        text(136, 26, C_DIM, "MHz");
    if (tt.pid > 0)
        draw_bars();

    char s[24];
    long sp = steps[step_idx];
    if (sp >= 1000000)
        snprintf(s, sizeof(s), "%ld MHz", sp / 1000000);
    else if (sp % 100)
        snprintf(s, sizeof(s), "%.2f kHz", sp / 1000.0);
    else if (sp % 1000)
        snprintf(s, sizeof(s), "%.1f kHz", sp / 1000.0);
    else
        snprintf(s, sizeof(s), "%ld kHz", sp / 1000);
    /* M17 with a call: its Link Setup Data needs the row */
    bool lsd = st.mode == M_M17 && tt.heard[0] && !tt.tx && tt.pid > 0;
    /* TETRA TMO listening elsewhere: on a call's carrier, another cell */
    bool away = st.mode == M_TETRA && tt.pid > 0 && tt.rx_hz &&
                labs(tt.rx_hz - st.freq[st.mode]) >= 12500;
    if (away)
        kv(3, false, "RX on", C_WARN, "%.4f %s", tt.rx_hz / 1e6, tt.rx_why);
    else if (mc && !lsd) /* MEM: the channel's frequency, to the hertz */
        kv(3, false, "RX", C_VAL, "%ld.%06ld MHz", mc->rx / 1000000, mc->rx % 1000000);
    else if (!lsd)
        kv(3, false, "Step", C_VAL, "%s", s);
    if (st.mode == M_M17) {
        if (tt.tx) {
            rect(0, 14 + 12 * 4 - 1, W, 12, C_BAD);
            {
                char w[24], b[40];
                txp_label(st.mode, w, sizeof(w));
                snprintf(b, sizeof(b), "TRANSMITTING %s", w);
                text(2, 14 + 12 * 4, C_TXT, b);
            }
        } else if (tt.pid > 0) {
            kv(lsd ? 3 : 4, false, "Level", tt.call ? C_OK : C_DIM, "%.0f dBFS", tt.level);
        } else {
            kv(4, false, "State", C_BAD, "stopped (%d)", rx_status);
        }
        if (tt.heard[0]) {
            long age = (long)(now_s() - tt.call_t);
            char a[32];

            if (lsd) {
                draw_lsd_short();
            } else {
                kv(5, false, "Heard", C_VAL, "%s", m17_show(m17_talker()));
                if (tt.type >> 3 & 3) /* encrypted: decrypted or not */
                    kv(6, false, "To", tt.dec > 0 ? C_OK : C_WARN, "%s  %s", tt.to,
                       tt.dec > 0 ? "decrypted" : "encrypted");
                else
                    kv(6, false, "To", C_VAL, "%s  CAN %d", tt.to, tt.heard_can);
            }
            if (tt.call)
                snprintf(a, sizeof(a), "now");
            else if (age < 120)
                snprintf(a, sizeof(a), "%ld s ago", age);
            else if (age < 7200)
                snprintf(a, sizeof(a), "%ld min ago", age / 60);
            else
                snprintf(a, sizeof(a), "%ld h ago", age / 3600);
            if (!tt.info[3][0] && tt.sig[0] && !tt.call) {
                /* the signature of the last call (M17 spec 2.2.0) */
                bool ok = !strcmp(tt.sig, "valid"), late = !strcmp(tt.sig_chk, "old") ||
                                                           !strcmp(tt.sig_chk, "replay");
                const char *w = ok ? (late ? tt.sig_chk : tt.sig_warn ? "signer!" : "valid") :
                                !strcmp(tt.sig, "invalid") ? "INVALID" :
                                !strcmp(tt.sig, "unknown") ? "no key" :
                                !strcmp(tt.sig, "missing") ? "missing" : "unchecked";
                Color c = ok && !late && !tt.sig_warn ? C_OK : !strcmp(tt.sig, "invalid") ? C_BAD :
                          ok || !strcmp(tt.sig, "unknown") ? C_WARN : C_DIM;
                kv(7, false, "Signed", c, "%s %s", w, strcmp(tt.sig_by, "-") ? tt.sig_by : "");
            } else if (!tt.info[3][0])
                kv(7, false, "Last", tt.call ? C_OK : C_DIM, "%s", a);
        } else {
            kv(5, false, "Heard", C_DIM, "--");
        }
        if (tt.info[3][0])
            info_line(14 + 12 * 7);
        if (tt.tx) {
            char b[32];
            rect(0, 116, W, 12, C_BAD);
            if (mset_enc()[0]) /* M17 SET, Encryption */
                snprintf(b, sizeof(b), "TX encrypted, %s", mset_enc());
            else
                snprintf(b, sizeof(b), "TX");
            text(2, 116, C_TXT, b);
            return;
        }
    } else if (is_tetra(st.mode)) {
        if (tt.tx) {
            rect(0, 14 + 12 * 4 - 1, W, 12, C_BAD);
            {
                char w[24], b[40];
                txp_label(st.mode, w, sizeof(w));
                snprintf(b, sizeof(b), "TRANSMITTING %s", w);
                text(2, 14 + 12 * 4, C_TXT, b);
            }
        } else if (tt.pid > 0) {
            kv(4, false, "Level", tt.locked ? C_OK : C_DIM, "%.0f dBFS", tt.level);
        } else {
            kv(4, false, "State", C_BAD, "stopped (%d)", rx_status);
        }
        kv(5, false, st.mode == M_DMO ? "Chan" : "Cell", tt.locked ? C_OK : C_DIM,
           "%s", tt.info[0][0] ? tt.info[0] : "--");
        kv(6, false, "Call", C_VAL, "%s", tt.info[1][0] ? tt.info[1] : "--");
        if (tt.info[3][0])
            info_line(14 + 12 * 7);
        else if (tt.pid > 0 && tt.issi == 0)
            text(2, 14 + 12 * 7, C_WARN, "No ISSI: * settings");
        else
            kv(7, false, "Talk", C_VAL, "%s", tt.info[2][0] ? tt.info[2] : "--");
        if (tt.tx) {
            char b[32];
            rect(0, 116, W, 12, C_BAD);
            if (st.mode == M_DMO && cfg.tetra_sck) /* TETRA SET, TX cipher */
                snprintf(b, sizeof(b), "TX encrypted, SCK %d", cfg.tetra_sck);
            else
                snprintf(b, sizeof(b), "TX");
            text(2, 116, C_TXT, b);
            return;
        }
    } else {
        /* FM, AM, USB, LSB: linht-analog, laid out as M17 */
        if (tt.tx) {
            rect(0, 14 + 12 * 4 - 1, W, 12, C_BAD);
            {
                char w[24], b[40];
                txp_label(st.mode, w, sizeof(w));
                snprintf(b, sizeof(b), "TRANSMITTING %s", w);
                text(2, 14 + 12 * 4, C_TXT, b);
            }
        } else if (tt.pid > 0) {
            /* the lists end above row 7 while it shows the info line (a new message) */
            const int up = tt.info[3][0] && ssbf_sel != 2 && ssbf_sel != 3;
            if (st.mode == M_FT8) {
                if (!f8.n)
                    kv(4, false, f8_sub[f8.sub], C_DIM, "waiting, %.0f dBFS", tt.level);
                for (int i = up && f8.n == FT8_LINES; i < f8.n; i++) /* under the step, newest at the bottom */
                    (i == f8.n - 1 ? marquee : marquee0)(2, 14 + 12 * (4 + FT8_LINES - f8.n + i - up),
                                                         i == f8.n - 1 ? C_OK : C_VAL, f8.line[i], 26);
            } else if (st.mode == M_RS41) {
                double age = now_s() - sd.t;
                char a[16];
                if (age < 2)
                    snprintf(a, sizeof(a), "now");
                else if (age < 120)
                    snprintf(a, sizeof(a), "%.0f s", age);
                else
                    snprintf(a, sizeof(a), "%.0f min", age / 60);
                if (!sd.have)
                    kv(4, false, "Sonde", C_DIM, "searching, %.0f dBFS", tt.level);
                else
                    kv(4, false, "Sonde", sd.enc ? C_WARN : age < 5 ? C_OK : C_DIM, "%s %s", sd.serial, a);
                if (sd.have && sd.pos)
                    kv(5, false, "Height", C_VAL, "%.0f m %s%.1f", sd.alt, sd.vu >= 0 ? "\u25b2" : "\u25bc",
                       fabs((double)sd.vu));
                else if (sd.have)
                    kv(5, false, "Height", C_DIM, "no GPS fix (%d sats)", sd.sats);
                if (sd.have && sd.pos && sd.from)
                    kv(6, false, "Distance", C_VAL, sd.km < 10 ? "%.1f km %03.0f\u00b0 %+.0f\u00b0" : "%.0f km %03.0f\u00b0 %+.0f\u00b0",
                       sd.km, sd.az, sd.el);
                else if (sd.have && sd.pos)
                    kv(6, false, "Distance", C_DIM, "no own position");
            } else if (is_dv(st.mode)) {
                if (!dv_st.n)
                    kv(4, false, "Calls", C_DIM, "waiting, %.0f dBFS", tt.level);
                for (int i = up && dv_st.n == 2; i < dv_st.n; i++) { /* two rows each, the newest below */
                    int row = 4 + 2 * (2 - dv_st.n + i) - up;
                    const typeof(dv_st.c[0]) *c = &dv_st.c[i];
                    (i == dv_st.n - 1 ? marquee : marquee0)(2, 14 + 12 * row, c->emergency ? C_BAD : c->on ? C_OK : C_DIM, c->a, 26);
                    (i == dv_st.n - 1 ? marquee : marquee0)(2, 14 + 12 * (row + 1), c->on ? C_TXT : C_DIM, c->b, 26);
                }
            } else if (st.mode == M_DMR) {
                if (!dmr_st.n)
                    kv(4, false, "Calls", C_DIM, "waiting, %.0f dBFS", tt.level);
                for (int i = up && dmr_st.n == DMR_CALLS; i < dmr_st.n; i++) { /* two rows each, the newest below */
                    const typeof(dmr_st.c[0]) *c = &dmr_st.c[i];
                    int row = 4 + 2 * (DMR_CALLS - dmr_st.n + i) - up;
                    char a[40];
                    snprintf(a, sizeof(a), "%s%c %s%u CC%d%s%s", c->slot ? "TS" : "", c->slot ? '0' + c->slot : '-',
                             c->group ? "TG" : "\u25b6", c->dst, c->cc, c->encrypted ? " enc" : "",
                             c->emergency ? " EMERG" : "");
                    text(2, 14 + 12 * row, c->emergency ? C_BAD : c->on ? C_OK : C_DIM, a);
                    (i == dmr_st.n - 1 ? marquee : marquee0)(2, 14 + 12 * (row + 1), c->on ? C_TXT : C_DIM, c->who, 26);
                }
            } else if (st.mode == M_APRS) {
                if (!aprs_st.n)
                    kv(4, false, "Packets", C_DIM, "waiting, %.0f dBFS", tt.level);
                for (int i = up && aprs_st.n == APRS_LINES; i < aprs_st.n; i++) /* under the step, newest at the bottom */
                    (i == aprs_st.n - 1 ? marquee : marquee0)(2, 14 + 12 * (4 + APRS_LINES - aprs_st.n + i - up),
                                                              i == aprs_st.n - 1 ? C_OK : C_VAL, aprs_st.line[i], 26);
            } else if (st.mode == M_DAPNET)
                kv(4, false, "Pages", tt.pages ? C_OK : C_DIM, "%d heard, %d kept", tt.pages, tt.kept);
            else if (st.mode == M_FM && cfg.fm_sq)
                kv(4, false, "Squelch", tt.locked ? C_OK : C_DIM, "%d  %s", cfg.fm_sq, tt.locked ? "open" : "closed");
            else if (st.mode == M_FM)
                kv(4, false, "Squelch", C_OK, "always open");
            else if (st.mode == M_RADE) {
                if (tt.locked && tt.snr > -50)
                    kv(4, false, "Signal", C_OK, "SNR %.0f dB", tt.snr);
                else
                    kv(4, false, "Signal", tt.locked ? C_OK : C_DIM, "%s", tt.locked ? "found" : "searching");
            } else
                kv(4, false, "Level", tt.locked ? C_OK : C_DIM, "%.0f dBFS", tt.level);
        } else {
            kv(4, false, "State", C_BAD, "stopped (%d)", rx_status);
        }
        if (st.mode == M_FM) {
            /* a repeater shift: where PTT transmits, a warning colour where
             * it may not (linht-analog refuses outside 420-450 MHz) */
            if (cfg.fm_shift) {
                long txf = st.freq[M_FM] + cfg.fm_shift;
                bool ok = txf >= 420000000 && txf <= 450000000;
                kv(6, false, "TX", ok ? C_VAL : C_WARN, "%+.1f \u25b6 %3ld.%04ld%s", cfg.fm_shift / 1e6,
                   txf / 1000000, (txf % 1000000) / 100, ok ? "" : " !");
            }
        }
        if (st.mode == M_RADE && tt.pid > 0 && !tt.tx && tt.locked && tt.snr > -50)
            kv(5, false, "Offset", C_VAL, "%+.0f Hz", tt.offset);
        if (st.mode == M_DAPNET) {
            if (tt.page_ric >= 0)
                kv(5, false, "Last", C_VAL, "RIC %ld %c %d", tt.page_ric, 'A' + tt.page_func, tt.page_baud);
            else
                kv(5, false, "Last", C_DIM, "--");
            kv(6, false, "Own RIC", cfg.dap_rics[0] ? C_VAL : C_WARN, "%s", cfg.dap_rics[0] ? cfg.dap_rics : "not set: *");
        }
        if (is_ssb(st.mode)) {
            kv(5, ssbf_sel == 0, "Low cut", C_VAL, "%d Hz", cfg.ssb_lo);
            kv(6, ssbf_sel == 1, "High cut", C_VAL, "%d Hz", cfg.ssb_hi);
        }
        if (ssbf_sel == 3) {
            kv(7, true, "Noise red.", C_VAL, "\u25c0 %s \u25b6", nr_name(st.mode));
        } else if (tt.info[3][0] && ssbf_sel != 2) {
            info_line(14 + 12 * 7);
        } else if (st.mode == M_RS41 && sd.have && sd.pos) {
            kv(7, false, "Position", C_VAL, "%.4f%c %.4f%c", fabs(sd.lat), sd.lat < 0 ? 'S' : 'N', fabs(sd.lon),
               sd.lon < 0 ? 'W' : 'E');
        } else if (st.mode == M_FM || is_linear(st.mode)) {
            char w[24];
            txp_label(st.mode, w, sizeof(w));
            kv(7, ssbf_sel == 2, "TX power", C_VAL, "%s", w); /* FM SET, SSB: * */
        }
        if (tt.tx) {
            rect(0, 116, W, 12, C_BAD);
            text(2, 116, C_TXT, "TX");
            return;
        }
    }
    if (mc && mc->tx > 0 && mc->tx != mc->rx) { /* MEM, a repeater: where it transmits */
        rect(0, 14 + 12 * 4 - 1, W, 13, C_BG); /* the row and the bottom of its glyphs (descenders) */
        kv(4, false, "TX", C_VAL, "%ld.%06ld MHz", mc->tx / 1000000, mc->tx % 1000000);
    }
    footer(mc && !(tt.info_msg && tt.info[3][0]) ? (entry[0] ? "0-9 channel  ENT go  ESC" : AR_UD " chan  0-9  hold ENT VFO") :
           entry[0] ? "* .  ENT save  ESC cancel" :
           tt.info_msg && tt.info[3][0] && !tt.tx ? (is_analog(st.mode) ? "ENT read  0-9 freq" : is_tetra(st.mode) ? "ENT read  # sds  * set" : "ENT read  # sms  * set") :
           st.mode == M_M17 ? (tt.heard[0] ? "ENT LSD  # sms  * set" :
                                                             "PTT  # sms  * set 0-9 freq") :
           is_tetra(st.mode) ? "PTT  # sds  * set 0-9 freq" :
           ssbf_sel == 3 ? AR_LR " change * done ESC undo" :
           is_linear(st.mode) && ssbf_sel == 2 ? AR_LR " level  * next ESC undo" :
           is_ssb(st.mode) && ssbf_sel >= 0 ? AR_LR " 20 Hz  * next  ESC undo" :
           is_ssb(st.mode) ? "PTT  0-9 freq  * set" :
           st.mode == M_RADE ? "PTT  0-9 freq  * set" :
           st.mode == M_DAPNET ? "0-9 freq  * set" :
           st.mode == M_RS41 || st.mode == M_APRS || st.mode == M_DMR || is_dv(st.mode) ? "0-9 freq  " AR_LR " step" :
           st.mode == M_FT8 ? (f8.sub == 0 ? "* FT4  0-9 freq" : f8.sub == 1 ? "* WSPR  0-9 freq" : "* FT8  0-9 freq") :
           st.mode == M_FM ? "PTT  # 1750  * set  0-9" : "0-9 freq  " AR_LR " step  * NR", NULL);
}

/*
 * Set "key: value" in the vfo_0 block of settings.yaml (channels), in
 * place: the indentation and the comment stay.
 */
static int yaml_set_vfo0(const char *key, const char *value)
{
    char *t = read_file(SETTINGS_FILE), line[300];
    size_t kl = strlen(key);
    int r = -1;

    if (!t)
        return -1;
    char *vfo = strstr(t, "\n  vfo_0:");
    char *end = vfo ? strstr(vfo + 1, "\n  vfo_1:") : NULL;
    for (char *l = vfo ? vfo + 1 : NULL; l && (!end || l < end); l = strchr(l, '\n'), l = l ? l + 1 : NULL) {
        char *k = l, *eol = strchr(l, '\n');

        while (*k == ' ')
            k++;
        if (strncmp(k, key, kl) || k[kl] != ':')
            continue;
        if (!eol)
            eol = l + strlen(l);
        char *hash = memchr(k, '#', (size_t)(eol - k));
        int n = snprintf(line, sizeof(line), "%.*s%s: %s", (int)(k - l), l, key, value);
        if (hash) {
            int col = (int)(hash - l);
            snprintf(line + n, sizeof(line) - (size_t)n, "%*s%.*s", n < col ? col - n : 1, "",
                     (int)(eol - hash), hash);
        }
        FILE *o = fopen(SETTINGS_TMP, "w");
        if (!o)
            break;
        fwrite(t, 1, (size_t)(l - t), o);
        fputs(line, o);
        fputs(eol, o);
        r = close_synced(o) == 0 ? rename(SETTINGS_TMP, SETTINGS_FILE) : -1;
        break;
    }
    free(t);
    return r;
}

/* M17 settings: CAN, destination, META, its text, saved on ESC */
enum { MS_CAN, MS_DST, MS_META, MS_TEXT, MS_TXP, MS_NR, MS_FARGAN, MS_ENC, MS_CKEYS, MS_SIGN, MS_KEY, MS_N };
#define MS_ROWS 7 /* seen at a time, the line below them is a hint */
static const char *const meta_kind[3] = { "NONE", "TEXT", "GNSS" };
#define M17_META_MAX 52
static struct {
    int can, meta, sel;
    char dst[10], text[M17_META_MAX + 1];
    bool sign;     /* channels.vfo_0.extra.signed */
    bool fargan;   /* settings.m17.fargan: the neural voice */
    char fp[20];   /* the start of the own public key, empty: no key */
    double armed;  /* New key: the first ENT, the second within 3 s */
    char enc[MK_NAME + 1]; /* channels.vfo_0.extra.encr_key: the encryption key, empty off */
} mset;
static const char *mset_enc(void)
{
    return mset.enc;
}

static sms_edit_t medit;
static enum { ME_DST, ME_TEXT, ME_TO, ME_QTH, ME_CALL, ME_KNAME } medit_for;
static char m17_to[10]; /* destination of the SMS being sent */

static void call_edit(void)
{
    sms_init_as(&medit, 9, true, su.call);
    medit_for = ME_CALL;
    scr = S_MEDIT;
}

static void qth_edit(void)
{
    sms_init_as(&medit, 8, true, su.loc);
    medit_for = ME_QTH;
    scr = S_MEDIT;
}

static void mset_load(void)
{
    char *t = read_file(SETTINGS_FILE), v[64];
    char *x = t ? yaml_block(t, "vfo_0") : NULL;
    FILE *f;

    mset.can = 0;
    mset.meta = 0;
    snprintf(mset.dst, sizeof(mset.dst), "@ALL");
    if (x && yaml_first(x, "can", v, sizeof(v)))
        mset.can = atoi(v) & 15;
    if (x && yaml_first(x, "dst", v, sizeof(v)) && v[0])
        snprintf(mset.dst, sizeof(mset.dst), "%.9s", v);
    if (x && yaml_first(x, "meta", v, sizeof(v)))
        for (int i = 0; i < 3; i++)
            if (!strcasecmp(v, meta_kind[i]))
                mset.meta = i;
    mset.sign = x && yaml_first(x, "signed", v, sizeof(v)) && !strcmp(v, "true");
    mset.enc[0] = '\0';
    if (x && yaml_first(x, "encr_key", v, sizeof(v)) && strcmp(v, "null") && strcmp(v, "~") &&
        mk_name_ok(v))
        snprintf(mset.enc, sizeof(mset.enc), "%s", v);
    free(x);
    x = t ? yaml_block(t, "m17") : NULL;
    mset.fargan = x && yaml_first(x, "fargan", v, sizeof(v)) && !strcmp(v, "true");
    snprintf(mset.text, sizeof(mset.text), "LinHT"); /* until one is saved */
    if ((f = fopen(M17_META_FILE, "r"))) {
        mset.text[0] = '\0';
        size_t n = fread(mset.text, 1, M17_META_MAX, f);
        mset.text[n] = '\0';
        mset.text[strcspn(mset.text, "\r\n")] = '\0';
        fclose(f);
    }
    free(x);
    free(t);
}

static double state_dirty_at; /* when a frequency changed, 0 saved */
static bool vfo0_dirty;

static void set_freq(long hz)
{
    if (hz < F_MIN || hz > F_MAX) {
        say("356-512 MHz only");
        return;
    }
    if (tt.tx) {
        say("not while sending");
        return;
    }
    st.freq[st.mode] = hz;
    if (is_child(st.mode))
        tetra_cmd("freq %ld\n", hz);
    else
        sx_tune(hz);
    if (st.mode == M_M17) {
        cfg.m17_freq = hz;
        vfo0_dirty = true;
    }
    /* saved 2 s after the last change (state_flush): not a write per
     * step while tuning fast */
    state_dirty_at = now_s();
}

/* the frequencies to menu-state (and M17's to vfo_0 of settings.yaml), if they
 * changed */
static void state_flush(void)
{
    if (!state_dirty_at)
        return;
    if (vfo0_dirty) {
        char v[16];
        snprintf(v, sizeof(v), "%ld", cfg.m17_freq);
        yaml_set_vfo0("rx_freq", v);
        yaml_set_vfo0("tx_freq", v);
        vfo0_dirty = false;
    }
    save_state();
    state_dirty_at = 0;
}

static uint32_t mono_ms(void)
{
    return (uint32_t)(now_s() * 1000);
}

static void keys_twrite(enum key k)
{
    char c = 0;

    if (k >= K_0 && k <= K_9)
        c = (char)('0' + (k - K_0));
    else if (k == K_STAR)
        c = '*';
    else if (k == K_HASH)
        c = '#';
    else if (k == K_LEFT)
        c = '<';
    if (c) {
        sms_key(&tsms, c, mono_ms());
    } else if (k == K_ENT) {
        sms_commit(&tsms);
        if (tsms.text[0]) {
            snprintf(tsend_to, sizeof(tsend_to), "%ld", tt.gssi);
            if (is_tetra(st.mode) && reply_to[0]) /* a reply: to the station */
                snprintf(tsend_to, sizeof(tsend_to), "%.8s", reply_to);
            if (st.mode == M_M17) {
                mset_load();
                snprintf(m17_to, sizeof(m17_to), "%s", reply_to[0] ? reply_to : mset.dst);
            }
            scr = S_TSEND;
        }
    } else if (k == K_ESC) {
        sms_commit(&tsms); /* the draft is kept */
        scr = S_RX;
    }
}

static void keys_tsend(enum key k)
{
    size_t n = strlen(tsend_to);

    if (st.mode == M_M17) {
        if (k == K_ESC) {
            scr = S_TWRITE;
        } else if (k == K_STAR) {
            sms_init_as(&medit, 9, true, m17_to);
            medit_for = ME_TO;
            scr = S_MEDIT;
        } else if (k == K_ENT && tt.pid > 0 && !tt.tx && !tt.sending[0]) {
            snprintf(tt.sending, sizeof(tt.sending), "%s", tsms.text);
            snprintf(tt.sending_to, sizeof(tt.sending_to), "%s", m17_to);
            tetra_cmd("sms %s %s\n", m17_to, tsms.text);
            sms_init_as(&tsms, SMS_MAX, false, "");
            reply_to[0] = '\0';
            scr = S_RX;
        }
        return;
    }

    if (k >= K_0 && k <= K_9 && n < 8) {
        tsend_to[n] = (char)('0' + (k - K_0));
        tsend_to[n + 1] = '\0';
    } else if (k == K_LEFT && n) {
        tsend_to[n - 1] = '\0';
    } else if (k == K_ESC) {
        scr = S_TWRITE;
    } else if (k == K_ENT && n && tt.pid > 0 && !tt.tx && !tt.sending[0]) {
        tt.sending_dst = atol(tsend_to);
        snprintf(tt.sending, sizeof(tt.sending), "%s", tsms.text);
        tetra_cmd("sds %ld %s\n", tt.sending_dst, tsms.text);
        sms_init_as(&tsms, SDS_TEXT_MAX, false, "");
        reply_to[0] = '\0';
        scr = S_RX;
    }
}

static void draw_lines(const char *t, int row, int rows, Color c, bool cursor)
{
    const int cols = 26;
    char buf[SMS_MAX + SMS_WORD_MAX + 4], line[26 * 4 + 1];

    snprintf(buf, sizeof(buf), "%s%s", t, cursor ? "_" : "");
    int lines = (text_len(buf) + cols - 1) / cols;
    int first = lines > rows ? lines - rows : 0;
    const char *p = buf;
    for (int i = 0; i < lines; i++) { /* cols characters a line (UTF-8) */
        utf8_cut(line, sizeof(line), p, cols);
        if (i >= first)
            text(2, 14 + 12 * (row + i - first), c, line);
        p += strlen(line);
    }
}

static void draw_twrite(void)
{
    char v[SMS_MAX + SMS_WORD_MAX + 1], n[16];

    header(st.mode == M_M17 ? "M17 SMS" : "TETRA SDS");
    snprintf(n, sizeof(n), "%d/%d", (int)strlen(tsms.text), st.mode == M_M17 ? SMS_MAX : SDS_TEXT_MAX);
    text(2, 14, C_OK, sms_mode_name(&tsms));
    rtext(158, 14, C_DIM, n);
    sms_view(&tsms, v, sizeof(v));
    draw_lines(v, 1, 7, C_TXT, true);
    footer(sms_word_known(&tsms) ? "ENT ok P1 del # mode ESC" : "no such word, # for Abc", NULL);
}

static void draw_tsend(void)
{
    header("SEND?");
    if (st.mode == M_M17) {
        kv(0, false, "To", C_VAL, "%s", m17_to);
        draw_lines(tsms.text, 1, 7, C_TXT, false);
        footer("ENT send  * to  ESC back", NULL);
        return;
    }
    kv(0, false, "To", C_VAL, "%s%s", tsend_to, atol(tsend_to) == tt.gssi ? " (group)" : "");
    draw_lines(tsms.text, 1, 7, C_TXT, false);
    footer("0-9 to  ENT send  ESC back", NULL);
}

/* TETRA settings: the identity and the TMO timeslot, saved on ESC */
#define TS_ROWS (TI_N + 5) /* the identity, TX power, noise reduction, FARGAN, cipher keys, TX cipher */
#define TS_FG (TI_N + 2)
#define TS_KEYS (TI_N + 3)
#define TS_TXC (TI_N + 4)
static void tkeys_open(void);
static struct {
    char v[TI_N][10];
    int sel;    /* TI_N: the TX power */
    bool typed;
    float w0;   /* the power when opened */
    int sck0;   /* the TX cipher when opened */
    bool fg0;   /* FARGAN when opened */
    int pend;   /* TX cipher on: the SCK, until the warning is confirmed */
} tset;

/* TX cipher: the next SCK number of the key file (1-30) up or down, 0 off */
static int txc_step(int cur, int dir)
{
    struct tetra_key k[TK_MAX];
    int n = tk_load(TETRA_KEYS_FILE, k, TK_MAX), best = 0;

    for (int i = 0; i < n; i++) {
        int x = k[i].type == TK_SCK && k[i].num <= 30 ? k[i].num : 0;
        if (!x || x == cur)
            continue;
        if (dir > 0 && x > cur && (!best || x < best))
            best = x;
        if (dir < 0 && (cur == 0 || x < cur) && (!best || x > best))
            best = x;
    }
    memset(k, 0, sizeof(k));
    return best; /* past the last one: off */
}

static void tset_open(void)
{
    tetra_ident_load();
    for (int i = 0; i < TI_N; i++)
        snprintf(tset.v[i], sizeof(tset.v[i]), "%ld", tid.v[i]);
    tset.sel = tetra_issi() ? 0 : TI_ISSI;
    tset.typed = false;
    tset.w0 = cfg.tetra_w;
    tset.sck0 = cfg.tetra_sck;
    tset.fg0 = cfg.tetra_fargan;
    scr = S_TSET;
}

/* encryption on (TETRA SET TX cipher, M17 SET Encryption): a warning to
 * confirm, each time */
static bool cw_m17;              /* for M17 SET, else TETRA SET */
static char cw_name[MK_NAME + 1]; /* M17: the key */

static void keys_tcwarn(enum key k)
{
    if (k == K_ENT && cw_m17)
        snprintf(mset.enc, sizeof(mset.enc), "%s", cw_name);
    else if (k == K_ENT)
        cfg.tetra_sck = tset.pend;
    if (k == K_ENT || k == K_ESC)
        scr = cw_m17 ? S_MSET : S_TSET;
}

static void draw_tcwarn(void)
{
    static const char *const l[] = {
        "Encrypted transmissions",
        "may be illegal where you",
        "are, for example on the",
        "amateur bands of many",
        "countries.",
        "You are responsible for",
        "checking the local rules.",
    };

    header(cw_m17 ? "ENCRYPT" : "TX CIPHER"); /* 9 characters at most: the clock */
    for (int i = 0; i < 7; i++)
        text(2, 14 + 12 * i + (i >= 5 ? 6 : 0), i >= 5 ? C_TXT : C_WARN, l[i]);
    footer("ENT I understand  ESC no", NULL);
}

static void keys_tset(enum key k)
{
    char *v = tset.v[tset.sel < TI_N ? tset.sel : 0];
    size_t n = strlen(v), max = (size_t)snprintf(NULL, 0, "%ld", ti[tset.sel < TI_N ? tset.sel : 0].max);

    if (k == K_UP || k == K_DOWN) {
        tset.sel = (tset.sel + (k == K_UP ? TS_ROWS - 1 : 1)) % TS_ROWS;
        tset.typed = false;
    } else if (tset.sel == TS_KEYS && k == K_ENT) {
        tkeys_open();
    } else if (tset.sel == TI_N && (k == K_LEFT || k == K_RIGHT)) {
        txp_step(st.mode, k == K_RIGHT ? 1 : -1);
    } else if (tset.sel == TI_N + 1 && (k == K_LEFT || k == K_RIGHT)) {
        nr_step(st.mode, 1);
    } else if (tset.sel == TS_FG && (k == K_LEFT || k == K_RIGHT)) {
        cfg.tetra_fargan = !cfg.tetra_fargan;
    } else if (tset.sel == TS_TXC && (k == K_LEFT || k == K_RIGHT)) {
        int x = txc_step(cfg.tetra_sck, k == K_RIGHT ? 1 : -1);
        if (x && !cfg.tetra_sck) { /* off to on: the warning first */
            tset.pend = x;
            cw_m17 = false;
            scr = S_TCWARN;
        } else {
            cfg.tetra_sck = x;
        }
    } else if (tset.sel >= TI_N && k != K_ESC) {
        return;
    } else if (k >= K_0 && k <= K_9) {
        if (!tset.typed)
            v[0] = '\0', n = 0;
        tset.typed = true;
        if (n < max && !(n == 1 && v[0] == '0')) {
            v[n] = (char)('0' + (k - K_0));
            v[n + 1] = '\0';
        } else if (n == 1 && v[0] == '0') {
            v[0] = (char)('0' + (k - K_0));
        }
    } else if (k == K_LEFT && n) {
        v[n - 1] = '\0';
        tset.typed = true;
    } else if (k == K_ESC) {
        char msg[32];
        bool ok = true, changed = false;

        for (int i = 0; i < TI_N; i++) {
            char *e;
            long x = strtol(tset.v[i], &e, 10);
            if (!tset.v[i][0] || *e || x < ti[i].min || x > ti[i].max) {
                snprintf(msg, sizeof(msg), "%s: %ld-%ld", ti[i].label, ti[i].min, ti[i].max);
                say(msg);
                tset.sel = i;
                tset.typed = false;
                return;
            }
        }
        tetra_ident_load();
        if (cfg.tetra_w != tset.w0) {
            char w[24];
            snprintf(w, sizeof(w), "%g", (double)cfg.tetra_w);
            changed = true;
            ok = yaml_set("tetra", "tx_power", w, "#TX power level: 0.1 0.2 0.5 1 2 (2: 1.2 W)") == 0;
        }
        if (ok && cfg.tetra_fargan != tset.fg0) { /* linht-tetra reads it again: no restart */
            changed = true;
            ok = yaml_set("tetra", "fargan", cfg.tetra_fargan ? "true" : "false",
                          "#neural voice (FARGAN) for received speech, 16 kHz, about half a CPU core") == 0;
        }
        if (ok && cfg.tetra_sck != tset.sck0) {
            char v[8];
            snprintf(v, sizeof(v), "%d", cfg.tetra_sck);
            changed = true;
            ok = yaml_set("tetra", "tx_cipher", v,
                          "#DMO TX encryption with this SCK, 0 clear. May be illegal: check the local rules") == 0;
        }
        const int nrs = ok ? nr_save() : 0;
        ok &= nrs >= 0;
        changed |= nrs != 0;
        for (int i = 0; ok && i < TI_N; i++) {
            if (atol(tset.v[i]) == tid.v[i])
                continue;
            changed = true;
            ok = yaml_set(i == TI_ISSI ? "settings" : "tetra", ti[i].key, tset.v[i], ti[i].comment) == 0;
        }
        scr = S_RX;
        if (!ok) {
            say("saving failed");
        } else if (changed) {
            say("saved");
            bool ident = false;
            for (int i = 0; i < TI_N; i++)
                ident |= atol(tset.v[i]) != tid.v[i];
            ident |= cfg.tetra_sck != tset.sck0; /* linht-tetra -k */
            if (ident && tt.pid > 0 && !tt.tx) { /* takes the new identity */
                tetra_stop();
                tetra_start(st.mode);
            }
        }
    }
}

static void draw_tset(void)
{
    int top = tset.sel > 7 ? tset.sel - 7 : 0; /* 8 rows fit: the list scrolls */

    header("TETRA SET");
    for (int i = 0; i < TI_N; i++) {
        bool sel = i == tset.sel;
        bool unset = i == TI_ISSI && atol(tset.v[i]) == 0 && !(sel && tset.typed);
        if (i < top || i - top > 7)
            continue;
        if (unset && tid.dmr) {
            kv(i - top, sel, ti[i].label, C_VAL, "DMR %ld", tid.dmr);
            continue;
        }
        kv(i - top, sel, ti[i].label, unset ? C_BAD : C_VAL, "%s%s", unset ? "not set" : tset.v[i],
           sel && tset.typed ? "_" : "");
    }
    if (TI_N - top >= 0 && TI_N - top <= 7) {
        char w[24];
        txp_label(st.mode, w, sizeof(w));
        kv(TI_N - top, tset.sel == TI_N, "TX power", C_VAL, "\u25c0 %s \u25b6", w);
    }
    if (TI_N + 1 - top >= 0 && TI_N + 1 - top <= 7)
        kv(TI_N + 1 - top, tset.sel == TI_N + 1, "Noise red.", C_VAL, "\u25c0 %s \u25b6", nr_name(st.mode));
    if (TS_FG - top >= 0 && TS_FG - top <= 7)
        kv(TS_FG - top, tset.sel == TS_FG, "FARGAN", cfg.tetra_fargan ? C_OK : C_VAL, "\u25c0 %s \u25b6",
           cfg.tetra_fargan ? "on" : "off");
    if (TS_KEYS - top <= 7) { /* the list scrolls: only the 8 rows above the footer */
        struct tetra_key k[TK_MAX];
        int n = tk_load(TETRA_KEYS_FILE, k, TK_MAX);
        memset(k, 0, sizeof(k));
        kv(TS_KEYS - top, tset.sel == TS_KEYS, "Cipher keys", n ? C_VAL : C_DIM, n ? "%d" : "none", n);
    }
    if (TS_TXC - top <= 7) {
        if (cfg.tetra_sck)
            kv(TS_TXC - top, tset.sel == TS_TXC, "TX cipher", C_WARN, "\u25c0 SCK %d \u25b6", cfg.tetra_sck);
        else
            kv(TS_TXC - top, tset.sel == TS_TXC, "TX cipher", C_DIM, "\u25c0 off \u25b6");
    }
    footer(tset.sel == TI_ISSI && !tset.typed ? "0: the DMR ID of Setup" : tset.sel == TS_KEYS ? "ENT open  ESC save"
           : tset.sel == TS_TXC ? AR_LR " DMO only  ESC save"
           : tset.sel >= TI_N ? AR_LR " change  ESC save" : "0-9 set  P1 del  ESC save", NULL);
}

/* ---- TETRA SET, Cipher keys: the list and the editor (tetra_keys.h) ---------
 * The keys of TEA1-TEA3 for receiving encrypted TMO and DMO: an SCK by its
 * number, a CCK by its network (MCC, MNC) and CCK identifier (empty: any).
 * linht-tetra reads them at its start: a change restarts a running TETRA
 * mode. The list shows only the first digits of a key. */
static struct {
    struct tetra_key k[TK_MAX];
    int n, sel, armed; /* armed: the key P1 deletes at its second press, -1 none */
    bool changed;
} tkl;

static struct {
    struct tetra_key k;
    int idx;   /* in tkl, -1 a new key */
    int sel;
    char num[12], mcc[12], mnc[12], id[12], hex[2 * TK_BYTES + 1]; /* room for any int */
} tke;

static void tkeys_open(void)
{
    tkl.n = tk_load(TETRA_KEYS_FILE, tkl.k, TK_MAX);
    tkl.sel = 0;
    tkl.armed = -1;
    tkl.changed = false;
    scr = S_TKEYS;
}

static bool tkeys_save(void)
{
    bool ok = tk_save(TETRA_KEYS_FILE, tkl.k, tkl.n);
    say(ok ? "saved" : "saving failed");
    tkl.changed |= ok;
    return ok;
}

static void tkey_open(int idx)
{
    memset(&tke, 0, sizeof(tke));
    tke.idx = idx;
    if (idx >= 0) {
        tke.k = tkl.k[idx];
        tk_to_hex(tke.k.k, tke.hex);
    } else {
        tke.k.type = TK_SCK;
        tke.k.num = 1;
        tke.k.alg = 1;
        tke.k.cck_id = -1;
    }
    snprintf(tke.num, sizeof(tke.num), "%d", tke.k.num ? tke.k.num : 1);
    snprintf(tke.mcc, sizeof(tke.mcc), "%d", tke.k.mcc);
    snprintf(tke.mnc, sizeof(tke.mnc), "%d", tke.k.mnc);
    if (tke.k.cck_id >= 0)
        snprintf(tke.id, sizeof(tke.id), "%d", tke.k.cck_id);
    scr = S_TKEY;
}

static void keys_tkeys(enum key k)
{
    if (k == K_UP || k == K_DOWN) {
        tkl.sel = (tkl.sel + (k == K_UP ? tkl.n : 1)) % (tkl.n + 1);
        tkl.armed = -1;
    } else if (k == K_ENT) {
        tkey_open(tkl.sel < tkl.n ? tkl.sel : -1);
    } else if (k == K_LEFT && tkl.sel < tkl.n) {
        if (tkl.armed != tkl.sel) {
            tkl.armed = tkl.sel;
            say("P1 again: delete");
            return;
        }
        memmove(&tkl.k[tkl.sel], &tkl.k[tkl.sel + 1], (size_t)(tkl.n - tkl.sel - 1) * sizeof(tkl.k[0]));
        memset(&tkl.k[--tkl.n], 0, sizeof(tkl.k[0]));
        tkl.armed = -1;
        if (tkl.sel > tkl.n)
            tkl.sel = tkl.n;
        tkeys_save();
    } else if (k == K_ESC) {
        bool changed = tkl.changed;
        memset(tkl.k, 0, sizeof(tkl.k));
        scr = S_TSET;
        if (changed && tt.pid > 0 && !tt.tx) { /* linht-tetra reads them at its start */
            tetra_stop();
            tetra_start(st.mode);
        }
    }
}

static void draw_tkeys(void)
{
    int top = tkl.sel > 7 ? tkl.sel - 7 : 0;
    char hex[2 * TK_BYTES + 1], l[24], v[32];

    header("TEA KEYS");
    for (int i = top; i <= tkl.n && i - top < 8; i++) {
        bool sel = i == tkl.sel;
        if (i == tkl.n) {
            kv(i - top, sel, "+ new key", C_DIM, "%s", "");
            break;
        }
        tk_to_hex(tkl.k[i].k, hex);
        if (tkl.k[i].type == TK_SCK)
            snprintf(l, sizeof(l), "SCK %d", tkl.k[i].num);
        else if (tkl.k[i].cck_id < 0)
            snprintf(l, sizeof(l), "CCK %d/%d", tkl.k[i].mcc, tkl.k[i].mnc);
        else
            snprintf(l, sizeof(l), "CCK %d/%d %d", tkl.k[i].mcc, tkl.k[i].mnc, tkl.k[i].cck_id);
        snprintf(v, sizeof(v), "TEA%d %.4s..", tkl.k[i].alg, hex);
        kv(i - top, sel, l, tkl.armed == i ? C_WARN : C_VAL, "%s", v);
    }
    memset(hex, 0, sizeof(hex));
    footer(tkl.sel < tkl.n ? "ENT edit  P1 del  ESC back" : "ENT new key  ESC back", NULL);
}

/* the rows of the editor: Type, then SCK: Number, or CCK: MCC MNC CCK ID, then
 * Algorithm and Key */
enum { TE_TYPE, TE_NUM, TE_MCC, TE_MNC, TE_ID, TE_ALG, TE_KEY };

static int tkey_rows(int *r)
{
    int n = 0;
    r[n++] = TE_TYPE;
    if (tke.k.type == TK_SCK) {
        r[n++] = TE_NUM;
    } else {
        r[n++] = TE_MCC;
        r[n++] = TE_MNC;
        r[n++] = TE_ID;
    }
    r[n++] = TE_ALG;
    r[n++] = TE_KEY;
    return n;
}

static char *tkey_field(int row, size_t *max)
{
    switch (row) {
    case TE_NUM: *max = 2; return tke.num;
    case TE_MCC: *max = 4; return tke.mcc;
    case TE_MNC: *max = 5; return tke.mnc;
    case TE_ID: *max = 5; return tke.id;
    case TE_KEY: *max = 2 * TK_BYTES; return tke.hex;
    default: *max = 0; return NULL;
    }
}

static void keys_tkey(enum key k)
{
    int r[8], n = tkey_rows(r), row = r[tke.sel < n ? tke.sel : 0];
    size_t max, len;
    char *f = tkey_field(row, &max);

    len = f ? strlen(f) : 0;
    if (k == K_UP || k == K_DOWN) {
        tke.sel = (tke.sel + (k == K_UP ? n - 1 : 1)) % n;
    } else if (row == TE_TYPE && (k == K_LEFT || k == K_RIGHT)) {
        tke.k.type = tke.k.type == TK_SCK ? TK_CCK : TK_SCK;
    } else if (row == TE_ALG && (k == K_LEFT || k == K_RIGHT)) {
        tke.k.alg = (tke.k.alg + (k == K_RIGHT ? 0 : 1)) % 3 + 1;
    } else if (row == TE_NUM && k == K_0 && len == 0) {
        say("SCK number: 1-32"); /* no SCK 0, and no leading zero */
    } else if (f && k >= K_0 && k <= K_9 && len < max) {
        /* the numbers: a digit that takes one out of its range is not taken */
        static const struct { int row; long top; const char *why; } lim[] = {
            { TE_NUM, 32, "SCK number: 1-32" }, { TE_MCC, 1023, "MCC: 0-1023" },
            { TE_MNC, 16383, "MNC: 0-16383" }, { TE_ID, 65535, "CCK ID: 0-65535" },
        };
        f[len] = (char)('0' + (k - K_0));
        f[len + 1] = '\0';
        for (size_t i = 0; i < sizeof(lim) / sizeof(lim[0]); i++)
            if (lim[i].row == row && atol(f) > lim[i].top) {
                f[len] = '\0';
                say(lim[i].why);
            }
    } else if (row == TE_KEY && k == K_STAR && len) {
        /* the last digit: 2 A B C 2, 3 D E F 3 */
        static const char from[] = "2ABC3DEF", to[] = "ABC2DEF3";
        const char *c = strchr(from, f[len - 1]);
        if (c)
            f[len - 1] = to[c - from];
    } else if (f && k == K_LEFT && len) {
        f[len - 1] = '\0';
    } else if (k == K_ENT) {
        struct tetra_key t = tke.k;
        if (!tk_from_hex(tke.hex, t.k)) {
            say("the key: 20 hex digits");
            return;
        }
        if (t.type == TK_SCK) {
            t.num = atoi(tke.num);
            if (t.num < 1 || t.num > 32) {
                say("SCK number: 1-32");
                return;
            }
        } else {
            t.mcc = atoi(tke.mcc);
            t.mnc = atoi(tke.mnc);
            t.cck_id = tke.id[0] ? atoi(tke.id) : -1;
            if (!tke.mcc[0] || !tke.mnc[0] || t.mcc > 1023 || t.mnc > 16383 || t.cck_id > 65535) {
                say("MCC 0-1023, MNC 0-16383");
                return;
            }
        }
        if (tke.idx < 0 && tkl.n >= TK_MAX) {
            say("the list is full");
            return;
        }
        if (tke.idx < 0) {
            tke.idx = tkl.n++;
            tkl.sel = tke.idx;
        }
        tkl.k[tke.idx] = t;
        memset(&t, 0, sizeof(t));
        memset(&tke, 0, sizeof(tke));
        tkeys_save();
        scr = S_TKEYS;
    } else if (k == K_ESC) {
        memset(&tke, 0, sizeof(tke));
        scr = S_TKEYS;
    }
}

static void draw_tkey(void)
{
    static const char *lab[] = { "Type", "SCK number", "MCC", "MNC", "CCK ID", "Algorithm", "Key" };
    int r[8], n = tkey_rows(r);

    header(tke.idx < 0 ? "NEW KEY" : "EDIT KEY");
    for (int i = 0; i < n; i++) {
        bool sel = i == tke.sel;
        size_t max;
        char *f = tkey_field(r[i], &max);
        if (r[i] == TE_TYPE)
            kv(i, sel, lab[r[i]], C_VAL, "\u25c0 %s \u25b6", tke.k.type == TK_SCK ? "SCK" : "CCK");
        else if (r[i] == TE_ALG)
            kv(i, sel, lab[r[i]], C_VAL, "\u25c0 TEA%d \u25b6", tke.k.alg);
        else if (r[i] == TE_KEY) /* 20 digits: the line below the label */
            kv(i, sel, lab[r[i]], strlen(f) == 2 * TK_BYTES ? C_VAL : C_WARN, "%s%s", f, sel ? "_" : "");
        else if (r[i] == TE_NUM) { /* 1-32, red until it is one */
            int v = atoi(f);
            kv(i, sel, lab[r[i]], v >= 1 && v <= 32 ? C_VAL : C_BAD, "%s%s",
               !f[0] && !sel ? "1-32" : f, sel ? "_" : "");
        } else /* MCC and MNC are needed, the CCK ID is not */
            kv(i, sel, lab[r[i]], !f[0] && r[i] != TE_ID ? C_BAD : C_VAL, "%s%s",
               r[i] == TE_ID && !f[0] && !sel ? "any" : f, sel ? "_" : "");
    }
    {
        int row = r[tke.sel < n ? tke.sel : 0];
        footer(row == TE_TYPE || row == TE_ALG ? AR_LR " change  ENT save" :
               row == TE_KEY ? "0-9 * A-F P1 del ENT save" : "0-9  P1 del  ENT save  ESC", NULL);
    }
}

/* ---- M17 SET, Cipher keys: the list and the editor (m17_keys.h) -----------
 * Named AES keys (128, 192, 256 bits) and scrambler seeds (8, 16, 24 bits).
 * M17 SET, Encryption picks the one of the channel, for RX and TX:
 * linht-m17 reads it at each call and transmission. The list shows only
 * the first digits of a key. */
static struct {
    struct m17_key k[MK_MAX];
    int n, sel, armed; /* armed: the key P1 deletes at its second press, -1 none */
} mkl;

static struct {
    struct m17_key k;
    int idx; /* in mkl, -1 a new key */
    int sel;
    char old[MK_NAME + 1]; /* the name it had */
    char hex[65];
} mke;

enum { MKE_NAME, MKE_KIND, MKE_KEY, MKE_N };
static const struct { bool aes; int bits; const char *name; } mk_kinds[6] = {
    { true, 128, "AES-128" }, { true, 192, "AES-192" }, { true, 256, "AES-256" },
    { false, 8, "Scrambler 8" }, { false, 16, "Scrambler 16" }, { false, 24, "Scrambler 24" },
};

static int mk_kind(const struct m17_key *k)
{
    for (int i = 0; i < 6; i++)
        if (mk_kinds[i].aes == k->aes && mk_kinds[i].bits == k->bits)
            return i;
    return 2;
}

/* M17 SET, Encryption: the next key name of the file up or down, "" off */
static void mkey_step(const char *cur, int dir, char out[MK_NAME + 1])
{
    struct m17_key k[MK_MAX];
    int n = mk_load(M17_KEYS_FILE, k, MK_MAX), i = -1;

    for (int j = 0; j < n; j++)
        if (!strcmp(k[j].name, cur))
            i = j;
    /* off is before the first and after the last */
    i = (i + 1 + (dir > 0 ? 1 : n)) % (n + 1) - 1;
    snprintf(out, MK_NAME + 1, "%s", i >= 0 ? k[i].name : "");
    memset(k, 0, sizeof(k));
}

static void mkeys_open(void)
{
    mkl.n = mk_load(M17_KEYS_FILE, mkl.k, MK_MAX);
    mkl.sel = 0;
    mkl.armed = -1;
    scr = S_MKEYS;
}

static bool mkeys_save(void)
{
    bool ok = mk_save(M17_KEYS_FILE, mkl.k, mkl.n);
    say(ok ? "saved" : "saving failed");
    return ok;
}

static void mkey_open(int idx)
{
    memset(&mke, 0, sizeof(mke));
    mke.idx = idx;
    if (idx >= 0) {
        mke.k = mkl.k[idx];
        mk_to_hex(&mke.k, mke.hex);
        snprintf(mke.old, sizeof(mke.old), "%s", mke.k.name);
    } else {
        mke.k.aes = true;
        mke.k.bits = 256;
    }
    scr = S_MKEY;
}

/* the name typed in KEY NAME: false (and why) if it cannot be one */
static bool mkey_name(char *t)
{
    for (char *c = t; *c; c++)
        if (*c == ' ')
            *c = '_';
    if (!mk_name_ok(t)) {
        say("1-12 of A-Z 0-9 - _");
        return false;
    }
    for (int i = 0; i < mkl.n; i++)
        if (i != mke.idx && !strcmp(mkl.k[i].name, t)) {
            say("that name is taken");
            return false;
        }
    snprintf(mke.k.name, sizeof(mke.k.name), "%s", t);
    return true;
}

static void keys_mkeys(enum key k)
{
    if (k == K_UP || k == K_DOWN) {
        mkl.sel = (mkl.sel + (k == K_UP ? mkl.n : 1)) % (mkl.n + 1);
        mkl.armed = -1;
    } else if (k == K_ENT) {
        mkey_open(mkl.sel < mkl.n ? mkl.sel : -1);
    } else if (k == K_LEFT && mkl.sel < mkl.n) {
        if (mkl.armed != mkl.sel) {
            mkl.armed = mkl.sel;
            say("P1 again: delete");
            return;
        }
        if (!strcmp(mkl.k[mkl.sel].name, mset.enc))
            mset.enc[0] = '\0'; /* it was the channel's: encryption off */
        memmove(&mkl.k[mkl.sel], &mkl.k[mkl.sel + 1], (size_t)(mkl.n - mkl.sel - 1) * sizeof(mkl.k[0]));
        memset(&mkl.k[--mkl.n], 0, sizeof(mkl.k[0]));
        mkl.armed = -1;
        if (mkl.sel > mkl.n)
            mkl.sel = mkl.n;
        mkeys_save();
    } else if (k == K_ESC) {
        memset(mkl.k, 0, sizeof(mkl.k));
        scr = S_MSET;
    }
}

static void draw_mkeys(void)
{
    int top = mkl.sel > 7 ? mkl.sel - 7 : 0;
    char hex[65];

    header("M17 KEYS");
    for (int i = top; i <= mkl.n && i - top < 8; i++) {
        bool sel = i == mkl.sel;
        if (i == mkl.n) {
            kv(i - top, sel, "+ new key", C_DIM, "%s", "");
            break;
        }
        mk_to_hex(&mkl.k[i], hex);
        kv(i - top, sel, mkl.k[i].name, mkl.armed == i ? C_WARN : C_VAL, "%s%d %.4s..",
           mkl.k[i].aes ? "AES" : "SCR", mkl.k[i].bits, hex);
    }
    memset(hex, 0, sizeof(hex));
    footer(mkl.sel < mkl.n ? "ENT edit  P1 del  ESC back" : "ENT new key  ESC back", NULL);
}

static void keys_mkey(enum key k)
{
    size_t len = strlen(mke.hex), max = (size_t)mke.k.bits / 4;

    if (k == K_UP || k == K_DOWN) {
        mke.sel = (mke.sel + (k == K_UP ? MKE_N - 1 : 1)) % MKE_N;
    } else if (mke.sel == MKE_NAME && k == K_ENT) {
        sms_init_as(&medit, MK_NAME, true, mke.k.name);
        medit_for = ME_KNAME;
        scr = S_MEDIT;
    } else if (mke.sel == MKE_KIND && (k == K_LEFT || k == K_RIGHT)) {
        int i = (mk_kind(&mke.k) + (k == K_RIGHT ? 1 : 5)) % 6;
        mke.k.aes = mk_kinds[i].aes;
        mke.k.bits = mk_kinds[i].bits;
        if (strlen(mke.hex) > (size_t)mke.k.bits / 4)
            mke.hex[mke.k.bits / 4] = '\0';
    } else if (mke.sel == MKE_KEY && k >= K_0 && k <= K_9 && len < max) {
        mke.hex[len] = (char)('0' + (k - K_0));
        mke.hex[len + 1] = '\0';
    } else if (mke.sel == MKE_KEY && k == K_STAR && len) {
        /* the last digit: 2 A B C 2, 3 D E F 3 */
        static const char from[] = "2ABC3DEF", to[] = "ABC2DEF3";
        const char *c = strchr(from, mke.hex[len - 1]);
        if (c)
            mke.hex[len - 1] = to[c - from];
    } else if (mke.sel == MKE_KEY && k == K_LEFT && len) {
        mke.hex[len - 1] = '\0';
    } else if (k == K_ENT) {
        struct m17_key t = mke.k;
        char m[40];
        if (!mk_name_ok(t.name)) {
            say("give it a name");
            mke.sel = MKE_NAME;
            return;
        }
        if (!mk_from_hex(mke.hex, t.aes, t.bits, t.k)) {
            snprintf(m, sizeof(m), "the key: %d hex digits%s", t.bits / 4, t.aes ? "" : ", not 0");
            say(m);
            mke.sel = MKE_KEY;
            return;
        }
        if (mke.idx < 0 && mkl.n >= MK_MAX) {
            say("the list is full");
            return;
        }
        if (mke.idx < 0) {
            mke.idx = mkl.n++;
            mkl.sel = mke.idx;
        }
        mkl.k[mke.idx] = t;
        if (mke.old[0] && !strcmp(mke.old, mset.enc)) /* renamed: the channel follows */
            snprintf(mset.enc, sizeof(mset.enc), "%s", t.name);
        memset(&t, 0, sizeof(t));
        memset(&mke, 0, sizeof(mke));
        mkeys_save();
        scr = S_MKEYS;
    } else if (k == K_ESC) {
        memset(&mke, 0, sizeof(mke));
        scr = S_MKEYS;
    }
}

static void draw_mkey(void)
{
    int bits = mke.k.bits, n = (int)strlen(mke.hex);
    char b[32];

    header(mke.idx < 0 ? "NEW KEY" : "EDIT KEY");
    kv(0, mke.sel == MKE_NAME, "Name", mke.k.name[0] ? C_VAL : C_WARN, "%s", mke.k.name[0] ? mke.k.name : "ENT");
    kv(1, mke.sel == MKE_KIND, "Kind", C_VAL, "\u25c0 %s \u25b6", mk_kinds[mk_kind(&mke.k)].name);
    kv(2, mke.sel == MKE_KEY, "Key", n == bits / 4 ? C_VAL : C_WARN, "%d/%d%s", n, bits / 4,
       mke.sel == MKE_KEY ? "_" : "");
    /* up to 64 digits: 24 a line below */
    for (int l = 0; l * 24 < n || (l == 0 && n == 0); l++) {
        snprintf(b, sizeof(b), "%.24s", mke.hex + l * 24);
        text(2, 14 + 12 * (3 + l), mke.sel == MKE_KEY ? C_TXT : C_DIM, n ? b : "--");
    }
    memset(b, 0, sizeof(b));
    footer(mke.sel == MKE_KIND ? AR_LR " change  ENT save" : mke.sel == MKE_KEY ? "0-9 * A-F P1 del ENT save" :
           "ENT name  ESC back", NULL);
}

/* the own public key (linht-m17 -k or -K: "CALL X||Y"), its start in fp */
static bool mset_key(const char *opt)
{
    char cmd[64], line[256], call[16], hex[160];
    FILE *p;
    bool ok = false;

    snprintf(cmd, sizeof(cmd), "%s %s 2>/dev/null", M17_BIN, opt);
    mset.fp[0] = '\0';
    if (!(p = popen(cmd, "r")))
        return false;
    if (fgets(line, sizeof(line), p) && sscanf(line, "%15s %159s", call, hex) == 2 &&
        strlen(hex) == 128) {
        snprintf(mset.fp, sizeof(mset.fp), "%.12s", hex);
        ok = true;
    }
    pclose(p);
    return ok;
}

static void mset_open(void)
{
    mset_load();
    mset_key("-k");
    mset.sel = 0;
    mset.armed = 0;
    scr = S_MSET;
}

static void mset_save(void)
{
    char v[32];
    bool ok;
    FILE *f;

    snprintf(v, sizeof(v), "%d", mset.can);
    ok = yaml_set_vfo0("can", v) == 0;
    snprintf(v, sizeof(v), "%g", (double)cfg.m17_w);
    ok &= yaml_set_sub("m17", "tx_power", v, "#TX power level, W: 0.1 0.2 0.5 1 2 5 (5: about 4.5)") == 0;
    snprintf(v, sizeof(v), "\"%s\"", mset.dst);
    ok &= yaml_set_vfo0("dst", v) == 0;
    snprintf(v, sizeof(v), "\"%s\"", meta_kind[mset.meta]);
    ok &= yaml_set_vfo0("meta", v) == 0;
    ok &= nr_save() >= 0;
    ok &= yaml_set_vfo0("signed", mset.sign ? "true" : "false") == 0;
    /* encryption: the key name, null off (lines of the stock settings.yaml) */
    if (mset.enc[0])
        snprintf(v, sizeof(v), "\"%s\"", mset.enc);
    else
        snprintf(v, sizeof(v), "null");
    ok &= yaml_set_vfo0("encr_key", v) == 0;
    ok &= yaml_set_vfo0("encrypted", mset.enc[0] ? "true" : "false") == 0;
    ok &= yaml_set_sub("m17", "fargan", mset.fargan ? "true" : "false",
                       "#neural voice (FARGAN) for received speech, 16 kHz, about half a CPU core") == 0;
    if (ok)
        cfg.fargan = mset.fargan;
    if ((f = fopen(M17_META_FILE ".tmp", "w"))) {
        fprintf(f, "%s\n", mset.text);
        ok &= close_synced(f) == 0 && rename(M17_META_FILE ".tmp", M17_META_FILE) == 0;
    } else
        ok = false;
    /* linht-m17 reads them at each transmission */
    say(ok ? "saved" : "saving failed");
}

static void keys_mset(enum key k)
{
    if (k == K_UP || k == K_DOWN) {
        mset.sel = (mset.sel + (k == K_UP ? MS_N - 1 : 1)) % MS_N;
        mset.armed = 0;
    } else if ((k == K_LEFT || k == K_RIGHT) && mset.sel == MS_SIGN) {
        if (!mset.sign && !mset.fp[0])
            say("no key: New key first");
        else
            mset.sign = !mset.sign;
    } else if (k == K_ENT && mset.sel == MS_KEY) {
        /* a new key replaces the one others may trust: ENT twice */
        if (mset.armed && now_s() - mset.armed <= 3) {
            mset.armed = 0;
            say(mset_key("-K") ? "new key made" : "key failed");
        } else {
            mset.armed = now_s();
            say(mset.fp[0] ? "ENT again: replace the key" : "ENT again: make a key");
        }
    } else if ((k == K_LEFT || k == K_RIGHT) && mset.sel == MS_TXP) {
        txp_step(M_M17, k == K_RIGHT ? 1 : -1);
    } else if ((k == K_LEFT || k == K_RIGHT) && mset.sel == MS_NR) {
        nr_step(M_M17, 1);
    } else if ((k == K_LEFT || k == K_RIGHT) && mset.sel == MS_FARGAN) {
        mset.fargan = !mset.fargan;
    } else if ((k == K_LEFT || k == K_RIGHT) && mset.sel == MS_ENC) {
        char x[MK_NAME + 1];
        mkey_step(mset.enc, k == K_RIGHT ? 1 : -1, x);
        if (x[0] && !mset.enc[0]) { /* off to on: the warning first */
            snprintf(cw_name, sizeof(cw_name), "%s", x);
            cw_m17 = true;
            scr = S_TCWARN;
        } else {
            snprintf(mset.enc, sizeof(mset.enc), "%s", x);
        }
    } else if (k == K_ENT && mset.sel == MS_CKEYS) {
        mkeys_open();
    } else if ((k == K_LEFT || k == K_RIGHT) && mset.sel == MS_CAN) {
        mset.can = (mset.can + (k == K_RIGHT ? 1 : 15)) % 16;
    } else if ((k == K_LEFT || k == K_RIGHT) && mset.sel == MS_META) {
        mset.meta = (mset.meta + (k == K_RIGHT ? 1 : 2)) % 3;
    } else if (k == K_ENT && mset.sel == MS_DST) {
        sms_init_as(&medit, 9, true, mset.dst);
        medit_for = ME_DST;
        scr = S_MEDIT;
    } else if (k == K_ENT && mset.sel == MS_TEXT) {
        sms_init_as(&medit, M17_META_MAX, false, mset.text);
        medit_for = ME_TEXT;
        scr = S_MEDIT;
    } else if (k == K_ESC) {
        mset_save();
        scr = S_RX;
    }
}

/* a row, when it is among the MS_ROWS in sight */
#define ms_row(n, ...) do { \
        int row_ = (n) - (mset.sel >= MS_ROWS ? mset.sel - MS_ROWS + 1 : 0); \
        if (row_ >= 0 && row_ < MS_ROWS) \
            kv(row_, mset.sel == (n), __VA_ARGS__); \
    } while (0)

static void draw_mset(void)
{
    header("M17 SET");
    ms_row(MS_CAN, "CAN", C_VAL, "\u25c0 %d \u25b6", mset.can);
    ms_row(MS_DST, "Destination", C_VAL, "%s", mset.dst);
    ms_row(MS_META, "META", C_VAL, "\u25c0 %s \u25b6", meta_kind[mset.meta]);
    ms_row(MS_TEXT, "META text", C_VAL, "%.13s%s", mset.text[0] ? mset.text : "--",
       strlen(mset.text) > 13 ? ".." : "");
    {
        char w[24];
        txp_label(M_M17, w, sizeof(w));
        ms_row(MS_TXP, "TX power", C_VAL, "\u25c0 %s \u25b6", w);
    }
    ms_row(MS_NR, "Noise red.", cfg.nr[NRG_M17] ? C_OK : C_VAL, "\u25c0 %s \u25b6", nr_name(M_M17));
    ms_row(MS_FARGAN, "FARGAN", mset.fargan ? C_OK : C_VAL, "\u25c0 %s \u25b6", mset.fargan ? "on" : "off");
    {
        struct m17_key ek;
        bool have = mset.enc[0] && mk_find(M17_KEYS_FILE, mset.enc, &ek);
        memset(&ek, 0, sizeof(ek));
        ms_row(MS_ENC, "Encryption", !mset.enc[0] ? C_DIM : have ? C_WARN : C_BAD, "\u25c0 %s%s \u25b6",
               mset.enc[0] ? mset.enc : "off", mset.enc[0] && !have ? "?" : "");
        struct m17_key kk[MK_MAX];
        int n = mk_load(M17_KEYS_FILE, kk, MK_MAX);
        memset(kk, 0, sizeof(kk));
        ms_row(MS_CKEYS, "Cipher keys", n ? C_VAL : C_DIM, n ? "%d" : "none", n);
    }
    ms_row(MS_SIGN, "Signing", mset.sign ? C_OK : C_VAL, "\u25c0 %s \u25b6", mset.sign ? "on" : "off");
    ms_row(MS_KEY, "New key", mset.fp[0] ? C_VAL : C_WARN, "%s", mset.fp[0] ? "ENT" : "none yet");
    if (mset.sel == MS_NR) {
        text(2, 14 + 12 * 7, C_DIM, "Microphone, next PTT");
    } else if (mset.sel == MS_FARGAN) {
        text(2, 14 + 12 * 7, C_DIM, "Neural voice, for RX");
    } else if (mset.sel == MS_ENC || mset.sel == MS_CKEYS) {
        text(2, 14 + 12 * 7, C_DIM, "RX+TX, no META, SMS clear");
    } else if (mset.sel >= MS_SIGN) {
        char b[32];
        snprintf(b, sizeof(b), mset.fp[0] ? "Key %s.." : "No key: New key", mset.fp);
        text(2, 14 + 12 * 7, C_DIM, b);
    } else {
        text(2, 14 + 12 * 7, C_DIM, mset.meta == 2 ? "GNSS: position, live" : "TEXT: up to 52 characters");
    }
    footer(mset.sel == MS_DST || mset.sel == MS_TEXT ? "ENT edit  ESC save" :
           mset.sel == MS_CKEYS ? "ENT open  ESC save" :
           mset.sel == MS_KEY ? "ENT twice: key  ESC save" : AR_LR " change  ESC save", NULL);
}

static void keys_medit(enum key k)
{
    char c = 0;

    if (k >= K_0 && k <= K_9)
        c = (char)('0' + (k - K_0));
    else if (k == K_STAR)
        c = '*';
    else if (k == K_HASH)
        c = '#';
    else if (k == K_LEFT)
        c = '<';
    if (c) {
        sms_key(&medit, c, (uint32_t)(now_s() * 1000));
        return;
    }
    if (k == K_ESC) { /* not taken */
        scr = medit_for == ME_TO ? S_TSEND : medit_for == ME_KNAME ? S_MKEY :
              medit_for == ME_QTH || medit_for == ME_CALL ? S_SETUP : S_MSET;
        return;
    }
    if (k != K_ENT)
        return;
    sms_commit(&medit);
    if (medit_for == ME_QTH) {
        char *l = medit.text;
        if (l[0] && !loc_valid(l)) {
            say("a locator: JO91 or JO91sq");
            return;
        }
        /* written as usual: JO91sq36 */
        for (int i = 0; l[i]; i++)
            l[i] = (char)(i >= 4 && i < 6 ? tolower((unsigned char)l[i]) : toupper((unsigned char)l[i]));
        snprintf(su.loc, sizeof(su.loc), "%.8s", l);
        scr = S_SETUP;
        return;
    }
    if (medit_for == ME_CALL) {
        /* a station, not @ALL or a #group */
        if (!isalnum((unsigned char)medit.text[0]) || !sms_call_valid(medit.text)) {
            say("not a callsign");
            return;
        }
        snprintf(su.call, sizeof(su.call), "%.9s", medit.text);
        scr = S_SETUP;
        return;
    }
    if (medit_for == ME_KNAME) {
        if (!mkey_name(medit.text))
            return;
        scr = S_MKEY;
        return;
    }
    if (medit_for != ME_TEXT && !sms_call_valid(medit.text)) {
        say("not an M17 address");
        return;
    }
    if (medit_for == ME_DST)
        snprintf(mset.dst, sizeof(mset.dst), "%.9s", medit.text);
    else if (medit_for == ME_TO)
        snprintf(m17_to, sizeof(m17_to), "%.9s", medit.text);
    else
        snprintf(mset.text, sizeof(mset.text), "%.*s", M17_META_MAX, medit.text);
    scr = medit_for == ME_TO ? S_TSEND : S_MSET;
}

static void draw_medit(void)
{
    char v[SMS_MAX + SMS_WORD_MAX + 1], n[16];

    header(medit_for == ME_TEXT ? "META TEXT" : medit_for == ME_QTH ? "QTH LOC" :
           medit_for == ME_CALL ? "CALLSIGN" : medit_for == ME_KNAME ? "KEY NAME" : "M17 ADDR");
    snprintf(n, sizeof(n), "%d/%d", (int)strlen(medit.text),
             medit_for == ME_TEXT ? M17_META_MAX : medit_for == ME_QTH ? 8 : medit_for == ME_KNAME ? MK_NAME : 9);
    text(2, 14, C_OK, sms_mode_name(&medit));
    rtext(158, 14, C_DIM, n);
    sms_view(&medit, v, sizeof(v));
    draw_lines(v, 1, 7, C_TXT, true);
    footer("ENT ok P1 del # mode ESC", NULL);
}

/*
 * The audio band of USB and LSB, set on their RX screen: * picks the low
 * edge, the high one, then tuning again, which keeps them in settings.yaml.
 * </> move the picked edge, heard at once, ESC puts the old ones back.
 */
static int ssbf_lo0, ssbf_hi0;
static float ssbf_w0;
static int ssbf_nr0;

static void ssbf_save(void)
{
    char a[8], b[8];
    const int nrs = nr_save();

    if (nrs)
        say(nrs > 0 ? "saved" : "save failed");

    if (cfg.ssb_w != ssbf_w0) {
        char pw[24];
        snprintf(pw, sizeof(pw), "%g", (double)cfg.ssb_w);
        bool ok = yaml_set_sub("ssb", "tx_power", pw, "#TX power level: 0.1 0.2 0.5 1 2 (2: 2.5 W PEP)") == 0;
        if (cfg.ssb_lo == ssbf_lo0 && cfg.ssb_hi == ssbf_hi0) {
            say(ok ? "power saved" : "save failed");
            return;
        }
    }
    if (cfg.ssb_lo == ssbf_lo0 && cfg.ssb_hi == ssbf_hi0)
        return;
    snprintf(a, sizeof(a), "%d", cfg.ssb_lo);
    snprintf(b, sizeof(b), "%d", cfg.ssb_hi);
    bool ok = yaml_set_sub("ssb", "high_cut", b, "#upper edge, Hz, up to 3500") == 0;
    ok &= yaml_set_sub("ssb", "low_cut", a, "#USB/LSB audio filter, lower edge, Hz") == 0;
    say(ok ? "filter saved" : "save failed");
}

/* true when it took the key */
static bool keys_ssbf(enum key k)
{
    if (k == K_STAR) {
        if (ssbf_sel < 0) {
            ssbf_lo0 = cfg.ssb_lo;
            ssbf_hi0 = cfg.ssb_hi;
            ssbf_w0 = cfg.ssb_w;
            ssbf_nr0 = cfg.nr[nr_group(st.mode)];
            if (st.mode == M_RADE) /* it has no filter */
                ssbf_sel = 1;
            if (st.mode == M_AM) /* nor a transmitter */
                ssbf_sel = 2;
        }
        if (++ssbf_sel > 3) {
            ssbf_sel = -1;
            ssbf_save();
        }
        return true;
    }
    if (ssbf_sel < 0)
        return false;
    if (k == K_ESC) {
        cfg.ssb_lo = ssbf_lo0;
        cfg.ssb_hi = ssbf_hi0;
        if (cfg.nr[nr_group(st.mode)] != ssbf_nr0) {
            cfg.nr[nr_group(st.mode)] = ssbf_nr0;
            if (tt.pid > 0)
                tetra_cmd("nr %d\n", ssbf_nr0);
        }
        if (is_ssb(st.mode))
            rx_filter(cfg.ssb_lo, cfg.ssb_hi);
        if (cfg.ssb_w != ssbf_w0) {
            cfg.ssb_w = ssbf_w0;
            if (tt.pid > 0)
                tetra_cmd("power %g\n", (double)cfg.ssb_w);
        }
        ssbf_sel = -1;
        return true;
    }
    if (k != K_LEFT && k != K_RIGHT)
        return false;
    if (ssbf_sel == 2) {
        txp_step(st.mode, k == K_RIGHT ? 1 : -1);
        return true;
    }
    if (ssbf_sel == 3) {
        nr_step(st.mode, k == K_RIGHT ? 1 : -1);
        return true;
    }
    int *e = ssbf_sel ? &cfg.ssb_hi : &cfg.ssb_lo;
    int v = *e + (k == K_RIGHT ? SSB_STEP : -SSB_STEP);
    if (ssbf_sel ? v > SSB_HI_MAX || v < cfg.ssb_lo + SSB_GAP : v < SSB_LO_MIN || v > cfg.ssb_hi - SSB_GAP)
        return true;
    *e = v;
    rx_filter(cfg.ssb_lo, cfg.ssb_hi);
    return true;
}

/*
 * FM SET: the fm block of settings.yaml. Each change goes to linht-analog at
 * once (the shift, the TX tone, the mic gain and the pre-emphasis from the
 * next transmission on), ESC saves them.
 */
static const float fm_ctcss[] = {
    67.0f, 69.3f, 71.9f, 74.4f, 77.0f, 79.7f, 82.5f, 85.4f, 88.5f, 91.5f, 94.8f, 97.4f,
    100.0f, 103.5f, 107.2f, 110.9f, 114.8f, 118.8f, 123.0f, 127.3f, 131.8f, 136.5f,
    141.3f, 146.2f, 151.4f, 156.7f, 159.8f, 162.2f, 165.5f, 167.9f, 171.3f, 173.8f,
    177.3f, 179.9f, 183.5f, 186.2f, 189.9f, 192.8f, 196.6f, 199.5f, 203.5f, 206.5f,
    210.7f, 218.1f, 225.7f, 229.1f, 233.6f, 241.8f, 250.3f, 254.1f,
};
static const short fm_dcs[] = { /* octal */
    023, 025, 026, 031, 032, 036, 043, 047, 051, 053, 054, 065, 071, 072, 073, 074, 114,
    115, 116, 122, 125, 131, 132, 134, 143, 145, 152, 155, 156, 162, 165, 172, 174, 205,
    212, 223, 225, 226, 243, 244, 245, 246, 251, 252, 255, 261, 263, 265, 266, 271, 274,
    306, 311, 315, 325, 331, 332, 343, 346, 351, 356, 364, 365, 371, 411, 412, 413, 423,
    431, 432, 445, 446, 452, 454, 455, 462, 464, 465, 466, 503, 506, 516, 523, 526, 532,
    546, 565, 606, 612, 624, 627, 631, 632, 654, 662, 664, 703, 712, 723, 731, 732, 734,
    743, 754,
};
#define FM_NCTCSS (int)(sizeof(fm_ctcss) / sizeof(fm_ctcss[0]))
#define FM_NDCS (int)(sizeof(fm_dcs) / sizeof(fm_dcs[0]))
#define FM_NTONES (1 + FM_NCTCSS + 2 * FM_NDCS) /* off, CTCSS, DCS N, DCS I */
static const int fm_shifts[] = { -9400000, -7600000, -5000000, -1600000, -600000, 0,
                                 600000, 1600000, 5000000, 7600000, 9400000 };
#define FM_NSHIFTS (int)(sizeof(fm_shifts) / sizeof(fm_shifts[0]))
enum { FS_BW, FS_SQ, FS_SHIFT, FS_RXT, FS_TXT, FS_TXP, FS_PRE, FS_DE, FS_MIC, FS_NR, FS_N };
static int fs_sel;

static void fm_tone_name(int i, char *s, size_t n)
{
    if (i <= 0)
        snprintf(s, n, "off");
    else if (i <= FM_NCTCSS)
        snprintf(s, n, "%.1f", fm_ctcss[i - 1]);
    else
        snprintf(s, n, "D%03o%c", (unsigned)fm_dcs[(i - 1 - FM_NCTCSS) % FM_NDCS],
                 i - 1 - FM_NCTCSS < FM_NDCS ? 'N' : 'I');
}

static int fm_tone_index(const char *name)
{
    char s[8];

    for (int i = 0; i < FM_NTONES; i++) {
        fm_tone_name(i, s, sizeof(s));
        if (!strcasecmp(s, name))
            return i;
    }
    return 0;
}

/* DAPNET SET: the own RICs and the rubrics whose pages are kept, lists of
 * numbers, * a comma, P1 deletes. ENT saves (settings.dapnet), ESC leaves */
static struct {
    char v[2][64];
    int sel;
} dset;

static void dset_open(void)
{
    snprintf(dset.v[0], sizeof(dset.v[0]), "%s", cfg.dap_rics);
    snprintf(dset.v[1], sizeof(dset.v[1]), "%s", cfg.dap_rubs);
    dset.sel = 0;
    scr = S_DSET;
}

static void draw_dset(void)
{
    static const char *const name[2] = { "Own RICs", "Rubrics" };
    static const char *const about[2] = { "pages to you", "news 1-95" };

    header("DAPNET SET");
    for (int i = 0; i < 2; i++) {
        kv(2 * i, i == dset.sel, name[i], C_DIM, "%s", about[i]);
        char b[40];
        snprintf(b, sizeof(b), "%s%s", dset.v[i], i == dset.sel ? "_" : "");
        text(2, 14 + 12 * (2 * i + 1), dset.v[i][0] || i == dset.sel ? C_VAL : C_DIM, dset.v[i][0] || i == dset.sel ? b : "none");
    }
    text(2, 14 + 12 * 5, C_DIM, "* comma, P1 delete");
    text(2, 14 + 12 * 6, C_DIM, "others are only counted");
    footer("ENT save  ESC cancel", NULL);
}

static void keys_dset(enum key k)
{
    char *v = dset.v[dset.sel];
    size_t n = strlen(v);

    if (k == K_UP || k == K_DOWN) {
        dset.sel ^= 1;
    } else if (k >= K_0 && k <= K_9 && n < 60) {
        v[n] = (char)('0' + (k - K_0));
        v[n + 1] = '\0';
    } else if (k == K_STAR && n && v[n - 1] != ',' && n < 60) {
        v[n] = ',';
        v[n + 1] = '\0';
    } else if (k == K_LEFT && n) {
        v[n - 1] = '\0';
    } else if (k == K_ESC) {
        scr = S_RX;
    } else if (k == K_ENT) {
        for (int i = 0; i < 2; i++) { /* no comma at the end */
            size_t m = strlen(dset.v[i]);
            if (m && dset.v[i][m - 1] == ',')
                dset.v[i][m - 1] = '\0';
        }
        char a[72], b[72];
        snprintf(a, sizeof(a), "\"%s\"", dset.v[0]);
        snprintf(b, sizeof(b), "\"%s\"", dset.v[1]);
        bool ok = yaml_set_sub("dapnet", "rics", a, "#own pager addresses, comma separated") == 0 &&
                  yaml_set_sub("dapnet", "rubrics", b, "#news rubrics kept in MSG, 1-95") == 0;
        if (ok) {
            snprintf(cfg.dap_rics, sizeof(cfg.dap_rics), "%s", dset.v[0]);
            snprintf(cfg.dap_rubs, sizeof(cfg.dap_rubs), "%s", dset.v[1]);
        }
        say(ok ? "saved" : "save failed");
        scr = S_RX;
    }
}

static void fset_open(void)
{
    fs_sel = 0;
    scr = S_FSET;
}

static void fset_send(void)
{
    tetra_cmd("bw %s\nsq %d\nshift %d\nrxtone %s\ntxtone %s\npre %d\nde %d\nmic %d\n",
              cfg.fm_wide ? "25" : "12.5", cfg.fm_sq, cfg.fm_shift, cfg.fm_rxtone, cfg.fm_txtone,
              cfg.fm_pre, cfg.fm_de, cfg.fm_mic);
}

static void fset_save(void)
{
    char v[16];
    bool ok;

    snprintf(v, sizeof(v), "%d", cfg.fm_mic);
    ok = yaml_set_sub("fm", "mic_gain", v, "#microphone gain, dB, 0..24") == 0;
    snprintf(v, sizeof(v), "%g", (double)cfg.fm_w);
    ok &= yaml_set_sub("fm", "tx_power", v, "#TX power level, W: 0.1 0.2 0.5 1 2 5 (5: about 4.5)") == 0;
    ok &= yaml_set_sub("fm", "de_emphasis", cfg.fm_de ? "true" : "false",
                       "#750 us on receive") == 0;
    ok &= yaml_set_sub("fm", "pre_emphasis", cfg.fm_pre ? "true" : "false",
                       "#750 us on transmit") == 0;
    snprintf(v, sizeof(v), "\"%s\"", cfg.fm_txtone);
    ok &= yaml_set_sub("fm", "tx_tone", v, "#off, CTCSS Hz (88.5), DCS (D023N, D023I)") == 0;
    snprintf(v, sizeof(v), "\"%s\"", cfg.fm_rxtone);
    ok &= yaml_set_sub("fm", "rx_tone", v, "#off, CTCSS Hz (88.5), DCS (D023N, D023I)") == 0;
    snprintf(v, sizeof(v), "%d", cfg.fm_shift);
    ok &= yaml_set_sub("fm", "shift", v, "#Hz, TX = RX + shift") == 0;
    snprintf(v, sizeof(v), "%d", cfg.fm_sq);
    ok &= yaml_set_sub("fm", "squelch", v, "#0 open, 1..9 tighter") == 0;
    ok &= yaml_set_sub("fm", "bw", cfg.fm_wide ? "25.0" : "12.5", "#channel, kHz: 12.5 or 25") == 0;
    ok &= nr_save() >= 0;
    say(ok ? "saved" : "saving failed");
}

/* FM SET's rows, scrolled as in Setup: 9 rows, 8 lines */
static void fs_row(int i, const char *label, const char *fmt, ...)
{
    int first = fs_sel > 7 ? fs_sel - 7 : 0;
    char b[40];
    va_list ap;

    if (i < first || i > first + 7)
        return;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    kv(i - first, fs_sel == i, label, C_VAL, "%s", b);
}

static void draw_fset(void)
{
    char a[16], b[16], w[24];

    header("FM SET");
    fs_row(FS_BW, "Width", "\u25c0 %s kHz \u25b6", cfg.fm_wide ? "25" : "12.5");
    if (cfg.fm_sq)
        fs_row(FS_SQ, "Squelch", "\u25c0 %d \u25b6", cfg.fm_sq);
    else
        fs_row(FS_SQ, "Squelch", "\u25c0 open \u25b6");
    if (cfg.fm_shift)
        fs_row(FS_SHIFT, "Shift", "\u25c0 %+.1f MHz \u25b6", cfg.fm_shift / 1e6);
    else
        fs_row(FS_SHIFT, "Shift", "\u25c0 off \u25b6");
    snprintf(a, sizeof(a), "%s", cfg.fm_rxtone);
    snprintf(b, sizeof(b), "%s", cfg.fm_txtone);
    txp_label(M_FM, w, sizeof(w));
    fs_row(FS_RXT, "RX tone", "\u25c0 %s \u25b6", a);
    fs_row(FS_TXT, "TX tone", "\u25c0 %s \u25b6", b);
    fs_row(FS_TXP, "TX power", "\u25c0 %s \u25b6", w);
    fs_row(FS_PRE, "Pre-emphasis", "\u25c0 %s \u25b6", cfg.fm_pre ? "on" : "off");
    fs_row(FS_DE, "De-emphasis", "\u25c0 %s \u25b6", cfg.fm_de ? "on" : "off");
    fs_row(FS_MIC, "Mic gain", "\u25c0 %d dB \u25b6", cfg.fm_mic);
    fs_row(FS_NR, "Noise red.", "\u25c0 %s \u25b6", nr_name(M_FM));
    footer(AR_UD " move " AR_LR " change ESC save", NULL);
}

static void keys_fset(enum key k)
{
    int d = k == K_RIGHT ? 1 : k == K_LEFT ? -1 : 0;

    if (k == K_UP || k == K_DOWN) {
        fs_sel = (fs_sel + (k == K_UP ? FS_N - 1 : 1)) % FS_N;
        return;
    }
    if (k == K_ESC) {
        fset_save();
        scr = S_RX;
        return;
    }
    if (!d)
        return;
    switch (fs_sel) {
    case FS_BW: cfg.fm_wide = !cfg.fm_wide; break;
    case FS_TXP: txp_step(M_FM, d); return; /* sent by itself */
    case FS_NR: nr_step(M_FM, d); return;
    case FS_SQ: cfg.fm_sq = cfg.fm_sq + d < 0 ? 0 : cfg.fm_sq + d > 9 ? 9 : cfg.fm_sq + d; break;
    case FS_SHIFT: {
        int i = 5;
        for (int j = 0; j < FM_NSHIFTS; j++)
            if (fm_shifts[j] == cfg.fm_shift)
                i = j;
        i = i + d < 0 ? 0 : i + d >= FM_NSHIFTS ? FM_NSHIFTS - 1 : i + d;
        cfg.fm_shift = fm_shifts[i];
        break;
    }
    case FS_RXT:
    case FS_TXT: {
        char *t = fs_sel == FS_RXT ? cfg.fm_rxtone : cfg.fm_txtone;
        int i = (fm_tone_index(t) + d + FM_NTONES) % FM_NTONES;
        fm_tone_name(i, t, sizeof(cfg.fm_rxtone));
        break;
    }
    case FS_PRE: cfg.fm_pre = !cfg.fm_pre; break;
    case FS_DE: cfg.fm_de = !cfg.fm_de; break;
    case FS_MIC: cfg.fm_mic = cfg.fm_mic + d < 0 ? 0 : cfg.fm_mic + d > 24 ? 24 : cfg.fm_mic + d; break;
    }
    fset_send();
}

static void keys_rx(enum key k)
{
    size_t n = strlen(entry);

    /* SSB: * walks the filter edges, ESC undoes while one is picked */
    if (!n && (is_linear(st.mode) || st.mode == M_AM) && keys_ssbf(k))
        return;
    if (is_child(st.mode)) {
        if (k == K_PTT || k == K_PTT_UP)
            burst.ptt = k == K_PTT;
        if (k == K_HASH && !n && st.mode == M_FM && tt.pid > 0) {
            burst_start();
            return;
        }
        if (k == K_PTT || k == K_PTT_UP) {
            if (st.mode == M_AM || st.mode == M_DAPNET || st.mode == M_RS41 || st.mode == M_FT8 || st.mode == M_APRS || st.mode == M_DMR || is_dv(st.mode) || mem_rx_only()) {
                if (k == K_PTT)
                    say("receive only");
                return;
            }
            entry[0] = '\0';
            tetra_cmd("ptt %d\n", k == K_PTT);
            return;
        }
        if (k == K_ENT && !n) {
            if (tt.pid > 0 && !tt.tx && tt.info_msg && tt.info[3][0] && mv_open(tt.info_msg)) {
                msg_back = S_RX; /* the message just received, ESC back here */
                tt.info_msg = 0; /* read: the hint goes */
                tt.info[3][0] = '\0';
                scr = S_MSG;
            } else if (tt.pid <= 0)
                tetra_start(st.mode);
            else if (st.mode == M_M17 && tt.heard[0] && !tt.tx)
                scr = S_LSD;
            return;
        }
        if (k == K_ESC && !n) {
            tetra_stop();
            mem_leave(false); /* the RADIO list: next time the VFO */
            scr = S_MODES;
            return;
        }
        if (k == K_HASH && !n && tt.pid > 0 && !is_analog(st.mode) && st.mode != M_RS41 && st.mode != M_FT8) {
            reply_to[0] = '\0'; /* a new text, not a reply */
            scr = S_TWRITE;
            return;
        }
        if (k == K_STAR && !n && !tt.tx && st.mode == M_FM) {
            fset_open();
            return;
        }
        if (k == K_STAR && !n && st.mode == M_DAPNET) {
            dset_open();
            return;
        }
        if (k == K_STAR && !n && st.mode == M_FT8) { /* FT8, FT4, WSPR, each on its own frequency */
            f8.freq[f8.sub] = st.freq[M_FT8];
            f8.sub = (f8.sub + 1) % 3;
            st.freq[M_FT8] = f8.freq[f8.sub];
            f8.n = 0; /* the decodes of the last submode go */
            tetra_cmd("mode %s\nfreq %ld\n", f8_arg[f8.sub], st.freq[M_FT8]);
            save_state();
            return;
        }
        if (k == K_STAR && !n && !tt.tx && !is_analog(st.mode) && st.mode != M_RS41 && st.mode != M_FT8) {
            if (st.mode == M_M17)
                mset_open();
            else
                tset_open();
            return;
        }
    }

    /* MEM: up and down the channels, left and right their list, digits and
     * ENT a channel by its number */
    if (mem.on) {
        if (n && k == K_ENT) {
            int c = atoi(entry);
            entry[0] = '\0';
            if (c >= 1 && c <= mem.n)
                mem_use(c - 1);
            else
                say("no such channel");
            return;
        }
        if (n && k >= K_0 && k <= K_9 && n < 4) {
            entry[n] = (char)('0' + (k - K_0));
            entry[n + 1] = '\0';
            return;
        }
        if (n && k == K_ESC) {
            entry[0] = '\0';
            return;
        }
        if (n && k == K_LEFT) {
            entry[n - 1] = '\0';
            return;
        }
        if (!n && (k == K_UP || k == K_DOWN)) {
            mem_use(mem.idx + (k == K_UP ? 1 : -1));
            return;
        }
        if (!n && (k == K_LEFT || k == K_RIGHT)) {
            chl_sel = mem.idx;
            scr = S_CHLIST;
            return;
        }
        if (!n && k >= K_0 && k <= K_9) {
            entry[0] = (char)('0' + (k - K_0));
            entry[1] = '\0';
            return;
        }
        if (n)
            return;
    }
    if (n) {
        if (k >= K_0 && k <= K_9 && n < 10) {
            entry[n] = (char)('0' + (k - K_0));
            entry[n + 1] = '\0';
        } else if (k == K_STAR && !strchr(entry, '.') && n < 10) {
            entry[n] = '.';
            entry[n + 1] = '\0';
        } else if (k == K_ESC) {
            entry[0] = '\0';
        } else if (k == K_LEFT) {
            entry[n - 1] = '\0';
        } else if (k == K_ENT) {
            double mhz = atof(entry);
            if (!strchr(entry, '.') && mhz >= 1000)  /* typed in kHz */
                mhz /= 1000.0;
            set_freq(llround(mhz * 1e6));
            entry[0] = '\0';
        }
        return;
    }
    switch (k) {
    case K_UP: set_freq(st.freq[st.mode] + steps[step_idx]); break;
    case K_DOWN: set_freq(st.freq[st.mode] - steps[step_idx]); break;
    case K_LEFT: if (step_idx > 0) step_idx--; break;
    case K_RIGHT: if (step_idx < STEPS_N - 1) step_idx++; break;
    case K_ENT:
        if (rx_pid <= 0)
            rx_spawn(st.mode);
        break;
    case K_ESC:
        rx_stop();
        scr = S_MODES;
        break;
    default:
        if (k >= K_0 && k <= K_9) {
            entry[0] = (char)('0' + (k - K_0));
            entry[1] = '\0';
        }
        break;
    }
}

/* POWER: live values of linht-chargerd, the run mode, the CPU */
static void draw_power(void)
{
    header("POWER");
    if (!chg.ok) {
        kv(0, false, "Charger", C_BAD, "no chargerd");
    } else {
        if (isnan(chg.soc))
            kv(0, false, "Battery", C_VAL, "%.2f V   --", chg.bv);
        else
            kv(0, false, "Battery", C_VAL, "%.2f V %4.0f%%", chg.bv, chg.soc);
        kv(1, false, "Bat current", C_VAL, "%+.2f A", chg.bi);
        if (chg.usb)
            kv(2, false, "USB in", C_VAL, "%.2f V %.2f A", chg.uv, chg.ui);
        else
            kv(2, false, "USB in", C_DIM, "--");
        kv(3, false, "Power", C_VAL, "%.2f W", chg.usb ? chg.up : fabs(chg.bp));
        Color sc = !strcmp(chg.state, "fault") ? C_BAD : chg.usb ? C_OK : C_VAL;
        kv(4, false, "Charger", sc, "%s", chg.state);
        if (!chg.usb && chg.runtime > 0)
            kv(5, false, "Runtime", C_VAL, "%ld h %02ld m", (long)chg.runtime / 3600,
               ((long)chg.runtime % 3600) / 60);
        else if (chg.usb && chg.ttf > 0)
            kv(5, false, "To full", C_VAL, "%ld h %02ld m", (long)chg.ttf / 3600,
               ((long)chg.ttf % 3600) / 60);
        else
            kv(5, false, "Runtime", C_DIM, "--");
    }
    kv(6, false, "Run mode", C_VAL, "%s", lpm_short()); /* set by the menu (lpm_update) */
    if (isnan(sysd.cpu_temp))
        kv(7, false, "CPU temp", C_DIM, "--");
    else
        kv(7, false, "CPU temp", sysd.cpu_temp > 85 ? C_BAD : C_VAL, "%.0f \u00b0C", sysd.cpu_temp);
    footer("ESC back", NULL);
}

static void keys_power(enum key k)
{
    if (k == K_ESC)
        scr = S_MAIN;
}

/* the busy share of all cores since the last call, from /proc/stat, -1 at
 * the first call (the SYSTEM screen is drawn once a second) */
static int cpu_use(void)
{
    static unsigned long long pt, pi;
    unsigned long long v[8] = { 0 }, t = 0;
    FILE *f = fopen("/proc/stat", "r");
    int r = -1;

    if (!f)
        return -1;
    if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3],
               &v[4], &v[5], &v[6], &v[7]) == 8) {
        for (int i = 0; i < 8; i++)
            t += v[i];
        unsigned long long idle = v[3] + v[4]; /* idle and iowait */
        if (pt && t > pt)
            r = (int)(100 * ((t - pt) - (idle - pi)) / (t - pt));
        pt = t;
        pi = idle;
    }
    fclose(f);
    return r;
}

/* SYSTEM: version, uptime, memory, storage, USB network */
/* SYSTEM: ENT shows the password that linht-web asks for over FART or a
 * Wi-Fi (over USB it asks for none). Whoever holds the radio may know it. */
#define WEB_PASSWORD_FILE "/var/lib/linht/web-password"
static bool sys_pass;
static char sys_pass_text[27];

static void keys_system(enum key k)
{
    if (k == K_ESC) {
        sys_pass = false;
        scr = S_MAIN;
    } else if (k == K_ENT) {
        sys_pass = !sys_pass;
        sys_pass_text[0] = 0;
        char *t = sys_pass ? read_file(WEB_PASSWORD_FILE) : NULL;
        if (t) {
            snprintf(sys_pass_text, sizeof(sys_pass_text), "%s", t);
            sys_pass_text[strcspn(sys_pass_text, "\r\n")] = 0;
            free(t);
        }
    }
}

static void draw_system(void)
{
    char ip[20] = "--";
    struct sysinfo si;
    struct statvfs fs;
    struct utsname u;

    header("SYSTEM");
    kv(0, false, "Version", C_VAL, "%s", image_version());
    if (uname(&u) == 0)
        kv(1, false, "Kernel", C_VAL, "%.14s", u.release);
    if (sysinfo(&si) == 0) {
        kv(2, false, "Uptime", C_VAL, "%ld h %02ld m", si.uptime / 3600, (si.uptime % 3600) / 60);
        int cpu = cpu_use();
        if (cpu >= 0)
            kv(3, false, "CPU", C_VAL, "%d %%", cpu);
        else
            kv(3, false, "CPU", C_DIM, "--");
        kv(4, false, "Memory free", C_VAL, "%lu MB",
           (unsigned long)((si.freeram + si.bufferram) * (uint64_t)si.mem_unit >> 20));
    }
    /* the data partition (/home: files, uploads, updates), as linht-web
     * shows it; "/" is the 4 GiB system slot, rewritten by each update */
    if (statvfs("/home", &fs) == 0 || statvfs("/", &fs) == 0)
        kv(5, false, "Storage free", C_VAL, "%.1f GB", fs.f_bavail * (double)fs.f_frsize / 1e9);
    struct ifaddrs *ifa, *i;
    if (getifaddrs(&ifa) == 0) {
        for (i = ifa; i; i = i->ifa_next)
            if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && !strcmp(i->ifa_name, "usb0"))
                inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, ip, sizeof(ip));
        freeifaddrs(ifa);
    }
    if (sys_pass) {
        /* the password of linht-web over other networks than USB, long
         * ones get the whole next row */
        kv(6, false, "Web password", C_VAL, "%s", "");
        kv(7, false, "", sys_pass_text[0] ? C_VAL : C_DIM, "%s", sys_pass_text[0] ? sys_pass_text : "not made yet");
    } else {
        kv(6, false, "USB net", strcmp(ip, "--") ? C_VAL : C_DIM, "%s", ip);
        kv(7, false, "Run mode", C_VAL, "%s", lpm_short());
    }
    footer("ESC back", sys_pass ? "ENT hide" : "ENT password");
}

/* ---- main ------------------------------------------------------------ */

static void on_signal(int s)
{
    (void)s;
    quit = 1;
}

/* SIGUSR1: the next frame to SHOT_FILE, for docs and remote debugging
 * (kill -USR1 $(pidof linht-menu)) */
#define SHOT_FILE "/tmp/linht-menu.png"
static volatile sig_atomic_t shot;
static bool shot_keep; /* a picture for PICS, asked for with the keys */

static void on_shot(int s)
{
    (void)s;
    shot = 1;
}

static void backlight(bool on)
{
    lcd_backlight(on);
}

/* At boot the menu starts next to psplash. raylib only takes a DRM connector
 * that has an encoder, and that comes with the display's first enable, which
 * psplash does: wait for it, 3 s at most. */
static void wait_display(void)
{
    for (int i = 0; i < 300; i++) {
        glob_t g;
        bool on = false;

        if (glob("/sys/class/drm/card*-*/enabled", 0, NULL, &g) == 0) {
            for (size_t k = 0; k < g.gl_pathc && !on; k++) {
                char v[16] = "";
                FILE *f = fopen(g.gl_pathv[k], "r");
                if (f) {
                    on = fgets(v, sizeof(v), f) && !strncmp(v, "enabled", 7);
                    fclose(f);
                }
            }
            globfree(&g);
        }
        if (on)
            return;
        usleep(10000);
    }
}

int main(void)
{
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGCHLD, SIG_DFL);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGUSR1, on_shot);
    mkdir(RUN_DIR, 0755);

    /* a crash while TETRA, FM or SSB ran leaves the proxy stopped */
    system("systemctl --no-block start linht-zmq-proxy.service");
    load_settings();
    mset_load(); /* M17 SET, Encryption: for the TX bar */
    if ((cfg.rtc_xt > 0 && !rtc_set_xt(cfg.rtc_xt)) || (!isnan(cfg.cpu_ppm) && !clock_set_rate(cfg.cpu_ppm)))
        fprintf(stderr, "linht-menu: the clock's correction cannot be set\n");
    mkdir(RING_DIR, 0755); /* for the file manager of linht-web */
    load_state();
    log_init(&lgr, NULL);

    key_open(); /* a key pressed while the menu appears counts */
    SetTraceLogLevel(LOG_WARNING);
    wait_display();
    InitWindow(W, H, "linht-menu");
    if (!IsWindowReady()) {
        /* no display (yet): a failure, so that systemd starts it again
         * (Restart=on-failure), not a dark radio */
        fprintf(stderr, "linht-menu: no display\n");
        return 1;
    }
    SetTargetFPS(10);
    font = make_bitmap_font();
    sms_init_as(&tsms, SDS_TEXT_MAX, false, "");
    /* the backlight comes on after the first frame (below), so the change
     * from another program shows black, not the white of the idle panel */
    bool first_frame = true;
    double wd_last = 0, last_blink = 0;

    double next_refresh = 0; /* right after the first frame */
    double last_key = now_s();
    bool lock_short = false; /* the light of a key the lock took: 2 s only */
    menu_start = now_s();
    bool lit = true;
    if (access(LOCK_FILE, F_OK) == 0) { /* locked before the menu started again */
        keylock = true;
    }

    while (!quit && !WindowShouldClose()) {
        enum key k;
        key_lock(keylock && !in_extra()); /* the held keys of the games */
        lpm_update();
        while ((k = key_read()) != K_NONE) {
            if (k == K_HASH_UP) { /* only the tone of FM wants it */
                burst_end();
                continue;
            }
            last_key = now_s();
            lock_short = false;
            need_draw = true;
            if (k != K_PTT_UP && k != K_SIDE_UP)
                ring_stop();
            if (k == K_STAR_LONG && in_extra())
                k = K_STAR; /* no lock in Extra: a long * is a * */
            if (k == K_STAR_LONG) { /* the question: ENT locks or unlocks */
                lock_ask = now_s();
                if (!lit) {
                    backlight(true);
                    lit = true;
                }
                continue;
            }
            if (lock_ask > 0 && k != K_PTT_UP && k != K_SIDE_UP) {
                const bool asked = now_s() - lock_ask <= LOCK_ASK_S;
                lock_ask = 0;
                if (asked && k == K_ENT) {
                    lock_set(!keylock);
                    continue;
                }
                if (asked)
                    continue; /* no: the key only closes the question */
            }
            if (keylock && !in_extra() && k != K_PTT_UP && k != K_SIDE && k != K_SIDE_UP) {
                if (!lit) {
                    backlight(true);
                    lit = true;
                }
                say("Locked: hold *, ENT");
                lock_short = true; /* dark again after 2 s, not after the timeout of Setup */
                continue;
            }
            if (!lit && k != K_PTT_UP && k != K_PTT && k != K_SIDE && k != K_SIDE_UP) {
                /* the first key only wakes the display */
                backlight(true);
                lit = true;
                continue;
            }
            if (!lit && (k == K_PTT || k == K_SIDE)) {
                backlight(true);
                lit = true;
            }
            if (k == K_SHOT) {
                shot_keep = true;
                need_draw = true;
                continue;
            }
            if (scr == S_DEMO) { /* any key press ends it */
                if (k != K_PTT_UP && k != K_SIDE_UP) {
                    demo_stop();
                    scr = S_MAIN;
                }
                continue;
            }
            if (scr == S_MAIN) { /* the hidden demo, see demo.h */
                const int d = demo_konami(k);
                if (d == 2) {
                    demo_start();
                    scr = S_DEMO;
                }
                if (d)
                    continue;
            }
            /* ENT in a receive screen: short as always, held MEM_HOLD_S
             * switches VFO and MEM (below, when it is let go or long enough) */
            if (scr == S_RX && k == K_ENT && !entry[0]) {
                ent_since = now_s();
                continue;
            }
            switch (scr) {
            case S_DEMO: break;
            case S_MAIN: keys_main(k); break;
            case S_MODES: keys_modes(k); break;
            case S_RX: keys_rx(k); break;
            case S_POWER: keys_power(k); break;
            case S_SYSTEM: keys_system(k); break;
            case S_REMOTE: keys_remote(k); break;
            case S_FART: break; /* the menu ends */
            case S_LSD: keys_lsd(k); break;
            case S_EXTRA: keys_extra(k); break;
            case S_SIG: keys_sig(k); break;
            case S_TONE: keys_tone(k); break;
            case S_PICS: keys_pics(k); break;
            case S_DSET: keys_dset(k); break;
            case S_XRUN:
                if (!extra_key(k)) {
                    extra_stop();
                    scr = S_EXTRA;
                }
                break;
            case S_TWRITE: keys_twrite(k); break;
            case S_TSEND: keys_tsend(k); break;
            case S_TSET: keys_tset(k); break;
            case S_TKEYS: keys_tkeys(k); break;
            case S_TKEY: keys_tkey(k); break;
            case S_TCWARN: keys_tcwarn(k); break;
            case S_MKEYS: keys_mkeys(k); break;
            case S_MKEY: keys_mkey(k); break;
            case S_LOG: keys_log(k); break;
            case S_LOGV: keys_logv(k); break;
            case S_LDEL: keys_ldel(k); break;
            case S_CHLIST: keys_chlist(k); break;
            case S_MEMNONE: keys_memnone(k); break;
            case S_MSET: keys_mset(k); break;
            case S_SATS: keys_sats(k); break;
            case S_CAL: keys_cal(k); break;
            case S_MSGS: keys_msgs(k); break;
            case S_MSG: keys_msg(k); break;
            case S_MDEL: keys_mdel(k); break;
            case S_MVIA: keys_mvia(k); break;
            case S_FSET: keys_fset(k); break;
            case S_SAT: keys_sat(k); break;
            case S_MEDIT: keys_medit(k); break;
            case S_SETUP: keys_setup(k); break;
            case S_SPEC: keys_spec(k); break;
            case S_GNSS:
                if (k == K_ESC) {
                    gns.detail = false;
                    scr = S_MAIN;
                }
                break;
            }
        }
        if (ent_since > 0) {
            if (scr != S_RX) {
                ent_since = 0;
            } else if (!key_held(K_ENT)) { /* let go: a short press */
                ent_since = 0;
                keys_rx(K_ENT);
                need_draw = true;
            } else if (now_s() - ent_since >= MEM_HOLD_S) {
                ent_since = 0;
                if (mem.on)
                    mem_leave(true);
                else
                    mem_enter();
                need_draw = true;
            }
        }
        if (cfg.rx_light && rx_active()) { /* the light as after a key */
            last_key = now_s();
            lock_short = false;
            if (!lit) {
                backlight(true);
                lit = true;
                need_draw = true;
            }
        }
        if (msg_wake) {
            msg_wake = false;
            last_key = now_s();
            lock_short = false;
            need_draw = true;
            if (!lit) {
                backlight(true);
                lit = true;
            }
        }
        if ((scr == S_XRUN && extra_awake()) || sig.on)
            last_key = now_s();
        const double light_s = lock_short ? 2.0 : cfg.disp_timeout;
        if (lit && scr != S_DEMO && light_s > 0 && now_s() - last_key > light_s) {
            backlight(false);
            lit = false;
        }
        if (state_dirty_at && now_s() - state_dirty_at > 2)
            state_flush();
        /* not before the first frame: at boot D-Bus is just starting, and the
         * first question waits for it */
        if (now_s() - menu_start < 10 && early_level())
            need_draw = true;
        if (!first_frame && now_s() >= next_refresh) {
            bool was = chg.ok && !isnan(chg.soc) && gns.ok;

            refresh_live();
            /* at boot the charger and GNSS services come after the menu, the
             * first charge level after the service: ask more often for the
             * first 10 s, and show them at once */
            bool all = chg.ok && !isnan(chg.soc) && gns.ok;
            if (!was && (chg.ok || gns.ok))
                need_draw = true;
            next_refresh = now_s() + (!all && now_s() - menu_start < 10 ? 0.2 : 1.0);
            if (scr == S_XRUN)
                extra_power(sysd.cpu_temp, used_power(), chg.ok ? chg.soc : NAN);
        }
        rx_poll();
        tetra_poll();
        sig_poll();
        ring_poll();
        clock_poll();
        if (scr == S_RX && lit)
            bars_knob();
        if (sig.on && (int)(now_s() * 2) != (int)(last_blink * 2)) { /* the warning blinks */
            last_blink = now_s();
            need_draw = true;
        }
        rx_led();
        sats_tick();
        if (scr == S_FART && now_s() - fart_since > 15) {
            say("it did not start");
            scr = S_MAIN;
        }
        if (scr == S_CAL)
            cal_tick();
        if (scr == S_SPEC && !spec_on && now_s() >= spec_try)
            spec_begin();
        if (rf_open && rx_agc_poll(&agc))
            spec_cal_at(cal_f); /* a new PGA gain, a new IQ correction */
        if (scr == S_TWRITE)
            sms_tick(&tsms, mono_ms());
        if (scr == S_MEDIT)
            sms_tick(&medit, mono_ms());
        /* the TETRA program ended: back from its message screens */
        if ((scr == S_TWRITE || scr == S_TSEND) && tt.pid <= 0)
            scr = S_RX;
        /* systemd stops the menu when this stays away (WatchdogSec) */
        if (now_s() - wd_last > 1) {
            wd_last = now_s();
            sd_notify(0, "WATCHDOG=1");
        }

        /* backlight off: nothing drawn, nothing sent to the panel (its SPI
         * traffic is heard by the receiver), the keys are still read */
        if (shot)
            need_draw = true; /* a screenshot wants a frame, lit or not */
        if (!lit && !first_frame && !shot) {
            usleep(100000); /* not WaitTime: raylib may busy-wait the end of it */
            continue;
        }
        /* lit: a frame only when something changed, else once a second (the
         * clock, the battery, a toast running out). The spectrum moves all
         * the time. Fewer frames: less CPU and less SPI to the panel. */
        static double last_draw;
        static time_t last_sec; /* the seconds in the main menu change in time */
        struct timespec wall;
        clock_gettime(CLOCK_REALTIME, &wall);
        if (scr == S_MAIN && wall.tv_sec != last_sec)
            need_draw = true;
        last_sec = wall.tv_sec;
        if (marquee_on && now_s() - last_draw >= 0.25) /* a line scrolls */
            need_draw = true;
        if (!first_frame && !need_draw && scr != S_SPEC && scr != S_DEMO && scr != S_XRUN && now_s() - last_draw < 1.0) {
            const long to_sec = (1000000000L - wall.tv_nsec) / 1000 + 500;
            usleep(scr == S_MAIN && to_sec < 100000 ? (useconds_t)to_sec : marquee_on ? 50000 : 100000); /* not WaitTime: raylib may busy-wait the end of it */
            continue;
        }
        need_draw = false;
        marquee_on = false;
        last_draw = now_s();
        /* what moves gets more frames than the menus do */
        static int fps = 10;
        const int want = scr == S_DEMO ? 30 : scr == S_SPEC ? 25 : scr == S_XRUN ? extra_fps() : 10;
        if (want != fps)
            SetTargetFPS(fps = want);
        BeginDrawing();
        ClearBackground(C_BG);
        switch (scr) {
        case S_MAIN: draw_main(); break;
        case S_MODES: draw_modes(); break;
        case S_RX: draw_rx(); break;
        case S_POWER: draw_power(); break;
        case S_SYSTEM: draw_system(); break;
        case S_REMOTE: draw_remote(); break;
        case S_FART: draw_fart(); break;
        case S_LSD: draw_lsd(); break;
        case S_TWRITE: draw_twrite(); break;
        case S_TSEND: draw_tsend(); break;
        case S_TSET: draw_tset(); break;
        case S_TKEYS: draw_tkeys(); break;
        case S_TKEY: draw_tkey(); break;
        case S_TCWARN: draw_tcwarn(); break;
        case S_MKEYS: draw_mkeys(); break;
        case S_MKEY: draw_mkey(); break;
        case S_LOG: draw_log(); break;
        case S_LOGV: draw_logv(); break;
        case S_LDEL: draw_ldel(); break;
        case S_CHLIST: draw_chlist(); break;
        case S_MEMNONE: draw_memnone(); break;
        case S_MSET: draw_mset(); break;
        case S_SATS: draw_sats(); break;
        case S_CAL: draw_cal(); break;
        case S_MSGS: draw_msgs(); break;
        case S_MSG: draw_msg(); break;
        case S_MDEL: draw_mdel(); break;
        case S_MVIA: draw_mvia(); break;
        case S_FSET: draw_fset(); break;
        case S_SAT: draw_sat(); break;
        case S_MEDIT: draw_medit(); break;
        case S_SETUP: draw_setup(); break;
        case S_SPEC: draw_spec(); break;
        case S_GNSS: draw_gnss(); break;
        case S_DEMO: demo_draw(); break;
        case S_EXTRA: draw_extra(); break;
        case S_SIG: draw_sig(); break;
        case S_TONE: draw_tone(); break;
        case S_PICS: draw_pics(); break;
        case S_DSET: draw_dset(); break;
        case S_XRUN: draw_xrun(); break;
        }
        /* the question of the keypad lock, over every screen */
        if (lock_ask > 0 && now_s() - lock_ask <= LOCK_ASK_S) {
            rect(8, 40, W - 16, 44, C_WARN);
            rect(9, 41, W - 18, 42, C_BAR);
            ctext(46, C_TXT, keylock ? "Unlock the keys?" : "Lock the keys?");
            ctext(64, C_DIM, "ENT yes, other: no");
        } else if (lock_ask > 0) {
            lock_ask = 0; /* no answer: closed */
        }
        if (shot || shot_keep) {
            rlDrawRenderBatchActive(); /* raylib draws its batch in EndDrawing */
            Image im = LoadImageFromScreen();
            if (shot)
                ExportImage(im, SHOT_FILE);
            if (shot_keep) {
                char name[64];
                time_t t = time(NULL);
                struct tm tm;
                localtime_r(&t, &tm);
                strftime(name, sizeof(name), PICS "/%Y%m%d-%H%M%S.png", &tm);
                mkdir(PICS, 0755);
                say(ExportImage(im, name) ? "picture saved" : "saving failed");
                need_draw = true;
                backlight(false); /* a blink, as a shutter: games have no line for text */
                usleep(80000);
                backlight(true);
            }
            UnloadImage(im);
            shot_keep = false;
            shot = 0;
        }
        EndDrawing();
        if (first_frame) {
            backlight(true);
            first_frame = false;
        }
    }

    state_flush(); /* a frequency changed in the last 2 s */
    /* the spectrum first: rx_stop hands the SX1255 back to zmq_proxy,
     * which cannot open the sound card while the spectrum holds it */
    if (scr == S_SPEC)
        spec_close();
    if (scr == S_DEMO)
        demo_stop();
    if (scr == S_XRUN)
        extra_stop();
    tonegen_stop();
    if (sig.pid > 0)
        sig_close();
    rx_stop();
    if (tt.pid > 0)
        tetra_stop();
    rx_led();
    /* dark before the display is released, the next program lights it */
    backlight(false);
    lpm_set(LPM_OD); /* what comes after the menu (FART, Doom) at full speed */
    CloseWindow();
    if (bus)
        sd_bus_unref(bus);
    return 0;
}
