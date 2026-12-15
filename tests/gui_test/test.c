/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <stdbool.h>
#include <fcntl.h>
#include <errno.h>
#include <math.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <linux/fb.h>
#include <time.h>
#include <m17.h>
#include <raylib.h>
#include <linux/input.h>
#include <zmq.h>

#include "font6x12.h"
#include "lcd_backlight.h"
#include "../../rxagc/rx_agc.h"
#include "sms_edit.h"
#include <arpa/inet.h>
#include <sx1255.h>
#include <liblinht-ctrl.h>
#include <cyaml/cyaml.h>
#include <sqlite3.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-daemon.h>
#include "settings.h"

// keymap states
#define KEY_PRESS 1
#define KEY_RELEASE 0

#define arrlen(x) (sizeof(x) / sizeof(*x))

// GFX
#define RES_X 160
#define RES_Y 128
#define IMG_PATH "/usr/share/linht/icons"

bool raylib_debug = false;

enum
{
	IMG_WALLPAPER,
	IMG_MUTE,
	IMG_GNSS,
	IMG_BATT_20,
	IMG_BATT_40,
	IMG_BATT_70,
	IMG_BATT_100,
	IMG_VFO_ACT,
	IMG_VFO_INACT,
	IMG_COUNT
};

Texture2D texture[IMG_COUNT];

enum
{
	DISP_VFO,
	DISP_MSG,	 // a message
	DISP_LIST,	 // the messages, newest first
	DISP_WRITE,	 // text entry
	DISP_CONFIRM, // send it?
	DISP_DELETE, // delete it?
	DISP_SET	 // M17 settings
};

uint8_t disp_state = DISP_VFO;

Font customFont, customFont10, customFont12, customFont38, customFont14;

// settings
config_t *conf;
const char *settings_file = "/usr/share/linht/settings.yaml";
#define SETTINGS_TMP "/usr/share/linht/settings.yaml.tmp"
char offs_str[24], can_str[4]; // for M17

// return value
int rval;

// SX1255
const uint16_t rst_pin_offset = 22;
const char *spi_device = "/dev/spidev0.0";
const char *gpio_chip_path = "/dev/gpiochip0";

// screen
int fb;				   // framebuffer file handle
size_t ssize;		   // screen size
uint32_t *framebuffer; // framebuffer
uint16_t cnt;

// keyboard
// keypad: the stable udev symlink, or event0 on images without it (since the
// power key driver takes event0, event0 is no longer the keypad on new images)
const char *kbd_path = "/dev/input/event0";
const char *kbd_link = "/dev/input/keypad";
int kbd; // keyboard file handle
uint16_t last_pressed[12];
const uint16_t key_seq_1[] = {KEY_UP, KEY_UP, KEY_DOWN, KEY_DOWN,
							  KEY_LEFT, KEY_RIGHT, KEY_LEFT, KEY_RIGHT,
							  KEY_ENTER, KEY_ESC, KEY_2};

// ZeroMQ and PMT
void *zmq_ctx;
void *zmq_ptt_pub;
void *zmq_fg_pub;
void *zmq_sub;

const char *ptt_ipc = "ipc:///tmp/ptt_msg";
const char *aux_fg_in_ipc = "ipc:///tmp/fg_aux_data_in";
const char *aux_fg_out_ipc = "ipc:///tmp/fg_aux_data_out";

uint8_t sot_pmt[10];
uint8_t eot_pmt[10];
uint8_t pmt_len; // "SOT" and "EOT" PMTs are the same length - single variable is fine

// states
bool vfo_a_tx = false;
bool vfo_b_tx = false;
time_t esc_start;
bool esc_pressed = false;

// spawning flowgraphs (python)
char *fg_path;
pid_t fg_pid;

// messaging
const char db_path[128] = "/var/lib/linht/messages.db";
sqlite3 *msg_db;
sqlite3_stmt *insert_msg_stmt;
sqlite3_stmt *count_msg_stmt;
sqlite3_stmt *unread_msg_count_stmt;

typedef struct
{
	char src[10];
	char dst[10];
	uint16_t type;
	uint8_t meta[14];
	char text[825 - 4];
} m17_msg_t;
m17_msg_t last_msg;

uint16_t last_id;
typedef struct message
{
	uint16_t id;
	uint32_t timestamp;
	char protocol[32];
	char src[64];
	char dst[64];
	uint8_t meta[14];
	char message[1024];
	bool read;
} message_t;
message_t msg;

// M17
typedef struct
{
	char src[10];
	char dst[10];
	uint16_t type;
	uint8_t meta[14];
} m17_str_t;
m17_str_t last_str;

// battery voltage, read from the BQ25792 charger (Rev C has no battery
// divider on the SoM ADC)
const char chg_i2c_path[] = "/dev/i2c-2";
#define BQ25792_ADDR		0x6b
#define BQ25792_REG_ADC_CTRL	0x2E
#define BQ25792_REG_VBAT_ADC	0x3B
#define BQ25792_REG_PART_INFO	0x48
int chg_fd = -1;

// files
const char knob_volt[] = "/sys/bus/iio/devices/iio:device0/in_voltage0_raw";
int knob_fd;
uint8_t knob_pos;

// misc
uint8_t redraw_req = 1;
const Color bkg_color = BLACK;
const Color top_bar_color = {0x20, 0x20, 0x20, 0xFF};
const Color line_color = {0x60, 0x60, 0x60, 0xFF};
time_t t;
struct tm time_info;
char time_s[10], time_s_last[10];
uint8_t gnss_display, gnss_display_last;
uint8_t disp_vfo_b, disp_aux_data = 1;
char bv[8], bv_last[8];
Color bv_col = WHITE;

// battery icon from the state of charge of linht-chargerd (D-Bus);
// IMG_COUNT: no state of charge, the voltage text is shown instead
sd_bus *sys_bus = NULL;
int batt_icon = IMG_COUNT, batt_icon_last = IMG_COUNT;

void load_gfx(void)
{
	Image img;

	img = LoadImage(IMG_PATH "/wallpaper.png");
	ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
	texture[IMG_WALLPAPER] = LoadTextureFromImage(img);
	UnloadImage(img);

	img = LoadImage(IMG_PATH "/mute.png");
	ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
	texture[IMG_MUTE] = LoadTextureFromImage(img);
	UnloadImage(img);

	img = LoadImage(IMG_PATH "/gnss.png");
	ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
	texture[IMG_GNSS] = LoadTextureFromImage(img);
	UnloadImage(img);

	img = LoadImage(IMG_PATH "/batt_20.png");
	ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
	texture[IMG_BATT_20] = LoadTextureFromImage(img);
	UnloadImage(img);

	img = LoadImage(IMG_PATH "/batt_40.png");
	ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
	texture[IMG_BATT_40] = LoadTextureFromImage(img);
	UnloadImage(img);

	img = LoadImage(IMG_PATH "/batt_70.png");
	ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
	texture[IMG_BATT_70] = LoadTextureFromImage(img);
	UnloadImage(img);

	img = LoadImage(IMG_PATH "/batt_100.png");
	ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
	texture[IMG_BATT_100] = LoadTextureFromImage(img);
	UnloadImage(img);

	img = LoadImage(IMG_PATH "/vfo_act.png");
	ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
	texture[IMG_VFO_ACT] = LoadTextureFromImage(img);
	UnloadImage(img);

	img = LoadImage(IMG_PATH "/vfo_inact.png");
	ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
	texture[IMG_VFO_INACT] = LoadTextureFromImage(img);
	UnloadImage(img);
}

/*Texture2D RenderTextToTexture(const char *text, Font font, int fontSize, Color color)
{
	Vector2 size = MeasureTextEx(font, text, fontSize, 0);
	Image img = GenImageColor(size.x, size.y, BLANK);

	ImageDrawTextEx(
		&img,
		font,
		text,
		(Vector2){0, 0},
		fontSize,
		0,
		color
	);

	Texture2D tex = LoadTextureFromImage(img);
	UnloadImage(img);
	return tex;
}*/

int kbd_init(int *fhandle, const char *path)
{
	*fhandle = open(path, O_RDONLY);
	if (*fhandle < 0)
	{
		perror("open keyboard dev");
		return 1;
	}

	fcntl(*fhandle, F_SETFL, fcntl(*fhandle, F_GETFL, 0) | O_NONBLOCK); // non-blocking access

	return 0;
}

void kbd_cleanup(int fhandle)
{
	close(fhandle);
}

uint8_t string_to_pmt(uint8_t *pmt, const char *msg)
{
	pmt[0] = 2;						 // pmt type - zmq message
	uint16_t l = htons(strlen(msg)); // length
	memcpy(&pmt[1], &l, sizeof(l));
	strcpy((char *)&pmt[3], msg);

	return 3 + strlen(msg);
}

void sx1255_pa_enable(bool ena)
{
	if (ena)
	{
		uint8_t tmp = sx1255_read_reg(0x00);
		tmp |= (1 << 3);
		sx1255_write_reg(0x00, tmp);
	}
	else
	{
		uint8_t tmp = sx1255_read_reg(0x00);
		tmp &= (uint8_t)~(1 << 3);
		sx1255_write_reg(0x00, tmp);
	}
}

// display misc stuff
// ---------------------------------------------------------------------
// FART field UI style: the Terminus 6x12 bitmap font, its 9-colour
// palette, a 12 px header (callsign, clock, GNSS, battery) and a 12 px
// footer with the key hints. The same look as linht-menu.

static const Color C_BG = {0, 0, 0, 255};
static const Color C_BAR = {0, 30, 90, 255};
static const Color C_TXT = {255, 255, 255, 255};
static const Color C_DIM = {180, 180, 180, 255};
static const Color C_VAL = {80, 230, 255, 255};
static const Color C_OK = {60, 255, 60, 255};
static const Color C_WARN = {255, 200, 0, 255};
static const Color C_BAD = {255, 60, 50, 255};

#define FW FU_FONT_W
#define FH FU_FONT_H

static Font fu_font;
static int batt_soc = -1;		  // state of charge, -1 unknown
static int gnss_state;			  // -1 standby (GNSS off), 0 unknown, 1 no fix, 2 fix
static time_t last_str_t;		  // when the last stream frame came, mono_s()
static time_t mono_s(void);
static int fg_out = -1;		  // read end of the flowgraph's stdout and stderr
static bool str_on;			  // a call is being received
static bool str_call;		  // between the decoder's RX start and RX end
static int str_credit;		  // frames (syncwords) that may be missed
static uint32_t str_frame_ms; // the last frame
#ifndef TX_MAX_S
#define TX_MAX_S 180			  // longest transmission, a stuck PTT ends here
#endif
static time_t tx_start;			  // CLOCK_MONOTONIC seconds at the PTT press
static time_t tx_limit_until;	  // show the limit in the footer until then
static char f_entry[16];	  // a frequency being typed on the VFO screen
static bool f_saved = true;	  // the VFO frequency is in settings.yaml
static bool quit_req;		  // ESC on the VFO screen: back to the menu
static time_t f_note_until;	  // "356-510 MHz only" until then
static time_t vol_until;		  // show the volume in the footer until then

static Font make_bitmap_font(void)
{
	Font f;
	Image atlas = GenImageColor(FW * FU_FONT_COUNT, FH, BLANK);

	memset(&f, 0, sizeof(f));
	f.baseSize = FH;
	f.glyphCount = FU_FONT_COUNT;
	f.glyphs = MemAlloc(FU_FONT_COUNT * sizeof(GlyphInfo));
	f.recs = MemAlloc(FU_FONT_COUNT * sizeof(Rectangle));
	for (int i = 0; i < FU_FONT_COUNT; i++)
	{
		for (int y = 0; y < FH; y++)
			for (int x = 0; x < FW; x++)
				if (fu_font6x12[i][y] & (0x80 >> x))
					ImageDrawPixel(&atlas, i * FW + x, y, WHITE);
		f.recs[i] = (Rectangle){(float)(i * FW), 0, FW, FH};
		f.glyphs[i].value = FU_FONT_FIRST + i;
		f.glyphs[i].advanceX = FW;
		f.glyphs[i].image = ImageFromImage(atlas, f.recs[i]);
	}
	f.texture = LoadTextureFromImage(atlas);
	UnloadImage(atlas);
	SetTextureFilter(f.texture, TEXTURE_FILTER_POINT);
	return f;
}

