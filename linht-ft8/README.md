# linht-ft8

Receives FT8 and FT4 on the LinHT, in C: ALSA and the SX1255 at 125 kS/s,
tuned 10 kHz below the dial frequency (its DC and IQ image stay out of the
audio), the CAL corrections and the receive AGC of the other modes, a USB
demodulator to 12.5 kS/s audio, the slots from the system clock and kgoba's
[ft8_lib](https://github.com/kgoba/ft8_lib) (MIT, submodule `ft8_lib`).
Receive only, the transmitter stays off. linht-menu runs it as the mode FT8
of the RADIO list, `*` switches between FT8 and FT4. The protocol is on
stdin and stdout, see the top of `linht-ft8.c`. About 4 % of one A55 core
with the decoding (measured 2026-12-27).

- `usb.c`: the band 200 to 3000 Hz shifted to 0 Hz, decimated in two steps
  (125 -> 25 -> 12.5 kS/s) and shifted back, the real part is the upper
  sideband.
- `ftx_rx.c`: the 15 s (FT8) or 7.5 s (FT4) slots, the waterfall of each,
  near its end a snapshot that a thread of its own decodes. A slot joined
  later than 0.2 s after its start is not decoded.
- `test_ft8.c` (`make test`): FT8 and FT4 messages as USB signals at
  125 kS/s with noise and a strong carrier in the lower sideband, a weak
  signal (-15 dB in 2500 Hz), a slot joined late.

The SNR is ft8_lib's rough estimate from the sync score. The clock must be
right (GNSS or network time in Setup): FT8 allows about +-1 s.

Not yet: WSPR, real signals on the air, transmitting.
