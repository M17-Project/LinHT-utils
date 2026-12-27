# linht-sonde

Receives Vaisala RS41 radiosondes (weather balloons, 400 to 406 MHz) on the
LinHT, in C: ALSA and the SX1255 at 125 kS/s, decimated to 25 kS/s first,
then the CAL corrections and the receive AGC of the other modes. Receive
only, the transmitter stays off. linht-menu runs it as the mode RS41 of the
RADIO list. The protocol is on stdin and stdout, see the top of
`linht-sonde.c`. About 4 % of one A55 core (measured 2026-12-27).

- `rs41.c`: descrambling, Reed-Solomon RS(255,231) correction, the block
  CRCs, the status block (serial number, frame number, battery) and the GPS
  blocks (position in WGS84, speed north, east and up, satellites, GPS
  time). PTU (pressure, temperature, humidity) needs the calibration data
  the sonde sends over 51 frames: not decoded yet.
- `rs41_dem.c`: GFSK demodulator at any sample rate, the sync word searched
  at every sample, timing, polarity and frequency offset from it.
- `test_rs41.c` (`make test`): frames in the layout of a real RS41 with a
  made-up serial number and position, Reed-Solomon errors, a damaged block,
  and the demodulator with frequency offset, clock error, both polarities
  and noise.

The frame format follows rs1729's rs41mod.c (github.com/rs1729/RS) and
SDRangel's radiosonde decoder by Jon Beniston, both GPL-3.0. The code here
is written anew.

Checked: rs1729's rs41mod decodes frames built by `test_rs41.c` completely.
Not yet: a real sonde received with it.
