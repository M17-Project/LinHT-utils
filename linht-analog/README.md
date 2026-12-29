# linht-analog

The analog modes of the LinHT: FM, AM, USB and LSB (receive and transmit, AM receive only). linht-menu
runs it like linht-m17 -R: it owns the SX1255 and `hw:SX1255`, commands come on stdin and events go to
stdout, one a line. `linht-analog -h` lists the options, the comment at the top of `linht-analog.c`
describes the signal paths.

Its receiver is `rx.c` (the chip, the AGC, the CAL corrections, the FM channel and discriminator, the
noise squelch, the lines on stdout), which `../linht-digital` shares: the programs of DAPNET, APRS,
DMR, YSF, NXDN, D-STAR and dPMR are that receiver with a decoder.

## Modes

| `-m` | Receive | Transmit |
|---|---|---|
| `fm` | 12.5 or 25 kHz channel, noise squelch, CTCSS or DCS, de-emphasis | pre-emphasis, CTCSS or DCS, the 1750 Hz tone, repeater shift |
| `am` | the envelope, an AGC | no |
| `usb`, `lsb` | the phasing method, the audio band of `-w`, an AGC | the same band, a leveler, DPD from `tx_cal.yaml` |

The transmitter works from 420 to 450 MHz only.

## FM squelch

The squelch listens to the noise of the discriminator (1 is no signal, 0 full quieting), not to the
level. It opens below the threshold of its level and closes above 1.3 times it, with a tail of 150 ms.
The thresholds were measured against the audio S+N/N of a 1 kHz tone at 1.5 kHz deviation (B210,
2026-12-22):

| Level | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 |
|---|---|---|---|---|---|---|---|---|---|---|
| opens from, S+N/N | always open | 2 dB | 3 dB | 4.5 dB | 6 dB | 8 dB | 10 dB | 12 dB | 15 dB | 18 dB |