static void fu_text_s(int x, int y, int scale, Color c, const char *s)
{
	DrawTextEx(fu_font, s, (Vector2){(float)x, (float)y}, (float)(FH * scale), 0, c);
}

static void fu_text(int x, int y, Color c, const char *s)
{
	fu_text_s(x, y, 1, c, s);
}

static void fu_rtext(int xr, int y, Color c, const char *s)
{
	fu_text(xr - FW * (int)strlen(s), y, c, s);
}

// a row of 8 (y = 14 + 12 * row): label left in C_DIM, value right
static void fu_kv(int row, const char *label, Color vc, const char *value)
{
	int y = 14 + 12 * row;

	fu_text(2, y, C_DIM, label);
	fu_rtext(158, y, vc, value);
}

// the satellite of the header, drawn diagonally, 10 x 10
static const char *sat_icon[10] = {
	"##......#.",
	"###....#..",
	".###..#...",
	"..##.##...",
	"....###...",
	"...###....",
	"...##.##..",
	"......###.",
	".......###",
	"........##",
};

static void fu_header(const char *title)
{
	char clk[8], b[12];
	time_t now = time(NULL);
	struct tm tm;

	localtime_r(&now, &tm);
	strftime(clk, sizeof(clk), "%H:%M", &tm);
	DrawRectangle(0, 0, RES_X, 12, C_BAR);
	fu_text(2, 0, C_TXT, title);
	fu_text((RES_X - FW * (int)strlen(clk)) / 2, 0, C_TXT, clk);

	int bx = 158;
	if (batt_soc >= 0)
	{
		snprintf(b, sizeof(b), "%d%%", batt_soc);
		fu_rtext(bx, 0, batt_soc < 15 ? C_BAD : batt_soc < 35 ? C_WARN : C_OK, b);
		bx -= FW * (int)strlen(b);
	}
	else
	{
		fu_rtext(bx, 0, C_DIM, "--");
		bx -= 2 * FW;
	}
	// no icon while GNSS is off (standby), as in linht-menu
	if (gnss_state < 0)
		return;
	Color sc = gnss_state == 2 ? C_OK : gnss_state == 1 ? C_WARN : C_DIM;
	for (int r = 0; r < 10; r++)
		for (int c = 0; c < 10; c++)
			if (sat_icon[r][c] == '#')
				DrawPixel(bx - 13 + c, 1 + r, sc);
}

static void fu_footer(Color bar, Color c, const char *hint)
{
	DrawRectangle(0, 116, RES_X, 12, bar);
	fu_text(2, 116, c, hint);
}

// GNSS state from linht-gnssd: -1 standby (off in Setup), 0 unknown, 1 no fix, 2 fix
static int gnss_state_read(void)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	char *fix = NULL, *pwr = NULL;
	int st = 0;

	if (!sys_bus)
	{
		if (sd_bus_open_system(&sys_bus) < 0)
		{
			sys_bus = NULL;
			return 0;
		}
		sd_bus_set_method_call_timeout(sys_bus, 100000);
	}
	if (sd_bus_get_property_string(sys_bus, "org.m17project.linht.Gnss1",
			"/org/m17project/linht/Gnss1", "org.m17project.linht.Gnss1",
			"Fix", &err, &fix) >= 0)
	{
		st = (fix && fix[0] && strcmp(fix, "none")) ? 2 : 1;
		sd_bus_error_free(&err);
		if (st == 1 && sd_bus_get_property_string(sys_bus, "org.m17project.linht.Gnss1",
				"/org/m17project/linht/Gnss1", "org.m17project.linht.Gnss1",
				"PowerState", &err, &pwr) >= 0 && pwr && !strcmp(pwr, "standby"))
			st = -1;
	}
	sd_bus_error_free(&err);
	free(fix);
	free(pwr);
	return st;
}

// the VFO screen: frequency, mode, destination and the last station heard
static void fu_draw_vfo(uint32_t freq, bool tx)
{
	char line[40];
	time_t now = time(NULL);

	fu_header(conf->channels.vfo_0.extra.src);

	if (f_entry[0])
		snprintf(line, sizeof(line), "%s_", f_entry);
	else
		snprintf(line, sizeof(line), "%3u.%06u", freq / 1000000, freq % 1000000);
	fu_text_s(2, 14, 2, tx ? C_BAD : f_entry[0] ? C_WARN : C_VAL, line);
	fu_text(136, 26, C_DIM, "MHz");

	snprintf(line, sizeof(line), "%s  CAN %d", conf->channels.vfo_0.extra.mode,
			 conf->channels.vfo_0.extra.can);
	fu_kv(3, "Mode", C_VAL, line);
	fu_kv(4, "Dest", C_VAL, conf->channels.vfo_0.extra.dst);

	if (tx)
	{
		DrawRectangle(0, 14 + 12 * 5 - 1, RES_X, 12, C_BAD);
		fu_text(2, 14 + 12 * 5, C_TXT, "TRANSMITTING");
	}
	else if (last_str.src[0])
	{
		bool now_rx = str_on; // the decoder's frames are coming, see fg_poll()
		fu_kv(5, "Heard", now_rx ? C_OK : C_VAL, last_str.src);
	}
	else
	{
		fu_kv(5, "Heard", C_DIM, "--");
	}

	if (last_str.src[0])
	{
		if (((last_str.type >> 5) & 3) == 2)
		{
			// extended callsign data: the originator and the reflector
			char ext_src[10] = "", ext_dst[10] = "";
			decode_callsign_bytes(ext_src, &last_str.meta[0]);
			decode_callsign_bytes(ext_dst, &last_str.meta[6]);
			snprintf(line, sizeof(line), "%s %s", ext_src, ext_dst);
			fu_kv(6, "Via", C_VAL, line);
		}
		else
		{
			fu_kv(6, "To", C_VAL, last_str.dst);
		}
		long age = (long)(mono_s() - last_str_t); // not the wall clock, it jumps when set
		if (str_on)
			snprintf(line, sizeof(line), "now");
		else if (age < 120)
			snprintf(line, sizeof(line), "%ld s ago", age);
		else if (age < 7200)
			snprintf(line, sizeof(line), "%ld min ago", age / 60);
		else
			snprintf(line, sizeof(line), "%ld h ago", age / 3600);
		fu_kv(7, "Last", str_on ? C_OK : C_DIM, line);
	}

	if (tx)
		fu_footer(C_BAD, C_TXT, "TX");
	else if (f_entry[0])
		fu_footer(C_BAR, C_DIM, "* .  ENT set  ESC cancel");
	else if (now < f_note_until)
		fu_footer(C_BAR, C_WARN, "356-512 MHz only");
	else if (now < tx_limit_until)
	{
		snprintf(line, sizeof(line), "TX limit %d s, release", TX_MAX_S);
		fu_footer(C_BAR, C_WARN, line);
	}
	else if (now < vol_until)
	{
		snprintf(line, sizeof(line), "Volume %d%%", knob_pos * 100 / 255);
		fu_footer(C_BAR, C_WARN, line);
	}
	else
		fu_footer(C_BAR, C_DIM, "PTT talk  0-9 freq  ESC menu");
}

// a received text message, word-wrapped at 26 columns
void displayMessage(const char *src, const char *dst, const char *msg)
{
	const int cols = RES_X / FW - 1, rows = 6;
	char line[32];
	const char *p = msg;

	fu_header("MSG");
	fu_kv(0, "From", C_VAL, src);
	fu_kv(1, "To", C_VAL, dst);

	for (int r = 0; r < rows && *p; r++)
	{
		while (*p == ' ')
			p++;
		int n = (int)strcspn(p, "\n");
		if (n > cols)
		{
			// break at the last space that fits, else hard
			int k = cols;
			while (k > 0 && p[k] != ' ')
				k--;
			n = k > 0 ? k : cols;
		}
		snprintf(line, sizeof(line), "%.*s", n, p);
		fu_text(2, 14 + 12 * (2 + r), C_TXT, line);
		p += n;
		if (*p == '\n')
			p++;
	}
	fu_footer(C_BAR, C_DIM, *p ? "P1 del  ESC back  (more)" : "P1 del  ESC back");
}

// ---------------------------------------------------------------------
// text messages: list, write, confirm
//
// linht-menu leaves this file to open the list at the start
#define OPEN_MSG_FILE "/run/linht-menu/open-msg"
#define LIST_MAX 50 // newest messages in the list
#define LIST_ROWS 8

typedef struct
{
	int id;
	bool read, sent;
	char src[64], dst[64];
	char text[32]; // start of the message
} list_item_t;

static list_item_t list[LIST_MAX];
static int list_n, list_sel, list_top; // row 0 is "New message"
static sms_edit_t sms;
static uint8_t msg_back = DISP_VFO; // where ESC in a message leads
static bool sms_was_sent;
static int last_msg_id;			// database id of last_msg, 0 if not stored
static int del_id;				// the message to delete
static char del_src[64], del_text[SMS_MAX + 1];
static uint8_t del_back;		// where ESC leads

static uint32_t mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static void list_load(void)
{
	sqlite3_stmt *st = NULL;

	list_n = 0;
	if (msg_db && sqlite3_prepare_v2(msg_db,
			"SELECT id, source, destination, message, read FROM messages ORDER BY id DESC LIMIT ?",
			-1, &st, NULL) == SQLITE_OK)
	{
		sqlite3_bind_int(st, 1, LIST_MAX);
		while (list_n < LIST_MAX && sqlite3_step(st) == SQLITE_ROW)
		{
			list_item_t *it = &list[list_n++];
			const char *a = (const char *)sqlite3_column_text(st, 1);
			const char *b = (const char *)sqlite3_column_text(st, 2);
			const char *m = (const char *)sqlite3_column_text(st, 3);

			it->id = sqlite3_column_int(st, 0);
			snprintf(it->src, sizeof(it->src), "%s", a ? a : "");
			snprintf(it->dst, sizeof(it->dst), "%s", b ? b : "");
			snprintf(it->text, sizeof(it->text), "%s", m ? m : "");
			it->read = sqlite3_column_int(st, 4) != 0;
			it->sent = !strcmp(it->src, conf->channels.vfo_0.extra.src);
		}
	}
	sqlite3_finalize(st);
	if (list_sel > list_n)
		list_sel = list_n;
}

// load one message into last_msg and mark it read
static bool list_open(int id)
{
	sqlite3_stmt *st = NULL;
	bool ok = false;

	if (!msg_db)
		return false;
	if (sqlite3_prepare_v2(msg_db, "SELECT source, destination, message FROM messages WHERE id = ?",
			-1, &st, NULL) == SQLITE_OK)
	{
		sqlite3_bind_int(st, 1, id);
		if (sqlite3_step(st) == SQLITE_ROW)
		{
			const char *a = (const char *)sqlite3_column_text(st, 0);
			const char *b = (const char *)sqlite3_column_text(st, 1);
			const char *m = (const char *)sqlite3_column_text(st, 2);

			snprintf(last_msg.src, sizeof(last_msg.src), "%s", a ? a : "");
			snprintf(last_msg.dst, sizeof(last_msg.dst), "%s", b ? b : "");
			snprintf(last_msg.text, sizeof(last_msg.text), "%s", m ? m : "");
			last_msg_id = id;
			ok = true;
		}
	}
	sqlite3_finalize(st);
	st = NULL;
	if (ok && sqlite3_prepare_v2(msg_db, "UPDATE messages SET read = 1 WHERE id = ?", -1, &st, NULL) == SQLITE_OK)
	{
		sqlite3_bind_int(st, 1, id);
		sqlite3_step(st);
	}
	sqlite3_finalize(st);
	return ok;
}

