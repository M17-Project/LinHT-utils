#!/bin/sh
# tetra-rx.sh: TETRA downlink receiver chain, started by linht-menu.
# som_tetra (SX1255, filter, 36 kS/s) -> UDP 127.0.0.1:42001 -> tetra_demod
# -> tetra_rx (events to events.log, speech frames) -> linht-acelp-play
# -> aplay on the speaker. linht-menu stops the whole process group.
D=/run/linht-menu/tetra
rm -rf "$D"
mkdir -p "$D"
mkfifo "$D/iq" "$D/bits" "$D/speech"

linht-acelp-play "$D/speech" | aplay -q -D plughw:AUDIO -t raw -f S16_LE -r 8000 -c 1 &
stdbuf -oL tetra_rx -t dibit -s "$D/speech" "$D/bits" > "$D/events.log" 2>&1 &
tetra_demod -q -t cf32 -r 36000 -o dibit "$D/iq" "$D/bits" > "$D/demod.log" 2>&1 &
socat -u UDP4-RECV:42001 - > "$D/iq" 2> "$D/socat.log" &
exec python3 /usr/share/linht/grc/som_tetra.py -d hw:SX1255
