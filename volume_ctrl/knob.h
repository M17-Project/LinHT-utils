/* SPDX-License-Identifier: GPL-3.0-or-later */
/* knob.h: the volume knob, its ADC and its taper (see linht-volume-ctrl.c).
 * For the volume service and for the bar of linht-menu. */
#ifndef LINHT_KNOB_H
#define LINHT_KNOB_H

#define KNOB "/sys/bus/iio/devices/iio:device0/in_voltage0_raw"

/* ADC counts at 0, 10, ... 100 % of the rotation, the top lowered from 2915
 * to 2880 so that it stays reachable on any unit */
static const int knob_taper[] = { 8, 106, 195, 283, 356, 429, 586, 1166, 1710, 2295, 2880 };
#define KNOB_TAPER_N (int)(sizeof(knob_taper) / sizeof(knob_taper[0]))

/* 0 to 1 of the rotation */
static inline double knob_angle(int raw)
{
    if (raw <= knob_taper[0])
        return 0;
    if (raw >= knob_taper[KNOB_TAPER_N - 1])
        return 1;
    for (int i = 0; i < KNOB_TAPER_N - 1; i++)
        if (raw < knob_taper[i + 1])
            return (i + (double)(raw - knob_taper[i]) / (knob_taper[i + 1] - knob_taper[i])) / (KNOB_TAPER_N - 1);
    return 1;
}

#endif
