# linht-rade

[RADE V2](https://github.com/freedv/rade_c), the neural speech modem of
FreeDV, on the LinHT, receive and transmit. `linht-menu` starts it as the
mode RADE2 in RADIO, commands come on stdin, events go to stdout
(`linht-rade -h`).

Transmit: microphone, 80 Hz high pass, level control, speech features and modem of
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

## Receive

I/Q at 125 kHz with the AGC of the other modes, 8 kHz, the search for a signal
(`rxafc.h`), modem and speech synthesis of librade, speaker. Waiting takes 3 to
4 % of one core, receiving about 40 %.

librade alone locks only within 31 Hz (0.07 ppm at 434 MHz) and loses a signal
that drifts. `rxafc.h` in front of it searches 500 Hz to both sides and follows
the drift, the speech comes 0.2 s later for it. Simulated with the drift of a
LinHT at 1 W (90 Hz in 30 s), error of the decoded features:

| | librade alone | with rxafc.h |
|---|---|---|
| 20 dB SNR (3 kHz), no drift | 0.22 | 0.22 |
| 20 dB, drift | signal lost | 0.22 |
| 3 dB, drift, 250 Hz off | - | 0.31 |
| -4 dB, drift, 260 Hz off | - | 0.49 |

The speech starts 0.5 to 0.8 s after the transmission, 0.2 to 0.7 s of its
start are not heard. Noise, tones, SSB and FM speech do not open it. Not tested
on the air yet.

## Drift

While it transmits the crystal of the SX1255 warms up and the frequency moves,
by 50 Hz (0.1 W) to 90 Hz (1 W) in 30 s, differently after each pause. A RADE
receiver takes a constant offset of 20 Hz, but follows only about 5 Hz of
change. Without a correction the speech comes out badly.

`drift.h` measures the drift while transmitting: the clock of the I2S comes
from the same crystal, and the SAI of the i.MX93 counts it against the crystal
of the processor. A Kalman filter takes out the slow drift of that second
crystal, and the signal is shifted by the rest.

On the air in the 70 cm band (2026-12-18, RTL-SDR, five transmissions of 15 and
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

    linht-rade -R in.iq:speech.wav

is the receiver with such a file, it also says how much of a core it takes.
`-a speech.wav` takes the WAV as the microphone, for a test on the air.