static bool list_delete(int id)
{
	sqlite3_stmt *st = NULL;
	bool ok = false;

	if (msg_db && sqlite3_prepare_v2(msg_db, "DELETE FROM messages WHERE id = ?", -1, &st, NULL) == SQLITE_OK)
	{
		sqlite3_bind_int(st, 1, id);
		ok = sqlite3_step(st) == SQLITE_DONE;
	}
	if (!ok)
		fprintf(stderr, "Deleting message %d failed: %s\n", id, msg_db ? sqlite3_errmsg(msg_db) : "no database");
	sqlite3_finalize(st);
	return ok;
}

// ask before a message is deleted, the question keeps its own copy of it
static void delete_ask(int id, const char *src, const char *text)
{
	if (id <= 0)
		return;
	del_id = id;
	snprintf(del_src, sizeof(del_src), "%s", src);
	snprintf(del_text, sizeof(del_text), "%s", text);
	del_back = disp_state;
	disp_state = DISP_DELETE;
}

// ---------------------------------------------------------------------
// M17 settings: CAN, destination and META. linht-m17-fg starts the flowgraph
// and applies them between transmissions, without a restart.
#define M17_LAUNCHER "/usr/bin/linht-m17-fg"
#define META_TEXT_FILE "/var/lib/linht/m17-meta-text"
#define META_MAX 52 // M17 Text Data: 4 blocks of 13 bytes

enum { W_SMS, W_DST, W_META }; // what the write screen edits
static int write_target = W_SMS;
static const char *const meta_kind[] = {"NONE", "TEXT", "GNSS"};
static struct
{
	int sel, can, meta;
	char dst[10];
	char text[META_MAX + 1];
	bool dirty;
	char note[27]; // shown in the footer
} set;
static bool fg_launcher; // the flowgraph runs through linht-m17-fg

static void meta_text_read(char *out, size_t n)
{
	FILE *f = fopen(META_TEXT_FILE, "r");

	out[0] = '\0';
	if (!f)
		return;
	if (fgets(out, (int)n, f))
		out[strcspn(out, "\n")] = '\0';
	fclose(f);
}

static int meta_text_write(const char *t)
{
	FILE *f = fopen(META_TEXT_FILE ".tmp", "w");

	if (!f)
		return -1;
	fprintf(f, "%s\n", t);
	if (fclose(f) != 0)
		return -1;
	return rename(META_TEXT_FILE ".tmp", META_TEXT_FILE);
}

/*
 * Set "key: value" in the vfo_0 block of settings.yaml, in place: the other
 * lines, the indentation and the comment stay as they are.
 */
static int settings_set(const char *key, const char *value)
{
	char *buf = NULL, tmp[300];
	long len;
	FILE *f = fopen(settings_file, "r");
	int ret = -1;

	if (!f)
		return -1;
	fseek(f, 0, SEEK_END);
	len = ftell(f);
	fseek(f, 0, SEEK_SET);
	buf = malloc((size_t)len + 1);
	if (!buf || fread(buf, 1, (size_t)len, f) != (size_t)len)
	{
		fclose(f);
		free(buf);
		return -1;
	}
	fclose(f);
	buf[len] = '\0';

	char *vfo = strstr(buf, "\n  vfo_0:");
	char *end = vfo ? strstr(vfo + 1, "\n  vfo_1:") : NULL;
	size_t kl = strlen(key);
	for (char *l = vfo ? vfo + 1 : NULL; l && (!end || l < end); l = strchr(l, '\n'), l = l ? l + 1 : NULL)
	{
		char *k = l;

		while (*k == ' ')
			k++;
		if (strncmp(k, key, kl) || k[kl] != ':')
			continue;
		char *eol = strchr(l, '\n'), *hash = memchr(k, '#', (size_t)((eol ? eol : buf + len) - k));
		int col = hash ? (int)(hash - l) : 0;
		int n = snprintf(tmp, sizeof(tmp), "%.*s%s: %s", (int)(k - l), l, key, value);
		if (hash)
			n += snprintf(tmp + n, sizeof(tmp) - (size_t)n, "%*s%.*s", n < col ? col - n : 1, "",
						  (int)((eol ? eol : buf + len) - hash), hash);
		FILE *o = fopen(SETTINGS_TMP, "w");
		if (!o)
			break;
		fwrite(buf, 1, (size_t)(l - buf), o);
		fputs(tmp, o);
		if (eol)
			fputs(eol, o);
		ret = fclose(o) == 0 ? rename(SETTINGS_TMP, settings_file) : -1;
		break;
	}
	free(buf);
	return ret;
}

static void set_open(void)
{
	const char *m = conf->channels.vfo_0.extra.meta;

	memset(&set, 0, sizeof(set));
	set.can = conf->channels.vfo_0.extra.can;
	snprintf(set.dst, sizeof(set.dst), "%s", conf->channels.vfo_0.extra.dst);
	for (int i = 0; i < 3; i++)
		if (m && !strcasecmp(m, meta_kind[i]))
			set.meta = i;
	meta_text_read(set.text, sizeof(set.text));
	disp_state = DISP_SET;
}

static void kill_fg(void);

// keep what changed: settings.yaml, the META text, the running settings
static void set_close(void)
{
	char v[32];
	bool ok = true;

	if (set.dirty)
	{
		snprintf(v, sizeof(v), "%d", set.can);
		ok &= settings_set("can", v) == 0;
		snprintf(v, sizeof(v), "\"%s\"", set.dst);
		ok &= settings_set("dst", v) == 0;
		snprintf(v, sizeof(v), "\"%s\"", meta_kind[set.meta]);
		ok &= settings_set("meta", v) == 0;
		ok &= meta_text_write(set.text) == 0;
		conf->channels.vfo_0.extra.can = (uint8_t)set.can;
		free(conf->channels.vfo_0.extra.dst);
		conf->channels.vfo_0.extra.dst = strdup(set.dst);
		free(conf->channels.vfo_0.extra.meta);
		conf->channels.vfo_0.extra.meta = strdup(meta_kind[set.meta]);
		snprintf(can_str, sizeof(can_str), "%d", set.can);
		fprintf(stderr, "M17 settings %s: CAN %d, destination %s, META %s\n", ok ? "saved" : "NOT saved",
				set.can, set.dst, meta_kind[set.meta]);
		// without linht-m17-fg only a new flowgraph takes them
		if (!fg_launcher)
			kill_fg();
	}
	disp_state = DISP_VFO;
}

static void fu_draw_set(void)
{
	static const char *const meta_name[] = {"off", "text", "GNSS"};
	char t[20];

	fu_header("M17 SETUP");
	for (int r = 0; r < 5; r++)
		if (r == set.sel)
			DrawRectangle(0, 14 + 12 * r - 1, RES_X, 12, (Color){0, 70, 170, 255});
	snprintf(t, sizeof(t), "%d", set.can);
	fu_kv(0, "CAN", C_VAL, t);
	fu_kv(1, "Destination", C_VAL, set.dst);
	fu_kv(2, "META", C_VAL, meta_name[set.meta]);
	snprintf(t, sizeof(t), "%.13s%s", set.text, strlen(set.text) > 13 ? "." : "");
	fu_kv(3, "META text", set.text[0] ? C_VAL : C_DIM, set.text[0] ? t : "--");
	fu_kv(4, "Source", C_DIM, conf->channels.vfo_0.extra.src);
	if (set.note[0])
		fu_footer(C_BAR, C_WARN, set.note);
	else if (set.sel == 0 || set.sel == 2)
		fu_footer(C_BAR, C_DIM, "</> change  ESC save");
	else
		fu_footer(C_BAR, C_DIM, "ENT edit  ESC save");
}

// keep to what the font has
void ascii_only(char *t)
{
	for (; *t; t++)
		if (*t < 32 || *t > 126)
			*t = '?';
}

static void fu_draw_list(void)
{
	fu_header("MSG");
	if (list_sel < list_top)
		list_top = list_sel;
	if (list_sel >= list_top + LIST_ROWS)
		list_top = list_sel - LIST_ROWS + 1;
	for (int r = 0; r < LIST_ROWS && list_top + r <= list_n; r++)
	{
		int i = list_top + r, y = 14 + 12 * r;
		char line[64];

		if (i == list_sel)
			DrawRectangle(0, y - 1, RES_X, 12, (Color){0, 70, 170, 255});
		if (i == 0)
		{
			fu_text(2, y, C_OK, sms.text[0] ? "Continue draft" : "New message");
			continue;
		}
		list_item_t *it = &list[i - 1];
		snprintf(line, sizeof(line), "%s%.9s", it->sent ? ">" : "", it->sent ? it->dst : it->src);
		ascii_only(line);
		fu_text(2, y, it->read ? C_DIM : C_WARN, line);
		snprintf(line, sizeof(line), "%.15s", it->text);
		ascii_only(line);
		fu_text(2 + 11 * FW, y, i == list_sel || !it->read ? C_TXT : C_DIM, line);
	}
	if (sms_was_sent)
		fu_footer(C_BAR, C_OK, "sent");
	else if (list_sel > 0)
		fu_footer(C_BAR, C_DIM, "ENT read P1 del ESC back");
	else
		fu_footer(C_BAR, C_DIM, "ENT select  ESC back");
}

// the last rows of a text, 26 columns, hard wrapped, with a cursor
static void fu_draw_text_tail(const char *t, int row, int rows, Color c, bool cursor)
{
	const int cols = 26;
	char buf[SMS_MAX + SMS_WORD_MAX + 4], line[32];

	snprintf(buf, sizeof(buf), "%s%s", t, cursor ? "_" : "");
	int lines = ((int)strlen(buf) + cols - 1) / cols;
	int first = lines > rows ? lines - rows : 0;
	for (int i = first; i < lines; i++)
	{
		snprintf(line, sizeof(line), "%.*s", cols, buf + i * cols);
		fu_text(2, 14 + 12 * (row + i - first), c, line);
	}
}

static void fu_draw_write(void)
{
	char v[SMS_MAX + SMS_WORD_MAX + 1], line[40];

	fu_header(write_target == W_DST ? "DEST" : write_target == W_META ? "META TEXT" : "WRITE");
	snprintf(line, sizeof(line), "%d/%d", (int)strlen(sms.text), sms.max);
	fu_text(2, 14, C_OK, sms_mode_name(&sms));
	fu_rtext(158, 14, C_DIM, line);
	sms_view(&sms, v, sizeof(v));
	fu_draw_text_tail(v, 1, 7, C_TXT, true);
	if (write_target == W_DST)
		fu_footer(C_BAR, C_DIM, "*@ALL #hash ENT ok ESC");
	else if (!sms_word_known(&sms))
		fu_footer(C_BAR, C_WARN, "no such word, # for Abc");
	else if (write_target == W_META)
		fu_footer(C_BAR, C_DIM, "ENT ok P1 del # mode ESC");
	else
		fu_footer(C_BAR, C_DIM, "ENT send P1 del # mode ESC");
}

static void fu_draw_confirm(void)
{
	fu_header("SEND?");
	fu_kv(0, "To", C_VAL, conf->channels.vfo_0.extra.dst);
	fu_draw_text_tail(sms.text, 1, 7, C_TXT, false);
	fu_footer(C_BAR, C_WARN, "ENT confirm  ESC cancel");
}

static void fu_draw_delete(void)
{
	char t[sizeof(del_text)];

	snprintf(t, sizeof(t), "%s", del_text);
	ascii_only(t);
	fu_header("DELETE?");
	fu_kv(0, "From", C_VAL, del_src);
	fu_draw_text_tail(t, 1, 7, C_TXT, false);
	fu_footer(C_BAD, C_TXT, "ENT confirm  ESC cancel");
}

