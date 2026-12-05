#!/bin/sh
# LinHT volume control: map the panel knob onto the TLV320AIC3100 speaker path.
#
# HARDWARE
#   knob wiper -> imx93-adc in_voltage0, 12 bit, 0.4394 mV/LSB (0..1.8 V).
#   Measured travel 0..2955 counts. gui_test reads the same channel for its
#   on-screen volume indicator, so keep them consistent.
#   The pot has an audio (log) taper: half the rotation gives only 15 % of
#   the voltage. Measured 2026-12-05 with an even turn, ADC counts at 0, 10,
#   ... 100 % of the rotation: 8 106 195 283 356 429 586 1166 1710 2295 2915.
#   The reading is turned back into the angle through this table, and the
#   level in dB follows the angle evenly.
#
# CODEC
#   'Speaker Analog'  0..127, a uniform 0.5 dB/step fader:
#                     dB = (value - 127) * 0.5   -> 127 = 0 dB, 0 = -63.5 dB
#   'Speaker Driver'  0..3 = +6 / +12 / +18 / +24 dB class-D gain
#   Net output = Speaker Analog + Speaker Driver.
#
# LEVELS measured on hardware and confirmed by ear:
#   -13.0 dB (analog  89, driver 0) comfortable listening level, the default
#   +24 dB (analog 127, driver 3), the top of the hardware: clean with
#   speech peaking at 0 dBFS (Codec2 sample ve9qrp, 2026-12-05, on USB power
#   with a full battery). An older note said +18 dB and above distort, that
#   was not with speech. To check: the top on a nearly empty battery.
#   Below -24 dB speech is hardly heard: the fade starts at -45 dB just
#   above the silent bottom, reaches -24 dB at 15 % of the rotation and goes
#   on evenly to the top (a jump from silence to -24 dB was too loud in FM).
#
# WHY THE DRIVER IS KEPT LOW
#   The analog fader sits before the class-D driver, so driver gain amplifies
#   the output stage's own noise. Attenuating early and amplifying late is the
#   noisier arrangement, so for any requested level this picks the lowest
#   driver gain that can still reach it; the driver only steps up once the
#   analog fader has run out of range.
#
# THE BOTTOM OF THE KNOB SWITCHES THE CLASS-D DRIVER OFF, NOTHING ELSE
#   Fully attenuated, the class-D stage still hissed faintly. Powering the
#   whole output path down costs about 10 dB on the microphone noise floor,
#   because DAPM then drops the codec's bias (measured: ADC speech-band floor
#   -56 dBFS with the output mixer powered, -47 dBFS without). Switching off
#   only 'Speaker Driver' does not: the floor was -57.9 dBFS with the driver
#   off and on alike (2026-12-05). So the bottom 3 % of the travel switches
#   the driver off and leaves the rest of the path alone.

set -u

CARD=AUDIO
KNOB=/sys/bus/iio/devices/iio:device0/in_voltage0_raw

SILENT_FRAC=0.03      # bottom 3% of travel = fully attenuated
DB_MIN=-45.0          # quietest level in the fade, just above the silent bottom
DB_KNEE=-24.0         # at KNEE_FRAC of the rotation
KNEE_FRAC=0.15
DB_MAX=24.0           # the top of the hardware, clean with speech
POLL=0.2

[ -r "$KNOB" ] || { echo "volume_ctrl: cannot read $KNOB" >&2; exit 1; }
amixer -c "$CARD" sget 'Speaker Analog' >/dev/null 2>&1 || {
    echo "volume_ctrl: no 'Speaker Analog' control on card '$CARD'" >&2
    exit 1
}

last_analog=-1
last_driver=-1
last_sw=

while :; do
    raw=$(cat "$KNOB" 2>/dev/null) || raw=''
    case "$raw" in ''|*[!0-9]*) sleep "$POLL"; continue ;; esac

    out=$(awk -v raw="$raw" \
              -v sf="$SILENT_FRAC" -v dmin="$DB_MIN" -v dmax="$DB_MAX" \
              -v dk="$DB_KNEE" -v kf="$KNEE_FRAC" '
        BEGIN {
            # the angle (0..1) from the reading, through the taper table, its
            # top lowered to 2880 so that the end stays reachable on any unit
            n = split("8 106 195 283 356 429 586 1166 1710 2295 2880", t, " ")
            if (raw <= t[1]) p = 0
            else if (raw >= t[n]) p = 1
            else for (i = 1; i < n; i++)
                if (raw < t[i + 1]) {
                    p = (i - 1 + (raw - t[i]) / (t[i + 1] - t[i])) / (n - 1)
                    break
                }

            if (p < sf) { print 0, 0, "off"; exit }   # the class-D driver off

            if (p < kf) db = dmin + (p - sf) / (kf - sf) * (dk - dmin)
            else        db = dk + (p - kf) / (1 - kf) * (dmax - dk)

            if      (db <=  6) drv = 0                # lowest class-D gain that
            else if (db <= 12) drv = 1                # can reach this level
            else if (db <= 18) drv = 2
            else               drv = 3
            drv_db = 6 + 6 * drv

            analog = int(127 + (db - drv_db) * 2 + 0.5)
            if (analog < 0)   analog = 0
            if (analog > 127) analog = 127
            print drv, analog, "on"
        }')
    [ -n "$out" ] || { sleep "$POLL"; continue; }
    set -- $out
    driver=${1:-}
    analog=${2:-}
    sw=${3:-}
    case "$driver$analog" in ''|*[!0-9]*) sleep "$POLL"; continue ;; esac

    # The bottom: the driver off, the levels stay as they are
    if [ "$sw" = off ]; then
        if [ "$last_sw" != off ]; then
            amixer -q -c "$CARD" sset 'Speaker Driver' off
            last_sw=off
        fi
        sleep "$POLL"
        continue
    fi

    # Apply whichever change reduces gain first, so crossing a driver boundary
    # never produces a momentary jump in level.
    if [ "$driver" -lt "$last_driver" ]; then
        amixer -q -c "$CARD" sset 'Speaker Driver' "$driver"
        last_driver=$driver
    fi
    if [ "$analog" -ne "$last_analog" ]; then
        amixer -q -c "$CARD" sset 'Speaker Analog' "$analog"
        last_analog=$analog
    fi
    if [ "$driver" -ne "$last_driver" ]; then
        amixer -q -c "$CARD" sset 'Speaker Driver' "$driver"
        last_driver=$driver
    fi
    # Back from the bottom: on once the levels are set
    if [ "$last_sw" != on ]; then
        amixer -q -c "$CARD" sset 'Speaker Driver' on
        last_sw=on
    fi

    sleep "$POLL"
done
