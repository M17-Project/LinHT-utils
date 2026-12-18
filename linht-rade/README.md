# linht-rade

[RADE V2](https://github.com/freedv/rade_c), the neural speech modem of
FreeDV, on the LinHT. **Transmit only for now.** `linht-menu` starts it as the
mode RADE V2 in RADIO, commands come on stdin, events go to stdout
(`linht-rade -h`).

Microphone, 80 Hz high pass, level control, speech features and modem of
librade, resampling to 125 kHz, drift correction, then the same calibrated DPD,
IQ and LO correction as SSB. Average power is 3.5 dB below the peak, the
levels are those of SSB (2.5 W PEP at most).

- **Frequency**: the dial of an SSB radio in USB, as for every FreeDV station.
  The signal is 1.1 to 1.9 kHz above it.
- **Carrier**: the SX1255 is tuned to the middle of the signal, 1.5 kHz above
  the dial, and the samples are shifted down by as much. What is left of its
  LO (35 to 45 dB below the signal) is inside the signal then, not a carrier on
  the dial frequency. The PA is on only while corrected samples run.
- **Callsign**: not sent. RADE V2 has a data channel of 25 bit/s, but the
  format FreeDV puts into it is not published yet. Say your callsign.
- **Limit**: 180 s for one transmission, 420 to 450 MHz.

## Drift

While it transmits the crystal of the SX1255 warms up and the frequency moves,
by 50 Hz (0.1 W) to 90 Hz (1 W) in 30 s, differently after each pause. A RADE
receiver takes a constant offset of 20 Hz, but follows only about 5 Hz of
change. Without a correction the speech comes out badly.

`drift.h` measures the drift while transmitting: the clock of the I2S comes
from the same crystal, and the SAI of the i.MX93 counts it against the crystal
of the processor. A Kalman filter takes out the slow drift of that second
crystal, and the signal is shifted by the rest.

On the air at 434.6 MHz (2026-12-18, RTL-SDR, five transmissions of 15 and
30 s at 0.1 to 1 W) 5 to 13 Hz were left after the first second. Received
without any repair, the error of the decoded features was 0.51 to 0.73 in four
of them and 1.05 in the first one, right after a compiler run had heated the
processor. 0.34 to 0.61 is possible, 1.05 to 1.40 is the result without the
correction.

The start values and time constants are from **one radio at room temperature**,
others may need their own. `-D` switches the correction off.

## Test without a radio

    linht-rade -T speech.wav:out.iq

takes a WAV (48 kHz, 16 bit, mono) and writes I/Q (int32, 125 kHz).
`-a speech.wav` takes the WAV as the microphone, for a test on the air.