// one BQ25792 register access: write 'reg', then read 'len' bytes into 'rx'
// (repeated start), or write 'val' to 'reg' when rx is NULL
static int bq_xfer(uint8_t reg, uint8_t *rx, uint16_t len, uint8_t val)
{
	uint8_t tx[2] = {reg, val};
	struct i2c_msg msgs[2] = {
		{.addr = BQ25792_ADDR, .flags = 0, .len = (uint16_t)(rx ? 1 : 2), .buf = tx},
		{.addr = BQ25792_ADDR, .flags = I2C_M_RD, .len = len, .buf = rx},
	};
	struct i2c_rdwr_ioctl_data xfer = {.msgs = msgs, .nmsgs = rx ? 2 : 1};

	return (ioctl(chg_fd, I2C_RDWR, &xfer) == (int)xfer.nmsgs) ? 0 : -1;
}

// open the charger and check that it really is a BQ25792
static int batt_init(void)
{
	uint8_t part;

	chg_fd = open(chg_i2c_path, O_RDWR | O_CLOEXEC);
	if (chg_fd < 0)
		return -1;

	if (bq_xfer(BQ25792_REG_PART_INFO, &part, 1, 0) != 0 || ((part >> 3) & 7) != 1)
	{
		close(chg_fd);
		chg_fd = -1;
		return -1;
	}

	return 0;
}

// Battery voltage in mV, -1 on error, -2 when no new value is available
// (bus locked by another tool, or the ADC was just enabled).
// The ADC runs continuously once enabled. It is checked on every read, as
// another tool or a charger reset may have turned it off.
// The flock() on the bus device is shared with bq25792_status.py.
static int batt_read_mv(void)
{
	uint8_t ctrl, v[2];
	int ret = -1;

	if (chg_fd < 0)
		return -1;

	if (flock(chg_fd, LOCK_EX | LOCK_NB) != 0)
		return -2;

	if (bq_xfer(BQ25792_REG_ADC_CTRL, &ctrl, 1, 0) == 0)
	{
		if (!(ctrl & 0x80) || (ctrl & 0x40)) // off, or set to one-shot
		{
			// ADC_EN, continuous, 15-bit, no averaging, keep the reserved bits
			bq_xfer(BQ25792_REG_ADC_CTRL, NULL, 0, (uint8_t)((ctrl & 0x03) | 0x80));
			ret = -2;
		}
		else if (bq_xfer(BQ25792_REG_VBAT_ADC, v, 2, 0) == 0)
		{
			ret = ((int)v[0] << 8) | v[1]; // 1 mV per LSB
		}
	}

	flock(chg_fd, LOCK_UN);
	return ret;
}

// State of charge in percent from linht-chargerd, -1 if unknown (daemon not
// running, no estimate yet). The call waits at most 100 ms, so a stuck bus
// cannot stall the display loop.
static int batt_soc_read(void)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	double soc;

	if (!sys_bus)
	{
		if (sd_bus_open_system(&sys_bus) < 0)
		{
			sys_bus = NULL;
			return -1;
		}
		sd_bus_set_method_call_timeout(sys_bus, 100000);
	}

	if (sd_bus_get_property_trivial(sys_bus, "org.m17project.linht.Charger1",
			"/org/m17project/linht/Charger1", "org.m17project.linht.Charger1",
			"StateOfChargePercent", &err, 'd', &soc) < 0)
	{
		sd_bus_error_free(&err);
		return -1;
	}

	if (isnan(soc) || soc < 0.0)
		return -1;

	return soc > 100.0 ? 100 : (int)lround(soc);
}

// icon for a state of charge, IMG_COUNT for an unknown one
static int batt_icon_for(int soc)
{
	if (soc < 0)
		return IMG_COUNT;
	if (soc >= 85)
		return IMG_BATT_100;
	if (soc >= 55)
		return IMG_BATT_70;
	if (soc >= 25)
		return IMG_BATT_40;
	return IMG_BATT_20;
}

static inline uint16_t rd_u16(const uint8_t *p)
{
	uint16_t v = ((uint16_t)p[0] << 8) | p[1];
	return v;
}

static inline uint32_t rd_u32(const uint8_t *p)
{
	uint32_t v = ((uint32_t)p[0] << 24) |
				 ((uint32_t)p[1] << 16) |
				 ((uint32_t)p[2] << 8) |
				 p[3];
	return v;
}

// serialized PMT tags (GNU Radio pmt_serial_tags)
#define PST_TRUE		0x00
#define PST_FALSE		0x01
#define PST_SYMBOL		0x02
#define PST_INT32		0x03
#define PST_DOUBLE		0x04
#define PST_COMPLEX		0x05
#define PST_NULL		0x06
#define PST_PAIR		0x07
#define PST_DICT		0x09
#define PST_UNIFORM_VECTOR	0x0A
#define PST_UINT64		0x0B
#define PST_INT64		0x0D

// item size of a serialized uniform vector, 0 for an unknown item type
static size_t uvec_item_size(uint8_t utype)
{
	static const uint8_t sizes[] = {1, 1, 2, 2, 4, 4, 8, 8, 4, 8, 8, 16}; // u8 s8 u16 s16 u32 s32 u64 s64 f32 f64 c32 c64
	return (utype < sizeof(sizes)) ? sizes[utype] : 0;
}

// copy a length-delimited string into a NUL-terminated buffer of 'size' bytes
static void copy_field(char *dst, size_t size, const uint8_t *src, size_t len)
{
	if (dst == NULL || size == 0)
		return;
	if (len > size - 1)
		len = size - 1;
	memcpy(dst, src, len);
	dst[len] = 0;
}

// Extract message data (SRC, DST, TYPE, META, SMS) from a serialized PMT
// dict, as published by the gr-m17 decoder. Every read is bounds checked.
// Unknown keys are skipped by their value type, parsing stops at the end of
// the dict or at anything it can not interpret.
void getMsgData(char *src, size_t src_size, char *dst, size_t dst_size, uint16_t *type,
				uint8_t meta[14], char *msg, size_t msg_size, const uint8_t *buf, size_t len)
{
	size_t idx = 0;

	if (src != NULL && src_size > 0)
		src[0] = 0;
	if (dst != NULL && dst_size > 0)
		dst[0] = 0;
	if (msg != NULL && msg_size > 0)
		msg[0] = 0;
	if (meta != NULL)
		memset(meta, 0, 14);
	if (type != NULL)
		*type = 0xFFFF;

	while (idx < len)
	{
		// dict structure: DICT, PAIR, key, value, ... NULL
		if (buf[idx] == PST_DICT || buf[idx] == PST_PAIR)
		{
			idx++;
			continue;
		}
		if (buf[idx] != PST_SYMBOL) // end of the dict (PST_NULL) or not understood
			break;

		// key
		if (idx + 3 > len)
			break;
		size_t key_len = rd_u16(&buf[idx + 1]);
		idx += 3;
		if (idx + key_len > len)
			break;
		const uint8_t *key = &buf[idx];
		idx += key_len;

		if (idx >= len)
			break;
		uint8_t tag = buf[idx++];

		if (tag == PST_SYMBOL) // string value
		{
			if (idx + 2 > len)
				break;
			size_t vlen = rd_u16(&buf[idx]);
			idx += 2;
			if (idx + vlen > len)
				break;

			if (key_len == 3 && memcmp(key, "src", 3) == 0)
				copy_field(src, src_size, &buf[idx], vlen);
			else if (key_len == 3 && memcmp(key, "dst", 3) == 0)
				copy_field(dst, dst_size, &buf[idx], vlen);
			else if (key_len == 3 && memcmp(key, "sms", 3) == 0)
				copy_field(msg, msg_size, &buf[idx], vlen);

			idx += vlen;
		}
		else if (tag == PST_UNIFORM_VECTOR) // item type, count, padding, items
		{
			if (idx + 6 > len)
				break;
			size_t isize = uvec_item_size(buf[idx]);
			size_t count = rd_u32(&buf[idx + 1]);
			size_t npad = buf[idx + 5];
			idx += 6 + npad;
			if (isize == 0 || count > len || idx > len || idx + count * isize > len)
				break;

			if (isize == 1 && key_len == 4 && memcmp(key, "type", 4) == 0)
			{
				if (type != NULL && count >= 2)
					*type = ((uint16_t)buf[idx] << 8) | buf[idx + 1];
			}
			else if (isize == 1 && key_len == 4 && memcmp(key, "meta", 4) == 0)
			{
				if (meta != NULL)
					memcpy(meta, &buf[idx], (count < 14) ? count : 14);
			}

			idx += count * isize;
		}
		else if (tag == PST_TRUE || tag == PST_FALSE || tag == PST_NULL)
			;
		else if (tag == PST_INT32)
			idx += 4;
		else if (tag == PST_DOUBLE || tag == PST_UINT64 || tag == PST_INT64)
			idx += 8;
		else if (tag == PST_COMPLEX)
			idx += 16;
		else // value type not understood, the rest can not be parsed
			break;
	}

	if (src != NULL && src_size > 0 && src[0] == 0)
		snprintf(src, src_size, "<unknown>");
	if (dst != NULL && dst_size > 0 && dst[0] == 0)
		snprintf(dst, dst_size, "<unknown>");
}

// message database handlers
// releases everything db_init() set up, safe to call more than once
void db_cleanup(void)
{
	sqlite3_finalize(insert_msg_stmt);
	sqlite3_finalize(count_msg_stmt);
	sqlite3_finalize(unread_msg_count_stmt);
	sqlite3_close(msg_db);
	insert_msg_stmt = NULL;
	count_msg_stmt = NULL;
	unread_msg_count_stmt = NULL;
	msg_db = NULL;
}

// opens the database into msg_db (db must point to it)
int db_init(sqlite3 **db, const char *db_path)
{
	char *err_msg = NULL;

	if (sqlite3_open(db_path, db) != SQLITE_OK)
	{
		fprintf(stderr, "Cannot open database: %s\n", sqlite3_errmsg(*db));
		db_cleanup();
		return 1;
	}

	sqlite3_busy_timeout(*db, 1000);
	sqlite3_exec(*db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);
	sqlite3_exec(*db, "PRAGMA synchronous=NORMAL;", NULL, NULL, NULL);

	const char *create_sql =
		"CREATE TABLE IF NOT EXISTS messages ("
		"id INTEGER PRIMARY KEY,"
		"timestamp INTEGER,"
		"protocol TEXT,"
		"source TEXT,"
		"destination TEXT,"
		"meta BLOB,"
		"message TEXT,"
		"read INTEGER"
		");";

	if (sqlite3_exec(*db, create_sql, NULL, NULL, &err_msg) != SQLITE_OK)
	{
		fprintf(stderr, "Failed to ensure table exists: %s\n", err_msg);
		sqlite3_free(err_msg);
		db_cleanup();
		return 1;
	}

	// prepare SQL with placeholders
	const char *sql = "INSERT INTO messages (timestamp, protocol, source, destination, meta, message, read) "
					  "VALUES (?, ?, ?, ?, ?, ?, ?);";

	if (sqlite3_prepare_v2(*db, sql, -1, &insert_msg_stmt, 0) != SQLITE_OK)
	{
		fprintf(stderr, "Failed to prepare placeholder statement: %s\n", sqlite3_errmsg(*db));
		db_cleanup();
		return 1;
	}

	// total message count
	const char *sql2 = "SELECT COUNT(*) FROM messages;";

	if (sqlite3_prepare_v2(*db, sql2, -1, &count_msg_stmt, 0) != SQLITE_OK)
	{
		fprintf(stderr, "Failed to prepare count statement: %s\n", sqlite3_errmsg(*db));
		db_cleanup();
		return 1;
	}

	// unread message count
	const char *sql3 = "SELECT COUNT(*) FROM messages WHERE read = 0;";

	if (sqlite3_prepare_v2(*db, sql3, -1, &unread_msg_count_stmt, 0) != SQLITE_OK)
	{
		fprintf(stderr, "Failed to prepare unread count statement: %s\n", sqlite3_errmsg(*db));
		db_cleanup();
		return 1;
	}

	return 0;
}


