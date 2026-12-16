# linht-m17 against the M17 conformance vectors

An adapter for the harness of
[m17-conformance](https://github.com/M17-Project/m17-conformance) (M17 spec
2.2.0). It runs on a PC and needs no radio.

- **Receive:** the vectors' baseband or symbols become I/Q at 125 kS/s, with
  weak noise before and after, and go into `rx.c` as the samples of the
  SX1255 do. Only what linht-m17 would play or show counts as delivered.
- **Transmit:** `tx.c` makes the symbols and the I/Q of whole transmissions.
- **Skipped:** BERT and packets other than SMS, linht-m17 has neither, and
  the building blocks (CRC, Golay, Viterbi, frames). Those are libm17's, the
  conformance repository has an adapter for it.

## Run

Needs Go 1.26, cmake, gcc, Python 3 with NumPy and SciPy, and the
submodules of linht-m17.

```
git clone https://github.com/M17-Project/m17-conformance
git clone https://github.com/M17-Project/libm17
cd m17-conformance
make harness
make libm17 LIBM17_SRC=$PWD/../libm17 LIBM17_REV=HEAD
A=/path/to/LinHT-utils/linht-m17/conformance
$A/build.sh bin/libm17/*/
./bin/m17harness run -adapter $A/adapter.py
```

## Results (2026-12-16, vectors at f11283b, libm17 1.4.5)

| Layer | Pass | Fail | Info | |
|---|---|---|---|---|
| 3, whole transmissions | 17 | 0 | 0 | voice and SMS, both ways, late entry |
| 4, robustness | 10 | 0 | 3 | truncated calls, bad packets, reserved TYPE values |
| 5, baseband | 108 | 0 | 2 | 48 and 24 kHz |

libm17 1.4.5 itself: 716 pass, 0 fail.

- Of the 84 interoperability signals of layer 5, linht-m17 hears nothing in
  12: inverted polarity and a symbol clock off by 2000 ppm. They pass
  because nothing wrong is delivered.
- The transmitter: 799 Hz per symbol unit (800), symbol clock within 2 ppm,
  RMS error 0.3 %, less than 0.01 % of the power outside 3.6 kHz. This is
  the digital signal, without the SX1255.

The first run had 5 failures, fixed in `rx.c`:

- a frame of noise with the end bit set ended the call
- an encrypted packet was shown as an SMS
- a late entry needed up to 11 frames, now 6
- a false syncword in noise hid a real one for a frame
