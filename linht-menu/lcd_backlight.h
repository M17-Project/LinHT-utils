/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * lcd_backlight.h: the LCD backlight of the LinHT, on or off.
 *
 * LCD_PWM is channel 3 of the PWM of TPM3 (424e0000.pwm), duty 0 off and
 * duty = period full brightness, as in the FART field UI (backlight.h).
 * The pwmchip is found by its device, because its number depends on the
 * kernel. With the PWM never written the backlight is fully on.
 *
 * Used by linht-menu and gui_test: each switches the backlight off before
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
#define LCD_BL_CH 3
#define LCD_BL_PERIOD_NS 50000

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

static inline int lcd_backlight(bool on)
{
	static char chip[PATH_MAX];
	char pwm[PATH_MAX + 8], link[PATH_MAX], path[PATH_MAX];
	struct stat sb;

	if (!chip[0]) {
		DIR *d = opendir(LCD_BL_CLASS);
		struct dirent *e;

		if (!d)
			return -1;
		while ((e = readdir(d))) {
			if (strncmp(e->d_name, "pwmchip", 7))
				continue;
			snprintf(path, sizeof(path), LCD_BL_CLASS "/%s", e->d_name);
			ssize_t n = readlink(path, link, sizeof(link) - 1);
			if (n > 0) {
				link[n] = '\0';
				if (strstr(link, "/" LCD_BL_DEV "/")) {
					snprintf(chip, sizeof(chip), "%s", path);
					break;
				}
			}
		}
		closedir(d);
		if (!chip[0])
			return -1;
	}
	snprintf(pwm, sizeof(pwm), "%s/pwm%d", chip, LCD_BL_CH);
	if (stat(pwm, &sb) != 0 &&
	    (lcd_bl_put(chip, "export", LCD_BL_CH) != 0 || stat(pwm, &sb) != 0))
		return -1;
	/* the period first: the duty may not exceed it */
	if (lcd_bl_put(pwm, "period", LCD_BL_PERIOD_NS) != 0 ||
	    lcd_bl_put(pwm, "duty_cycle", on ? LCD_BL_PERIOD_NS : 0) != 0 ||
	    lcd_bl_put(pwm, "enable", 1) != 0)
		return -1;
	return 0;
}

#endif