int push_message(message_t *msg)
{
	if (insert_msg_stmt == NULL) // no database
		return 1;

	sqlite3_clear_bindings(insert_msg_stmt);

	sqlite3_bind_int64(insert_msg_stmt, 1, (sqlite3_int64)msg->timestamp);				   // timestamp (seconds since epoch)
	sqlite3_bind_text(insert_msg_stmt, 2, msg->protocol, -1, SQLITE_TRANSIENT);			   // protocol
	sqlite3_bind_text(insert_msg_stmt, 3, msg->src, -1, SQLITE_TRANSIENT);				   // source
	sqlite3_bind_text(insert_msg_stmt, 4, msg->dst, -1, SQLITE_TRANSIENT);				   // destination
	sqlite3_bind_blob(insert_msg_stmt, 5, msg->meta, sizeof(msg->meta), SQLITE_TRANSIENT); // meta
	sqlite3_bind_text(insert_msg_stmt, 6, msg->message, -1, SQLITE_TRANSIENT);			   // message
	sqlite3_bind_int(insert_msg_stmt, 7, msg->read ? 1 : 0);							   // read flag (0 = unread)

	int retval = sqlite3_step(insert_msg_stmt);
	if (retval != SQLITE_DONE)
	{
		fprintf(stderr, "Insert failed (retval=%d): %s\n", retval, sqlite3_errmsg(msg_db));
		sqlite3_reset(insert_msg_stmt);
		return 1;
	}

	sqlite3_reset(insert_msg_stmt);
	return 0;
}

int get_message_count(void)
{
	int count = -1;

	if (count_msg_stmt == NULL) // no database
		return count;

	sqlite3_reset(count_msg_stmt);

	int retval = sqlite3_step(count_msg_stmt);
	if (retval == SQLITE_ROW)
		count = sqlite3_column_int(count_msg_stmt, 0);
	else
		fprintf(stderr, "Count query failed: %s\n", sqlite3_errmsg(msg_db));

	sqlite3_reset(count_msg_stmt);
	return count;
}

int get_unread_message_count(void)
{
	int count = -1;

	if (unread_msg_count_stmt == NULL) // no database
		return count;

	sqlite3_reset(unread_msg_count_stmt);

	int retval = sqlite3_step(unread_msg_count_stmt);
	if (retval == SQLITE_ROW)
		count = sqlite3_column_int(unread_msg_count_stmt, 0);
	else
		fprintf(stderr, "Unread count query failed: %s\n", sqlite3_errmsg(msg_db));

	sqlite3_reset(unread_msg_count_stmt);
	return count;
}

// messaging
void m17_send_sms(const char *msg)
{
	sx1255_enable_rx(false);
	sx1255_pa_enable(true);
	linht_ctrl_tx_rx_switch_set(true);
	linht_ctrl_pa_enable_set(true); // board PA last, after the switch
	linht_ctrl_red_led_set(true);

	// transmission start
	zmq_send(zmq_ptt_pub, sot_pmt, pmt_len, 0); // notify the ZMQ proxy
	usleep(50 * 1000); // let the proxy switch
	
	// "SMS":"msg" PMT pair, the text is limited to what one M17 packet holds:
	// 33 frames of 25 bytes = 825, minus the type byte, the NUL and the CRC
	size_t msg_len = strlen(msg);
	if (msg_len > 821)
		msg_len = 821;

	uint8_t pmt[10 + 821] = {0x07, 0x02, 0x00, 0x03, 0x53, 0x4D, 0x53, 0x02};
	pmt[8] = (uint8_t)(msg_len >> 8); // length, big endian
	pmt[9] = (uint8_t)(msg_len & 0xFF);
	memcpy(&pmt[10], msg, msg_len);
	zmq_send(zmq_fg_pub, pmt, 10 + msg_len, 0); // trigger baseband generation

	usleep(((3 + (1 + msg_len + 1 + 2) / 25) * 40 + 20) * 1000); // 20ms extra

	// transmission end
	zmq_send(zmq_ptt_pub, eot_pmt, pmt_len, 0); // notify the ZMQ proxy

	linht_ctrl_pa_enable_set(false); // board PA first, before the switch
	sx1255_pa_enable(false);
	linht_ctrl_tx_rx_switch_set(false);
	sx1255_enable_rx(true);
	linht_ctrl_red_led_set(false);
}

// in the child: a GNU Radio flowgraph (.py, the M17 one through linht-m17-fg
// if it is there) or a program with the same options, as /usr/bin/linht-m17
static void fg_exec(const char *fg)
{
	size_t len = strlen(fg);

	if (len < 3 || strcmp(fg + len - 3, ".py") != 0)
		execl(fg, fg,
			  "-o", offs_str,
			  "-S", conf->channels.vfo_0.extra.src,
			  "-D", conf->channels.vfo_0.extra.dst,
			  "-C", can_str,
			  (char *)NULL);
	if (strstr(fg, "som_m17_ptt") && access(M17_LAUNCHER, X_OK) == 0)
		execlp("python3", "python3", M17_LAUNCHER, fg,
			   "-o", offs_str,
			   "-S", conf->channels.vfo_0.extra.src,
			   "-D", conf->channels.vfo_0.extra.dst,
			   "-C", can_str,
			   (char *)NULL);
	execlp("python", "python", fg,
		   "-o", offs_str,
		   "-S", conf->channels.vfo_0.extra.src,
		   "-D", conf->channels.vfo_0.extra.dst,
		   "-C", can_str,
		   (char *)NULL);
}

// a new flowgraph with the new settings: fg_check() starts it again
// The flowgraph's output. Its M17 decoder reports each frame it found by
// the syncword ("[M17_DEC] FN ..."), the start and the end of a call. A call
// is on while the frames come, with the rule of OpenRTX's M17 demodulator:
// a new lock is lost at the first missed syncword, a confirmed one (two in
// a row) at the fifth missed in a row, and the last frame ends it.

// before fork(): the pipe, -1 both when there is none
static void fg_pipe(int p[2])
{
	if (pipe(p) != 0)
		p[0] = p[1] = -1;
}

// in the child: stdout and stderr into the pipe, else to /dev/null
static void fg_child_out(int p[2])
{
	int w = p[1] >= 0 ? p[1] : open("/dev/null", O_WRONLY);

	if (w >= 0)
	{
		dup2(w, STDOUT_FILENO);
		dup2(w, STDERR_FILENO);
		if (w > STDERR_FILENO)
			close(w);
	}
	if (p[0] >= 0)
		close(p[0]);
}

// in the parent: keep the read end
static void fg_parent_out(int p[2])
{
	if (fg_out >= 0)
		close(fg_out);
	fg_out = p[0];
	if (p[1] >= 0)
		close(p[1]);
	if (fg_out >= 0)
		fcntl(fg_out, F_SETFL, fcntl(fg_out, F_GETFL) | O_NONBLOCK);
	str_on = false;
	str_call = false;
}

static void kill_fg(void)
{
	if (fg_pid > 0)
		kill(fg_pid, SIGTERM);
}

void fg_check(void)
{
	if (fg_pid <= 0)
		return;

	int status;
	pid_t r = waitpid(fg_pid, &status, WNOHANG);

	if (r == 0)
		return; // still running

	if (r == -1)
		return; // error or already reaped

	// if it died - resurrect it
	// re-set RF hardware to RX mode
	linht_ctrl_pa_enable_set(false);
	sx1255_pa_enable(false);
	sx1255_enable_rx(true);
	linht_ctrl_tx_rx_switch_set(false);
	linht_ctrl_red_led_set(false);
	vfo_a_tx = false;

	fprintf(stderr, "Flowgraph stopped");

	if (WIFSIGNALED(status))
		fprintf(stderr, " (signal %d)", WTERMSIG(status));

	if (WIFEXITED(status))
		fprintf(stderr, " (exit %d)", WEXITSTATUS(status));

	fprintf(stderr, "\nRestarting...\n");

	usleep(100 * 1000); // prevent aggressive restart loops

	// restart
	int out[2];
	fg_pipe(out);
	fg_pid = fork();
	if (fg_pid < 0)
	{
		perror("fork");
		fg_pid = 0; // never kill(-1, ...) at exit
		close(out[0]);
		close(out[1]);
		return;
	}
	if (fg_pid == 0)
	{
		fg_child_out(out);

		prctl(PR_SET_PDEATHSIG, SIGTERM);

		fg_exec(conf->channels.vfo_0.fg);

		fprintf(stderr, "Failed to execute the flowgraph\n");
		exit(EXIT_FAILURE);
	}
	fg_parent_out(out);
}

// keys of the message screens, true if the key was used
static bool msg_key(int code)
{
	char k = 0;

	if (disp_state == DISP_VFO && code == KEY_KPASTERISK)
	{
		set_open();
		return true;
	}
	if (disp_state == DISP_SET)
	{
		set.note[0] = '\0';
		if (code == KEY_UP && set.sel > 0)
			set.sel--;
		else if (code == KEY_DOWN && set.sel < 3)
			set.sel++;
		else if ((code == KEY_LEFT || code == KEY_RIGHT) && set.sel == 0)
		{
			set.can = (set.can + (code == KEY_RIGHT ? 1 : 15)) % 16;
			set.dirty = true;
		}
		else if ((code == KEY_LEFT || code == KEY_RIGHT) && set.sel == 2)
		{
			set.meta = (set.meta + (code == KEY_RIGHT ? 1 : 2)) % 3;
			set.dirty = true;
		}
		else if (code == KEY_ENTER && set.sel == 1)
		{
			sms_init_as(&sms, 9, true, set.dst);
			write_target = W_DST;
			disp_state = DISP_WRITE;
		}
		else if (code == KEY_ENTER && set.sel == 3)
		{
			sms_init_as(&sms, META_MAX, false, set.text);
			write_target = W_META;
			disp_state = DISP_WRITE;
		}
		return true;
	}
	if (disp_state == DISP_VFO)
	{
		if (code != KEY_BACKSLASH) // '#'
			return false;
		sms_was_sent = false;
		list_sel = 0;
		list_load();
		disp_state = DISP_LIST;
		return true;
	}
	if (disp_state == DISP_LIST)
	{
		sms_was_sent = false;
		if (code == KEY_UP && list_sel > 0)
			list_sel--;
		else if (code == KEY_DOWN && list_sel < list_n)
			list_sel++;
		else if (code == KEY_LEFT && list_sel > 0)
			delete_ask(list[list_sel - 1].id, list[list_sel - 1].src, list[list_sel - 1].text);
		else if (code == KEY_ENTER && list_sel == 0)
		{
			if (write_target != W_SMS)
				sms_init(&sms); // not an address or a META text as message
			write_target = W_SMS;
			disp_state = DISP_WRITE;
		}
		else if (code == KEY_ENTER && list_open(list[list_sel - 1].id))
		{
			msg_back = DISP_LIST;
			disp_state = DISP_MSG;
		}
		return true;
	}
	if (disp_state == DISP_WRITE)
	{
		if (code >= KEY_1 && code <= KEY_9)
			k = (char)('1' + code - KEY_1);
		else if (code == KEY_0)
			k = '0';
		else if (code == KEY_KPASTERISK)
			k = '*';
		else if (code == KEY_BACKSLASH)
			k = '#';
		else if (code == KEY_LEFT)
			k = '<';
		else if (code == KEY_ENTER)
		{
			sms_commit(&sms);
			if (write_target == W_DST && !sms_call_valid(sms.text))
			{
				snprintf(set.note, sizeof(set.note), "not an M17 address");
				disp_state = DISP_SET;
			}
			else if (write_target == W_DST)
			{
				snprintf(set.dst, sizeof(set.dst), "%s", sms.text);
				set.dirty = true;
				disp_state = DISP_SET;
			}
			else if (write_target == W_META)
			{
				snprintf(set.text, sizeof(set.text), "%s", sms.text);
				set.dirty = true;
				disp_state = DISP_SET;
			}
			else if (sms.text[0])
				disp_state = DISP_CONFIRM;
		}
		if (k)
			sms_key(&sms, k, mono_ms());
		return true;
	}
	if (disp_state == DISP_CONFIRM)
	{
		if (code == KEY_ENTER)
		{
			message_t m;

			fprintf(stderr, "Sending a message (%zu characters)\n", strlen(sms.text));
			m17_send_sms(sms.text);

			// keep it among the messages, our own callsign marks it as sent
			memset(&m, 0, sizeof(m));
			m.timestamp = (uint32_t)time(NULL);
			m.read = true;
			snprintf(m.protocol, sizeof(m.protocol), "M17");
			snprintf(m.src, sizeof(m.src), "%s", conf->channels.vfo_0.extra.src);
			snprintf(m.dst, sizeof(m.dst), "%s", conf->channels.vfo_0.extra.dst);
			snprintf(m.message, sizeof(m.message), "%s", sms.text);
			if (msg_db)
				push_message(&m);
			sms_init(&sms);
			sms_was_sent = true;
			list_sel = 0;
			list_load();
			disp_state = DISP_LIST;
		}
		return true;
	}
	if (disp_state == DISP_DELETE)
	{
		if (code == KEY_ENTER)
		{
			list_delete(del_id);
			if (del_id == last_msg_id)
				last_msg_id = 0;
			list_load();
			disp_state = DISP_LIST;
		}
		return true;
	}
	if (disp_state == DISP_MSG)
	{
		if (code == KEY_LEFT)
			delete_ask(last_msg_id, last_msg.src, last_msg.text);
		return true;
	}
	return false;
}

