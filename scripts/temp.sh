#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

echo "scale=2; $(< /sys/class/thermal/thermal_zone0/temp) / 1000" | bc -l
