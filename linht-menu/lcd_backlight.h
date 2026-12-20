/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * lcd_backlight.h: the LCD and keypad backlights of the LinHT, on or off
 * together.
 *
 * LCD_PWM is channel 3 of the PWM of TPM3 (424e0000.pwm), KBD_PWM channel 3
 * of TPM4 (424f0000.pwm). Duty 0 is off and duty = period full brightness,
 * as in the FART field UI (backlight.h). A pwmchip is found by its device,
 * because its number depends on the kernel. With the PWM never written
 * both backlights are fully on.
 *
 * The keypad follows the display, with the brightness of the keyboard
 * section of settings.yaml (kbd_backlight_config, 0 to 255, or off). The
 * display has the brightness of the display section (lcd_backlight_config,
 * 16 to 255: never so dark that it looks off).
 *
 * Used by linht-menu and linht-doom: each switches the backlight off before
 * it releases the display and on after its first frame, so the change
 * between them shows black instead of the white of the idle panel.
 */
#ifndef LINHT_LCD_BACKLIGHT_H
#define LINHT_LCD_BACKLIGHT_H

#include <dirent.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define LCD_BL_CLASS "/sys/class/pwm"
#define LCD_BL_DEV "424e0000.pwm"
#define KBD_BL_DEV "424f0000.pwm"
#define LCD_BL_CH 3
#define LCD_BL_PERIOD_NS 50000

static int kbd_bl_level = 255; /* 0 to 255 when the display is on */
static int lcd_bl_level = 255; /* 16 to 255 */

static int lcd_bl_put(const char *dir, const char *file, long v)
{
	char p[PATH_MAX];
	FILE *f;

	snprintf(p, sizeof(p), "%s/%s", dir, file);
	f = fopen(p, "w");
	if (!f)
		return -1;
	int ok = fprintf(f, "%ld\n", v) > 0;
	return (fclose(f) == 0 && ok) ? 0 : -1;
}

/* the pwmchip directory of a PWM device, found once */
static inline int bl_chip(const char *dev, char *chip, size_t n)
{
	char link[PATH_MAX], path[PATH_MAX];

	if (chip[0])
		return 0;
	DIR *d = opendir(LCD_BL_CLASS);
	struct dirent *e;

	if (!d)
		return -1;
	while ((e = readdir(d))) {
		if (strncmp(e->d_name, "pwmchip", 7))
			continue;
		snprintf(path, sizeof(path), LCD_BL_CLASS "/%s", e->d_name);
		ssize_t k = readlink(path, link, sizeof(link) - 1);
		if (k > 0) {
			link[k] = '\0';
			char want[64];
			snprintf(want, sizeof(want), "/%s/", dev);
			if (strstr(link, want)) {
				snprintf(chip, n, "%s", path);
				break;
			}
		}
	}
	closedir(d);
	return chip[0] ? 0 : -1;
}

/* channel LCD_BL_CH of the chip: exported, period, duty, enabled */
static inline int bl_set(const char *chip, long duty)
{
	char pwm[PATH_MAX + 8];
	struct stat sb;

	snprintf(pwm, sizeof(pwm), "%s/pwm%d", chip, LCD_BL_CH);
	if (stat(pwm, &sb) != 0 &&
	    (lcd_bl_put(chip, "export", LCD_BL_CH) != 0 || stat(pwm, &sb) != 0))
		return -1;
	/*
	 * The kernel refuses any state with the duty above the period. The
	 * duty first, while the old period still holds it (a PWM that U-Boot
	 * left running has a period a little over LCD_BL_PERIOD_NS, at full
	 * duty), then the period, then the duty again for a period that was
	 * shorter than it. The first write may fail.
	 */
	lcd_bl_put(pwm, "duty_cycle", duty);
	if (lcd_bl_put(pwm, "period", LCD_BL_PERIOD_NS) != 0 ||
	    lcd_bl_put(pwm, "duty_cycle", duty) != 0 ||
	    lcd_bl_put(pwm, "enable", 1) != 0)
		return -1;
	return 0;
}

/* keyboard section of settings.yaml: backlight on and its brightness */
static inline void kbd_backlight_config(bool enabled, int brightness)
{
	kbd_bl_level = !enabled ? 0 : brightness < 0 ? 0 : brightness > 255 ? 255 : brightness;
}

/* display section of settings.yaml: its brightness */
static inline void lcd_backlight_config(int brightness)
{
	lcd_bl_level = brightness < 16 ? 16 : brightness > 255 ? 255 : brightness;
}

/* both backlights; the result is the display's */
static inline int lcd_backlight(bool on)
{
	static char lcd[PATH_MAX], kbd[PATH_MAX];
	int r = -1;

	if (bl_chip(LCD_BL_DEV, lcd, sizeof(lcd)) == 0)
		r = bl_set(lcd, on ? (long)LCD_BL_PERIOD_NS * lcd_bl_level / 255 : 0);
	if (bl_chip(KBD_BL_DEV, kbd, sizeof(kbd)) == 0)
		bl_set(kbd, on ? (long)LCD_BL_PERIOD_NS * kbd_bl_level / 255 : 0);
	return r;
}

#endif