static time_t mono_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

// The display backlight, and the keypad's with it, as in linht-menu: on
// after the first frame, off after the display timeout of settings.yaml
// without a key (0: never), on again with a key or a received message.
static int bl_state;			// 0 not lit yet, 1 on, 2 off by the timeout
static time_t bl_last;			// the last key or message
static uint8_t bl_timeout = 15; // seconds

// The receive AGC: zmq_proxy reports the level, this program holds the chip.
static struct rx_agc agc;

// "enabled" of the rx_agc block of settings.yaml, on unless it says false
static bool agc_enabled(void)
{
	FILE *f = fopen(settings_file, "r");
	char line[256];
	bool in = false, on = true;

	if (!f)
		return true;
	while (fgets(line, sizeof(line), f))
	{
		char *k = line;
		while (*k == ' ')
			k++;
		if (!strncmp(k, "rx_agc:", 7))
			in = true;
		else if (in && k - line <= 2 && *k != '#' && *k != '\n' && *k != '\r')
			in = false;
		else if (in && !strncmp(k, "enabled:", 8))
		{
			char *h = strchr(k, '#'); // the comment may say "false" too
			if (h)
				*h = '\0';
			on = !strstr(k + 8, "false");
			break;
		}
	}
	fclose(f);
	return on;
}

// a key or a message: true if it only woke the display
static bool bl_wake(void)
{
	bl_last = mono_s();
	if (bl_state != 2)
		return false;
	lcd_backlight(true);
	bl_state = 1;
	return true;
}

// one line of the flowgraph: frames count, the rest goes to the journal
static void fg_line(const char *l)
{
	const char *f = strstr(l, "[M17_DEC] FN ");

	if (f)
	{
		// noise makes a frame now and then: only frames of a call count,
		// and only good ones (the decoder's Viterbi threshold)
		unsigned fn = 0;
		const char *e = strstr(f, "e=");
		sscanf(f + 13, "%x", &fn);
		if (!str_call || !e || atof(e + 2) > 30.0)
			return;
		str_credit = str_on ? 5 : 1;
		str_on = !(fn & 0x8000); // the last frame ends the call
		str_frame_ms = mono_ms();
		last_str_t = mono_s(); // the age counts from the last frame
		bl_wake(); // the display stays on during a call
		redraw_req = 1;
		return;
	}
	if (strstr(l, "[M17_DEC] RX start"))
		str_call = true;
	if (strstr(l, "[M17_DEC] RX end"))
	{
		str_call = false;
		if (str_on)
			redraw_req = 1;
		str_on = false;
	}
	fprintf(stderr, "%s\n", l);
}

// the flowgraph's output, and the end of a call whose frames stopped
static void fg_poll(void)
{
	static char line[512];
	static size_t len;
	char buf[1024];

	while (fg_out >= 0)
	{
		ssize_t n = read(fg_out, buf, sizeof(buf));
		if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
		{
			close(fg_out); // the flowgraph ended
			fg_out = -1;
			break;
		}
		if (n < 0)
			break;
		for (ssize_t i = 0; i < n; i++)
		{
			if (buf[i] == '\n' || len == sizeof(line) - 1)
			{
				line[len] = '\0';
				if (len)
					fg_line(line);
				len = 0;
			}
			else
				line[len++] = buf[i];
		}
	}
	// a frame every 40 ms: the credit, with some slack for the pipe
	if (str_on && mono_ms() - str_frame_ms > (uint32_t)str_credit * 40 + 20)
	{
		str_on = false;
		redraw_req = 1;
	}
}

// end the transmission and go back to RX
static void tx_end(void)
{
	zmq_send(zmq_fg_pub, eot_pmt, pmt_len, 0); // notify the GR flowgraph
	// we assume VFO A is being used
	// this is blocking - might be bad :)
	usleep(conf->channels.vfo_0.tx_sust * 1000);
	zmq_send(zmq_ptt_pub, eot_pmt, pmt_len, 0); // notify the ZMQ proxy

	linht_ctrl_pa_enable_set(false); // board PA first, before the switch
	sx1255_pa_enable(false);
	linht_ctrl_tx_rx_switch_set(false); // RX
	sx1255_enable_rx(true);
	linht_ctrl_red_led_set(false);
	vfo_a_tx = false;
	redraw_req = 1;
}

// SIGTERM or SIGINT: leave the main loop, so the cleanup turns the PA off
static volatile sig_atomic_t quit_sig;

static void on_quit(int sig)
{
	quit_sig = sig;
}

