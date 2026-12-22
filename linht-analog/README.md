# linht-analog

The analog modes of the LinHT, and DAPNET: FM, AM, USB and LSB (receive and transmit, AM receive only)
and the POCSAG pages of DAPNET (receive only). linht-menu runs it like linht-m17 -R: it owns the SX1255
and `hw:SX1255`, commands come on stdin and events go to stdout, one a line. `linht-analog -h` lists
the options, the comment at the top of `linht-analog.c` describes the signal paths.

## Modes

| `-m` | Receive | Transmit |
|---|---|---|
| `fm` | 12.5 or 25 kHz channel, noise squelch, CTCSS or DCS, de-emphasis | pre-emphasis, CTCSS or DCS, the 1750 Hz tone, repeater shift |
| `am` | the envelope, an AGC | no |
| `usb`, `lsb` | the phasing method, the audio band of `-w`, an AGC | the same band, a leveler, DPD from `tx_cal.yaml` |
| `dapnet` | FM on a 25 kHz channel, the speaker off, POCSAG pages | no |

The transmitter works from 420 to 450 MHz only.

## FM squelch

The squelch listens to the noise of the discriminator (1 is no signal, 0 full quieting), not to the
level. It opens below the threshold of its level and closes above 1.3 times it, with a tail of 150 ms.
The thresholds were measured against the audio S+N/N of a 1 kHz tone at 1.5 kHz deviation (B210,
2026-12-22):

| Level | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 |
|---|---|---|---|---|---|---|---|---|---|---|
| opens from, S+N/N | always open | 2 dB | 3 dB | 4.5 dB | 6 dB | 8 dB | 10 dB | 12 dB | 15 dB | 18 dB |

## DAPNET

`pocsag.h` decodes POCSAG (ITU-R M.584) on the discriminator: 512, 1200 and 2400 bit/s side by side,
either polarity, BCH(31,21) with 2 errors corrected and 3 seen through the parity bit. A page is handed
on when its own codewords are right and its batch has at least 8 of 16 correctable codewords, so noise
does not make pages and a fade elsewhere in a batch does not take a page along. The text is 7-bit
ASCII with the German variant of DAPNET, as UTF-8.

Each page is one line on stdout:

    PAGE RIC FUNC BAUD ERRORS ok|damaged TEXT

FUNC is 0 to 3 (A to D, 3 is alphanumeric), ERRORS the bits corrected. linht-menu keeps the pages to
the RICs and rubrics of DAPNET SET.

## Tests

`make test` builds and runs `test_pocsag` on the PC, no radio needed: pages built by a POCSAG
transmitter in the test go through the decoder at all three rates, inverted, with bit errors, a
carrier offset, noise, a gap and a cut transmission, and 5 minutes of noise must give no page.
