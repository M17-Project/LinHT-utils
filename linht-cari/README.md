# linht-cari

The LinHT as a remote SDR front-end: a slave of
[CARI](https://github.com/M17-Project/CARI) 2.1 (Common Amateur Radio
Interface). A master on the network, for example a PC over the USB
connection, sets the radio and gets and sends raw I/Q over ZeroMQ. The
modulation and demodulation are the master's.

In the menu: CARI in the main menu starts it, ESC stops it. The screen
shows the address and port for the master, the last master, the
frequencies and the state of the streams.

**There is no authentication.** Anybody who reaches the CTRL port can tune
the radio and transmit with it. Use it only on a network you trust.

## What it offers

One subdevice, `0x00`, the SX1255, half duplex:

| | Receive (DL) | Transmit (UL) |
|---|---|---|
| Frequency | 356 to 511.999969 MHz | 420 to 450 MHz |
| Sample rate | 125, 250 or 500 kS/s | 125 kS/s |
| Formats | CF32, CS16, CS8 | CF32, CS16, CS8 |
| FLAC baseband | CS16, CS8 | CS16, CS8 |
| Gain | LNA 0 to 48 dB in 6 dB steps | fixed, see Transmitting |

| Parameter | |
|---|---|
| `0x00`, `0x01` | receive and transmit frequency, Hz. The transmit one is taken at the next keying |
| `0x02` | LNA gain, dB, rounded to 6 dB |
| `0x05` | sample rate, not while a stream runs |
| `0x06` | frequency correction, ppm, +-100 |
| `0x09` | DC offset correction, 1 on (the default), 0 off |
| `0x0A` | sample format, not while a stream runs |
| `0x0B` | modulation mode, only 0 (I/Q) |
| `0x0D` | baseband compression (FLAC), 1 on, 0 off (the default), not while a stream runs |
| `0x0E` | state of the transmitter, read only: 0 idle, 1 on, 2 tripped |

The others (power, filter width, AGC, AFC, deviation) are answered with
"unsupported". The device capabilities (CID `0x85`) are `0x00` baseband
compression and `0x01` supervision.

## FLAC baseband

With parameter `0x0D` on, both streams carry FLAC frames as CARI 2.1
"Compressed baseband" describes: no `fLaC` marker and no STREAMINFO, I and Q
as 2 channels of 16 bits (CS16) or 8 bits (CS8), the sample rate and the bit
depth in every frame header. CF32 cannot be compressed: a start with it is
refused with status 8.

- DL: one frame per ALSA period, 1024, 2048 or 4096 samples at 125, 250 or
  500 kS/s (8.2 ms at every rate), one frame in each message. libFLAC
  compression level `-z` (1).
- UL: every message is decoded on its own, so it must hold complete frames.
  Frames with other than 2 channels are dropped. `L4 UL: FLAC: N bad frames`
  on the screen counts bad frames and lost syncs.

Measured on the radio (2026-12-24, CS16, the receiver's noise only): 6.4x at
125 kS/s, 5.4x at 250 kS/s, 4.7x at 500 kS/s, for about 2 to 5 % more of one
core. Strong signals compress much less. A test tone of 0.5 FS on UL: 1.36x,
the same level at the receiver as without FLAC.

After the start, and after a device reset (register `0x00`): 433.5 MHz,
125 kS/s, CF32, no stream bound.

## Ports

| | Socket | Port |
|---|---|---|
| CTRL | REP | 17017, or `-c` |
| DL | PUB | the master chooses it with the bind command |
| UL | PULL | the same |
| Supervision | PUB | the same, with the period in ms |

The supervision quantities are the SoC temperature (`0x00`), the battery
voltage (`0x01`) and the current the battery supplies (`0x02`, negative
while charging). The last two come from linht-chargerd.

## Receiving

The stream has the radio's own corrections applied, from the tables in
`settings.yaml` (see `../linht-cal/README.md`):

- the DC offset (CAL 2), then a slow DC tracker for what is left. It is a
  notch of about +-0.16 Hz, a carrier in the middle survives
- the IQ imbalance (CAL 5)
- the droop of the SX1255's decimation filter: flat to -0.3 / +0.1 dB up
  to 0.47 of the sample rate from the middle. Close to the edges this
  raises noise and aliases by up to 24 dB, and a strong signal there can
  clip in CS16 and CS8

While the transmitter is keyed, DL sends nothing.

## Transmitting

1. Bind UL, set the frequency, the sample rate must be 125 kS/s.
2. Action `0x03` starts the transmission. The transmitter keys when 20 ms
   of samples are there.
3. An empty message ends it: what is left goes out with a short ramp down.
   Action `0x04` stops at once.

Full scale (|x| = 1) is the peak of the set power, larger samples are
limited. From the menu the radio uses the operating point of TETRA, `-P`
takes another power level.

When the samples stop without an empty message, the transmitter goes off
and is tripped. Action `0x05` clears that. A transmission lasts 600 s at
most, and a watchdog switches the PA off if the program hangs.

The samples get the correction of the SX1255's interpolation droop (flat
to +-45 kHz), the DPD (CAL 4), the IQ correction (CAL 5) and the LO
leakage correction (CAL 1).

## Options

```
linht-cari [-c PORT] [-x PPM] [-l LNA] [-p PGA] [-A ATT0:ATT1] [-M MIX] [-d DAC]
           [-o DC] [-C TX_CAL] [-P W] [-z LEVEL] [-T] [-D] [-F]
```

- `-c` CTRL port (17017)
- `-x` frequency correction in ppm, the default of parameter `0x06`
- `-l`, `-p`, `-A` LNA gain (20 dB), PGA gain (24 dB), attenuators
- `-M`, `-d`, `-o` mixer gain, DAC gain and DC correction of the
  transmitter without a `tx_cal.yaml`
- `-C` another `tx_cal.yaml`
- `-P` transmit power level in W: 0.1, 0.2, 0.5, 1, 2 or 5. At most 1.2 W
  average, as for TETRA (`rf: tx_levels_lin`)
- `-z` libFLAC compression level of a compressed DL, 0 to 8 (1)
- `-T` test: the board PA off, the transmitter into the chip's own
  receiver, nothing goes to the antenna. Set RX to TX + 20 kHz
- `-D` do not read stdin: started by hand or from a unit, SIGTERM ends it
- `-F` without the corrections of the chip's frequency responses

The SX1255 and `hw:SX1255` belong to linht-cari while it runs. The menu
stops `linht-zmq-proxy` for that. By hand, stop the radio mode and the
proxy first:

```
systemctl stop linht-zmq-proxy
linht-cari -D
```

## For linht-menu

`quit` on stdin, or its end, stops the program. On stdout:

| Line | |
|---|---|
| `L0 TEXT` to `L6 TEXT` | the seven lines of the CARI screen |
| `TX 1`, `TX 0` | the transmitter keys, unkeys |
| `STAT` | once a second, the menu stops a program silent for 6 s |