int main(void)
{
	signal(SIGTERM, on_quit);
	signal(SIGINT, on_quit);

	// load settings
	// other programs have their own sections in settings.yaml (tetra:):
	// keys this schema does not know are skipped, not an error
	cyaml_config_t cfg =
		{
			.log_level = CYAML_LOG_DEBUG,
			.mem_fn = cyaml_mem,
			.flags = CYAML_CFG_IGNORE_UNKNOWN_KEYS,
		};

	cyaml_err_t err = cyaml_load_file(settings_file, &cfg, &config_schema, (cyaml_data_t **)&conf, NULL);
	if (err != CYAML_OK)
	{
		fprintf(stderr, "Failed to load: %s\n", cyaml_strerror(err));
		return -1;
	}
	// the station's callsign (settings: callsign) is the M17 source, older
	// settings files only have the src of the channel. Both strings stay
	// in conf for cyaml_free
	if (conf->settings.callsign && conf->settings.callsign[0])
	{
		char *src = conf->channels.vfo_0.extra.src;
		conf->channels.vfo_0.extra.src = conf->settings.callsign;
		conf->settings.callsign = src;
	}
	if (!conf->channels.vfo_0.extra.src)
		conf->channels.vfo_0.extra.src = strdup("");
	// the keypad backlight follows the display
	kbd_backlight_config(conf->settings.keyboard.backlight, conf->settings.keyboard.brightness);
	lcd_backlight_config(conf->settings.display.brightness);
	bl_timeout = conf->settings.display.timeout;

	// settings (clean this up)
	uint32_t vfo_a_rx_f = conf->channels.vfo_0.rx_freq;
	uint32_t vfo_a_tx_f = conf->channels.vfo_0.tx_freq;
	uint32_t vfo_b_rx_f = conf->channels.vfo_1.rx_freq;
	uint32_t vfo_b_tx_f = conf->channels.vfo_1.tx_freq;
	uint16_t vfo_a_tx_sust = conf->channels.vfo_0.tx_sust;
	uint16_t vfo_b_tx_sust = conf->channels.vfo_1.tx_sust;
	uint16_t rf_rate = conf->frontend.rf_sample_rate;
	float freq_corr = conf->settings.rf.freq_corr;
	uint8_t lna_gain = conf->frontend.lna_gain;
	uint8_t pga_gain = conf->frontend.pga_gain;
	int8_t dac_gain = conf->frontend.dac_gain;
	float mix_gain = conf->frontend.mix_gain;
	float atten_0 = conf->frontend.atten_0;
	float atten_1 = conf->frontend.atten_1;

	// settings printout
	if (1)
	{
		fprintf(stderr, "Loaded settings:\n");
		fprintf(stderr, "       VFO A RX  %d Hz\n", vfo_a_rx_f);
		fprintf(stderr, "             TX  %d Hz\n", vfo_a_tx_f);
		fprintf(stderr, "       VFO B RX  %d Hz\n", vfo_b_rx_f);
		fprintf(stderr, "             TX  %d Hz\n", vfo_b_tx_f);
		fprintf(stderr, "    Freq. corr.  %+.3f ppm\n", freq_corr);
		fprintf(stderr, "    I DC offset  %+.3f\n", conf->settings.rf.i_dc);
		fprintf(stderr, "    Q DC offset  %+.3f\n", conf->settings.rf.q_dc);
		fprintf(stderr, "     IQ balance  %+.4f\n", conf->settings.rf.iq_bal);
		fprintf(stderr, "       IQ angle  %+.1f deg.\n", conf->settings.rf.iq_theta);
		fprintf(stderr, " RF sample rate  %d kHz\n", rf_rate);
		fprintf(stderr, "       LNA gain  %d dB\n", lna_gain);
		fprintf(stderr, "       PGA gain  %d dB\n", pga_gain);
		fprintf(stderr, "       DAC gain  %d dB\n", dac_gain);
		fprintf(stderr, "     Mixer gain  %.1f dB\n", mix_gain);
		fprintf(stderr, "    RX atten. 0  %.1f dB\n", atten_0);
		fprintf(stderr, "    RX atten. 1  %.1f dB\n", atten_1);
		fprintf(stderr, " VFO A TX sust.  %d ms\n", vfo_a_tx_sust);
		fprintf(stderr, " VFO B TX sust.  %d ms\n", vfo_b_tx_sust);
		fprintf(stderr, "-----------------------------\n");
	}

	// LEDs
	linht_ctrl_green_led_set(false);
	linht_ctrl_red_led_set(false);

	// battery voltage
	if (batt_init() != 0)
		fprintf(stderr, "Can not access the BQ25792 charger on %s, no battery voltage readout.\n", chg_i2c_path);

	// volume knob position
	knob_fd = open(knob_volt, O_RDONLY | O_CLOEXEC);
	if (knob_fd < 0)
	{
		fprintf(stderr, "Unable to perform volume knob voltage readout.\nExiting.\n");
		return -1;
	}

	// SX1255 init and config
	if (sx1255_init(spi_device, gpio_chip_path, rst_pin_offset) != 0)
	{
		fprintf(stderr, "Can not initialize SX1255 device.\nExiting.\n");
		return -1;
	}

	sx1255_reset();
	if (rf_rate == 500)
		sx1255_set_rate(SX1255_RATE_500K);
	else if (rf_rate == 250)
		sx1255_set_rate(SX1255_RATE_250K);
	else if (rf_rate == 125)
		sx1255_set_rate(SX1255_RATE_125K);
	sx1255_set_rx_freq(vfo_a_rx_f * (1.0 + freq_corr * 1e-6));
	sx1255_set_tx_freq(vfo_a_tx_f * (1.0 + freq_corr * 1e-6));
	sx1255_set_lna_gain(lna_gain);
	sx1255_set_pga_gain(pga_gain);
	sx1255_set_dac_gain(dac_gain);
	sx1255_set_mixer_gain(mix_gain);
	sx1255_enable_rx(true);
	sx1255_enable_tx(true);
	sx1255_pa_enable(false);

	// RX attenuators, values from the settings file
	if (linht_ctrl_atten_init() != 0)
	{
		fprintf(stderr, "Can not initialize RX attenuators.\n");
	}
	else
	{
		if (linht_ctrl_atten_set(1, atten_0) != 0)
			fprintf(stderr, "Invalid RX attenuator 0 setting: %.1f dB (allowed 0..31.5 dB)\n", atten_0);
		if (linht_ctrl_atten_set(2, atten_1) != 0)
			fprintf(stderr, "Invalid RX attenuator 1 setting: %.1f dB (allowed 0..31.5 dB)\n", atten_1);
	}

	// Disable PA on startup
	linht_ctrl_pa_enable_set(false);

	// Set to RF Switch to RX
	linht_ctrl_tx_rx_switch_set(false);

	fprintf(stderr, "SX1255 setup finished\n");

	// the gains above are the most sensitive step of the AGC
	rx_agc_init(&agc, agc_enabled(), lna_gain, pga_gain, atten_0, atten_1);
	rx_agc_reapply(&agc);

	// initialize text message database
	if (db_init(&msg_db, db_path) != 0)
	{
		fprintf(stderr, "Database initialization failed. Check permissions or path.\n");
	}

	// keyboard
	if (access(kbd_link, F_OK) == 0)
		kbd_path = kbd_link;
	if ((rval = kbd_init(&kbd, kbd_path)) != 0)
	{
		return rval;
	}

	// ZeroMQ and PMT
	zmq_ctx = zmq_ctx_new();

	// PTT control (SOT/EOT for the ZMQ proxy)
	zmq_ptt_pub = zmq_socket(zmq_ctx, ZMQ_PUB);

	if (zmq_bind(zmq_ptt_pub, ptt_ipc) != 0)
	{
		fprintf(stderr, "ZeroMQ: Error binding to Unix socket %s.\nExiting.\n", ptt_ipc);
		return -1;
	}

	// audx data _to_ GR flowgraph (SMS for the M17 Encoder etc.)
	zmq_fg_pub = zmq_socket(zmq_ctx, ZMQ_PUB);
	if (!zmq_fg_pub)
	{
		fprintf(stderr, "ZeroMQ: Error spawning a PUB socket.\nExiting.\n");
		return -1;
	}

	if (zmq_connect(zmq_fg_pub, aux_fg_in_ipc) != 0)
	{
		fprintf(stderr, "ZeroMQ: Cannot connect to %s.\nExiting.\n", aux_fg_in_ipc);
		return -1;
	}

	// aux data _from_ GR flowgraph
	zmq_sub = zmq_socket(zmq_ctx, ZMQ_SUB);
	if (!zmq_sub)
	{
		fprintf(stderr, "ZeroMQ: Error spawning a SUB socket.\nExiting.\n");
		return -1;
	}

	zmq_setsockopt(zmq_sub, ZMQ_SUBSCRIBE, "", 0);

	if (zmq_connect(zmq_sub, aux_fg_out_ipc) != 0)
	{
		fprintf(stderr, "ZeroMQ: Cannot connect to %s.\nExiting.\n", aux_fg_out_ipc);
		return -1;
	}

	pmt_len = string_to_pmt(sot_pmt, "SOT");
	string_to_pmt(eot_pmt, "EOT");

	// init Raylib
	fprintf(stderr, "Initializing Raylib...\n");
	if (!raylib_debug)
		SetTraceLogLevel(LOG_NONE);
	InitWindow(RES_X, RES_Y, "GUI test");
	SetWindowState(FLAG_VSYNC_HINT);

	fu_font = make_bitmap_font();
	customFont = LoadFontEx("/usr/share/linht/fonts/Ubuntu-Regular.ttf", 28, 0, 250);
	customFont10 = LoadFontEx("/usr/share/linht/fonts/UbuntuCondensed-Regular.ttf", 10, 0, 250);
	customFont12 = LoadFontEx("/usr/share/linht/fonts/UbuntuCondensed-Regular.ttf", 12, 0, 250);
	customFont14 = LoadFontEx("/usr/share/linht/fonts/Ubuntu-Regular.ttf", 14, 0, 250);
	customFont38 = LoadFontEx("/usr/share/linht/fonts/Ubuntu-Regular.ttf", 38, 0, 250);

	// load images
	load_gfx();

	// set FPS
	SetTargetFPS(15);

	// execute FG, TODO: the parameters are only OK for M17 FG
	fg_path = conf->channels.vfo_0.fg;
	fg_launcher = strstr(fg_path, "som_m17_ptt") && access(M17_LAUNCHER, X_OK) == 0;
	fprintf(stderr, "Executing the flowgraph (%s)\n", fg_path);

	snprintf(offs_str, sizeof(offs_str), "%.4f%+.4fj", conf->settings.rf.i_dc, conf->settings.rf.q_dc);
	snprintf(can_str, sizeof(can_str), "%d", conf->channels.vfo_0.extra.can);

	int fgo[2];
	fg_pipe(fgo);
	fg_pid = fork();
	if (fg_pid < 0)
	{
		perror("fork");
		fg_pid = 0; // never kill(-1, ...) at exit
	}
	else if (fg_pid == 0)
	{
		// child process: stdout and stderr to this program, see fg_poll()
		fg_child_out(fgo);

		prctl(PR_SET_PDEATHSIG, SIGTERM);
		fg_exec(fg_path);

		// if execp fails
		fprintf(stderr, "Failed to execute the flowgraph\n");
		exit(EXIT_FAILURE);
	}
	if (fg_pid > 0)
		fg_parent_out(fgo);

	// started from the MSG cell of the menu
	if (unlink(OPEN_MSG_FILE) == 0)
	{
		list_load();
		disp_state = DISP_LIST;
	}

	// ready!
	fprintf(stderr, "Ready! Awaiting commands...\n");

	// get time
	esc_start = time(NULL);

	// main loop
	while (!quit_sig && !WindowShouldClose())
	{
		// systemd stops gui_test when this stays away (WatchdogSec)
		static time_t wd_last;
		if (mono_s() != wd_last)
		{
			wd_last = mono_s();
			sd_notify(0, "WATCHDOG=1");
		}

		if (disp_state == DISP_WRITE && sms_tick(&sms, mono_ms()))
			redraw_req = 1;

		// a stuck PTT must not transmit forever. The next transmission needs
		// a new press, as a held key sends only autorepeat events.
		if (vfo_a_tx && mono_s() - tx_start >= TX_MAX_S)
		{
			tx_end();
			tx_limit_until = time(NULL) + 10;
			fprintf(stderr, "TX time limit (%d s)\n", TX_MAX_S);
		}

		// check if the flowgraph is still running
		fg_check();

		// poll for terminal events even if no redrawing is required
		PollInputEvents();

		// poll ZMQ (M17 messages etc.)
		zmq_pollitem_t items[] = {{zmq_sub, 0, ZMQ_POLLIN, 0}};

		int rc = zmq_poll(items, 1, 0); // timeout 0 = non-blocking
		if (rc > 0 && (items[0].revents & ZMQ_POLLIN))
		{
			// a full 821-byte SMS plus the other fields is about 900 bytes
			uint8_t buf[2048];
			int len = zmq_recv(zmq_sub, buf, sizeof(buf), 0);
			if (len > (int)sizeof(buf))
			{
				// zmq_recv() returns the full size but stored only sizeof(buf)
				fprintf(stderr, "Dropped a %d-byte message from the flowgraph (too long)\n", len);
			}
			else if (len > 0)
			{
				uint16_t type;
				getMsgData(msg.src, sizeof(msg.src), msg.dst, sizeof(msg.dst), &type,
						   msg.meta, msg.message, sizeof(msg.message), buf, (size_t)len);

				// save to the database and display the contents only if it's a packet
				if ((type & 1) == 0 && strlen(msg.message))
				{
					msg.timestamp = time(NULL);
					sprintf(msg.protocol, "M17");
					msg.read = 0; // unread until a client marks it read

					// dump to database
					fprintf(stderr, "Message from %s: %s\n", msg.src, msg.message);
					last_msg_id = 0;
					if (push_message(&msg) == 0 && msg_db)
						last_msg_id = (int)sqlite3_last_insert_rowid(msg_db);

					// prepare for display
					snprintf(last_msg.src, sizeof(last_msg.src), "%s", msg.src);
					snprintf(last_msg.dst, sizeof(last_msg.dst), "%s", msg.dst);
					snprintf(last_msg.text, sizeof(last_msg.text), "%s", msg.message);

					// clear the struct for a new message
					memset((uint8_t *)&msg, 0, sizeof(message_t));

					// blink
					// TODO: this is bad - blocking, fix it
					/*linht_ctrl_green_led_set(true);
					usleep(100e3);
					linht_ctrl_green_led_set(false);*/

					if (disp_state == DISP_LIST)
						list_load();
					else if (disp_state == DISP_VFO || disp_state == DISP_MSG)
					{
						disp_state = DISP_MSG;
						msg_back = DISP_VFO;
					}
					bl_wake(); // a message wakes the display
					redraw_req = 1;
				}

				// if it's a stream
				else if (type & 1)
				{
					// extract data
					snprintf(last_str.src, sizeof(last_str.src), "%s", msg.src);
					snprintf(last_str.dst, sizeof(last_str.dst), "%s", msg.dst);
					memcpy(&last_str.type, &type, sizeof(type));
					memcpy(last_str.meta, &msg.meta, sizeof(msg.meta));
					last_str_t = mono_s();
					bl_wake(); // a call wakes the display, as a message does
					redraw_req = 1;
				}
			}
		}

		// check keypad events, all pending ones, not just one per frame
		struct input_event ev;
		ssize_t n;
		while (read(kbd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) // non-blocking
		{
			if (ev.type != EV_KEY)
				continue;

			if (ev.value == KEY_PRESS)
			{
				// the first key only wakes the display, PTT also transmits
				if (bl_wake() && ev.code != KEY_P)
					continue;

				// the VFO screen: a frequency, as in linht-menu (MHz, * for
				// the point, kHz without one), ESC goes back to the menu
				if (disp_state == DISP_VFO && !vfo_a_tx && ev.code != KEY_P)
				{
					size_t fl = strlen(f_entry);
					int d = ev.code == KEY_0 ? 0 : (ev.code >= KEY_1 && ev.code <= KEY_9) ? ev.code - KEY_1 + 1 : -1;

					if (fl || d >= 0)
					{
						if (d >= 0 && fl < 10)
						{
							f_entry[fl] = (char)('0' + d);
							f_entry[fl + 1] = '\0';
						}
						else if (ev.code == KEY_KPASTERISK && !strchr(f_entry, '.') && fl < 10)
						{
							f_entry[fl] = '.';
							f_entry[fl + 1] = '\0';
						}
						else if (ev.code == KEY_LEFT)
							f_entry[fl - 1] = '\0';
						else if (ev.code == KEY_ESC)
							f_entry[0] = '\0';
						else if (ev.code == KEY_ENTER)
						{
							double mhz = atof(f_entry);
							if (!strchr(f_entry, '.') && mhz >= 1000) // typed in kHz
								mhz /= 1000.0;
							long long hz = llround(mhz * 1e6);
							if (hz >= 356000000LL && hz <= 511999969LL) // PLL lock, top of the register
							{
								int64_t split = (int64_t)vfo_a_tx_f - (int64_t)vfo_a_rx_f;
								vfo_a_rx_f = (uint32_t)hz;
								vfo_a_tx_f = (uint32_t)(hz + split);
								sx1255_set_rx_freq(vfo_a_rx_f * (1.0 + freq_corr * 1e-6));
								sx1255_set_tx_freq(vfo_a_tx_f * (1.0 + freq_corr * 1e-6));
								f_saved = false;
							}
							else
								f_note_until = time(NULL) + 2;
							f_entry[0] = '\0';
						}
						redraw_req = 1;
						continue;
					}
					if (ev.code == KEY_ESC)
					{
						quit_req = true;
						continue;
					}
				}

				if (ev.code == KEY_P)
				{
					if (disp_state == DISP_VFO)
					{
						sx1255_enable_rx(false);
						sx1255_pa_enable(true);
						linht_ctrl_tx_rx_switch_set(true); // TX
						linht_ctrl_pa_enable_set(true);	   // board PA last, after the switch
						linht_ctrl_red_led_set(true);
						zmq_send(zmq_ptt_pub, sot_pmt, pmt_len, 0); // notify the ZMQ proxy
						zmq_send(zmq_fg_pub, sot_pmt, pmt_len, 0);	// notify the GR flowgraph
						vfo_a_tx = true;
						tx_start = mono_s();
						tx_limit_until = 0;
						fprintf(stderr, "PTT pressed\n");
						redraw_req = 1;
					}
				}
				else if (ev.code == KEY_UP)
				{
					if (msg_key(ev.code))
						redraw_req = 1;
					else if (disp_state == DISP_VFO)
					{
						vfo_a_rx_f += 12500;
						vfo_a_tx_f += 12500;
						f_saved = false;
						sx1255_set_rx_freq(vfo_a_rx_f * (1.0 + freq_corr * 1e-6));
						sx1255_set_tx_freq(vfo_a_tx_f * (1.0 + freq_corr * 1e-6));
						redraw_req = 1;
					}
				}
				else if (ev.code == KEY_DOWN)
				{
					if (msg_key(ev.code))
						redraw_req = 1;
					else if (disp_state == DISP_VFO)
					{
						vfo_a_rx_f -= 12500;
						vfo_a_tx_f -= 12500;
						f_saved = false;
						sx1255_set_rx_freq(vfo_a_rx_f * (1.0 + freq_corr * 1e-6));
						sx1255_set_tx_freq(vfo_a_tx_f * (1.0 + freq_corr * 1e-6));
						redraw_req = 1;
					}
				}
				else if (ev.code == KEY_LEFT)
				{
					if (msg_key(ev.code))
						redraw_req = 1;
				}
				else if (ev.code == KEY_RIGHT)
				{
					if (msg_key(ev.code))
						redraw_req = 1;
				}
				else if (ev.code == KEY_ESC)
				{
					esc_start = time(NULL);
					esc_pressed = true;

					if (disp_state == DISP_MSG)
					{
						disp_state = msg_back;
						if (disp_state == DISP_LIST)
							list_load();
					}
					else if (disp_state == DISP_LIST)
						disp_state = DISP_VFO;
					else if (disp_state == DISP_WRITE && write_target != W_SMS)
					{
						// an address or META text: not taken
						sms_init(&sms);
						write_target = W_SMS;
						disp_state = DISP_SET;
					}
					else if (disp_state == DISP_WRITE)
					{
						// the draft is kept
						sms_commit(&sms);
						disp_state = DISP_LIST;
					}
					else if (disp_state == DISP_SET)
						set_close();
					else if (disp_state == DISP_CONFIRM)
						disp_state = DISP_WRITE;
					else if (disp_state == DISP_DELETE)
						disp_state = del_back;
					redraw_req = 1;
				}
				else if (!vfo_a_tx && msg_key(ev.code))
				{
					redraw_req = 1;
				}
				else
				{
					;
				}

				// remember last pressed keys
				for (uint8_t i = 0; i < arrlen(last_pressed) - 1; i++)
					last_pressed[i] = last_pressed[i + 1];
				last_pressed[arrlen(last_pressed) - 1] = ev.code;

				// check against a secret combination :)
				if (memcmp(&last_pressed[arrlen(last_pressed) - arrlen(key_seq_1)], key_seq_1, sizeof(key_seq_1)) == 0)
				{
					fprintf(stderr, "Shutting down now.\n");
					system("shutdown now");
					return 0;
				}
			}
			else if (ev.value == KEY_RELEASE) // autorepeat (2) is ignored
			{
				if (ev.code == KEY_P)
				{
					// a message may have changed the screen during TX
					if (vfo_a_tx || disp_state == DISP_VFO)
					{
						tx_end();
						fprintf(stderr, "PTT released\n");
					}
				}
				else if (ev.code == KEY_ESC)
				{
					esc_pressed = false;
				}
				else
				{
					;
				}
			}
		}

		// check if ESC button has been pressed for at least 5 seconds
		if (quit_req || (esc_pressed && time(NULL) - esc_start >= 5))
			break;

		// receive AGC, still during the own transmission
		rx_agc_hold(&agc, vfo_a_tx);
		rx_agc_poll(&agc);

		// the decoder's frames: the call display
		fg_poll();

		// display and keypad dark after the timeout without a key
		if (bl_state == 1 && bl_timeout > 0 && mono_s() - bl_last >= bl_timeout)
		{
			lcd_backlight(false);
			bl_state = 2;
		}

		//'gnss' icon
		if (gnss_display == 1 && gnss_display_last == 0)
		{
			gnss_display_last = 1;
			redraw_req = 1;
		}
		else if (gnss_display == 0 && gnss_display_last == 1)
		{
			gnss_display_last = 0;
			redraw_req = 1;
		}

		// less critical checks
		char buf[16] = {0};
		if (cnt % 20 == 0)
		{
			// volume knob position
			lseek(knob_fd, 0, SEEK_SET);
			n = read(knob_fd, buf, sizeof(buf) - 1);

			if (n > 0)
			{
				buf[n] = 0;
				int value = atoi(buf);
				uint8_t tmp = (uint8_t)(255.0f * value / 3000.0f); // 3000 is slightly more than maximum
				if (abs(knob_pos - tmp) > 5)					   // reduce wiggle
				{
					knob_pos = tmp;
					vol_until = time(NULL) + 2;
					redraw_req = 1;
				}
			}
		}

		// occasional checks - current time and battery voltage
		if (cnt % 200 == 0)
		{
			// battery voltage display (-2: no new value, keep the last one)
			int batt_mv = batt_read_mv();

			if (batt_mv >= 0)
			{
				snprintf(bv, sizeof(bv), "%d.%dV", batt_mv / 1000, (batt_mv % 1000) / 100);

				if (batt_mv >= 7400)
					bv_col = GREEN;
				else if (batt_mv >= 7000)
					bv_col = ORANGE;
				else
					bv_col = RED;
			}
			else if (batt_mv == -1)
			{
				snprintf(bv, sizeof(bv), "?.?V");
				bv_col = RED;
			}

			if (strcmp(bv, bv_last))
			{
				strcpy(bv_last, bv);
				redraw_req = 1;
			}

			// state of charge (linht-chargerd) and GNSS (linht-gnssd) for the header
			int soc = batt_soc_read();
			if (soc != batt_soc)
			{
				batt_soc = soc;
				redraw_req = 1;
			}
			int gs = gnss_state_read();
			if (gs != gnss_state)
			{
				gnss_state = gs;
				redraw_req = 1;
			}
			// the age of the last station heard, and the end of the volume hint
			if (last_str.src[0] || vol_until || tx_limit_until)
				redraw_req = 1;
			if (vol_until && time(NULL) >= vol_until)
				vol_until = 0;
			if (tx_limit_until && time(NULL) >= tx_limit_until)
				tx_limit_until = 0;

			// battery icon (state of charge from linht-chargerd)
			batt_icon = batt_icon_for(soc);
			if (batt_icon != batt_icon_last)
			{
				batt_icon_last = batt_icon;
				redraw_req = 1;
			}

			// time display
			t = time(NULL);
			localtime_r(&t, &time_info);
			snprintf(time_s, sizeof(time_s), "%02d:%02d", time_info.tm_hour, time_info.tm_min);
			if (strcmp(time_s, time_s_last))
			{
				strcpy(time_s_last, time_s);
				redraw_req = 1;
			}
		}

		if (redraw_req)
		{
			BeginDrawing();

			ClearBackground(C_BG);
			if (disp_state == DISP_VFO)
				fu_draw_vfo(vfo_a_tx ? vfo_a_tx_f : vfo_a_rx_f, vfo_a_tx);
			else if (disp_state == DISP_MSG)
				displayMessage(last_msg.src, last_msg.dst, last_msg.text);
			else if (disp_state == DISP_LIST)
				fu_draw_list();
			else if (disp_state == DISP_WRITE)
				fu_draw_write();
			else if (disp_state == DISP_CONFIRM)
				fu_draw_confirm();
			else if (disp_state == DISP_DELETE)
				fu_draw_delete();
			else if (disp_state == DISP_SET)
				fu_draw_set();

			EndDrawing();
			// the backlight comes on after the first frame, so the change from
			// linht-menu shows black, not the white of the idle panel
			if (bl_state == 0)
			{
				lcd_backlight(true);
				bl_state = 1;
				bl_last = mono_s();
			}

			redraw_req = 0;
		}

		// frame counter
		cnt++;
		cnt %= 5 * 200;

		// reduce CPU congestion
		usleep(5e3);
	}

	// the frequency of the VFO, typed or stepped: kept for the next start
	if (!f_saved)
	{
		char v[16];
		snprintf(v, sizeof(v), "%u", vfo_a_rx_f);
		settings_set("rx_freq", v);
		snprintf(v, sizeof(v), "%u", vfo_a_tx_f);
		settings_set("tx_freq", v);
	}

	// cleanup
	// transmitter off first, whatever made us leave the loop
	linht_ctrl_pa_enable_set(false);
	sx1255_pa_enable(false);
	linht_ctrl_tx_rx_switch_set(false); // RX
	linht_ctrl_red_led_set(false);

	fprintf(stderr, "Exit code caught. Cleaning up...\n");
	for (uint8_t i = 0; i < IMG_COUNT; i++)
	UnloadTexture(texture[i]);
	UnloadFont(customFont);
	UnloadFont(customFont10);
	UnloadFont(customFont12);
	UnloadFont(customFont38);
	UnloadFont(customFont14);
	kbd_cleanup(kbd);
	if (chg_fd >= 0)
		close(chg_fd);
	if (sys_bus)
		sd_bus_flush_close_unref(sys_bus);
	sx1255_cleanup();

	linht_ctrl_atten_cleanup(); // Cleanup attenuator control
	linht_ctrl_pa_enable_set(false); // Disable PA
	linht_ctrl_tx_rx_switch_set(false); // RX
	
	if (fg_pid > 0)
	{
		kill(fg_pid, SIGTERM); // kill FG
		waitpid(fg_pid, NULL, 0);
	}

	// zmq_ctx_destroy() waits for every open socket, and for unsent
	// messages unless the linger time is 0
	int linger = 0;
	zmq_setsockopt(zmq_ptt_pub, ZMQ_LINGER, &linger, sizeof(linger));
	zmq_setsockopt(zmq_fg_pub, ZMQ_LINGER, &linger, sizeof(linger));
	zmq_setsockopt(zmq_sub, ZMQ_LINGER, &linger, sizeof(linger));
	zmq_unbind(zmq_ptt_pub, ptt_ipc);
	zmq_close(zmq_ptt_pub);
	zmq_close(zmq_fg_pub);
	zmq_close(zmq_sub);
	zmq_ctx_destroy(zmq_ctx);
	cyaml_free(&cfg, &config_schema, conf, 0);
	db_cleanup();
	// dark before the display is released, the next program lights it
	lcd_backlight(false);
	CloseWindow();
	fprintf(stderr, "Cleanup done. Exiting.\n");

	// end by the signal: systemd then sees a stop, not an exit by the user
	if (quit_sig)
	{
		signal(quit_sig, SIG_DFL);
		raise(quit_sig);
	}

	return 0;
}
