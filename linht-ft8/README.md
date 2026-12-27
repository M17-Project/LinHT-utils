# linht-ft8

Receives FT8, FT4 and WSPR on the LinHT, in C: ALSA and the SX1255 at 125 kS/s,
tuned 10 kHz below the dial frequency (its DC and IQ image stay out of the
audio), the CAL corrections and the receive AGC of the other modes, a USB
demodulator to 12.5 kS/s audio, the slots from the system clock, kgoba's
[ft8_lib](https://github.com/kgoba/ft8_lib) (MIT, submodule `ft8_lib`) and
WSJT-X's wsprd in Guenael Jouchet's library form
[rtlsdr-wsprd](https://github.com/Guenael/rtlsdr-wsprd) (GPL-3.0, submodule
`rtlsdr-wsprd`, only its `wsprd/` is compiled, needs fftw). Receive only,
the transmitter stays off. linht-menu runs it as the mode FT8 of the RADIO
list, `*` steps through FT8, FT4 and WSPR (the frequency stays: WSPR on
70 cm is 432.300 MHz). The protocol is on stdin and stdout, see the top of
`linht-ft8.c`. About 4 % of one A55 core with the decoding, FT8 and WSPR
(measured 2026-12-27).

- `usb.c`: the band 200 to 3000 Hz shifted to 0 Hz, decimated in two steps
  (125 -> 25 -> 12.5 kS/s) and shifted back, the real part is the upper
  sideband.
- `ftx_rx.c`: the 15 s (FT8) or 7.5 s (FT4) slots, the waterfall of each,
  near its end a snapshot that a thread of its own decodes. A slot joined
  later than 0.2 s after its start is not decoded.
- `wspr_rx.c`: the WSPR band from the complex 12.5 kS/s of `usb.c`, low
  passed and decimated to 1250 S/s, interpolated to the 375 S/s of wsprd,
  the 2-minute slots from even minutes, a snapshot at 116 s. DT as WSJT-X
  shows it (0 for a transmission that starts 1 s after the minute).
- `test_wspr.c` (`make test`): two WSPR messages built with wsprd's encoder
  at -20 dB in 2500 Hz, a slot joined late.
- `test_ft8.c` (`make test`): FT8 and FT4 messages as USB signals at
  125 kS/s with noise and a strong carrier in the lower sideband, a weak
  signal (-15 dB in 2500 Hz), a slot joined late.

The SNR is ft8_lib's rough estimate from the sync score. The clock must be
right (GNSS or network time in Setup): FT8 allows about +-1 s.

Not yet: real signals on the air, transmitting.
