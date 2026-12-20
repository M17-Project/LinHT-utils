# linht-cal

The calibration of the LinHT: the measurements of Setup > Calibration in
linht-menu. Each one is a subcommand that prints `CAL ...` lines and exits.
The menu checks the results and saves them, linht-cal itself writes
nothing. Every program that uses the SX1255 then reads the tables from
`settings.yaml` with `caltab.h`.

```
linht-cal lo|rxdc|iq|freq|rtc|txresp|dpd [-x PPM] [-l LNA] [-p PGA] [-M MIX] [-d DAC] [-o DC]
          [-a AMP] [-f HZ]
```

| Subcommand | CAL | What | Time |
|---|---|---|---|
| `lo` | 1 | the LO leakage correction for each mixer gain from -37.5 to -7.5 dB, through the chip's loopback | 20 s |
| `rxdc` | 2 | the receiver's DC offset at 10 frequencies from 360 to 510 MHz, attenuators at their maximum | 14 s |
| `freq` | 3 | the reference frequency on air: GNSS, DVB-T/T2 | 20 s |
| `dpd` | 4 | the PA's predistortion, the board PA on: **a dummy load on the antenna** | 12 to 15 s an entry |
| `iq` | 5 | the IQ imbalance of RX (360 to 510 MHz, then over the PGA gain) and TX (420 to 450 MHz, then over the mixer gain), through the chip's loopback | 90 s |
| `rtc` | 6 | the speed of the battery-backed clock (AB1805) against the crystal of the SX1255, so CAL 3 comes first. Best with a cold radio | 100 s |
| `txresp` | | the transmitter's response over its 125 kS/s band through the loopback, without and with the compensation of `txcomp.h` | 30 s |

Options: `-x` frequency correction in ppm (for `freq`: 0 gives the raw
error, another value a detuning to test with), `-l` `-p` LNA and PGA gain,
`-M` `-d` mixer and DAC gain, `-o` the TX DC correction (`0.04+0.03j`).
`dpd` takes `-M MIX -a AMP` for a single entry and `-f HZ` (433.5 MHz,
420 to 450 MHz only).

Only `dpd` and `freq` use the antenna. `lo`, `iq` and `txresp` go through
the SX1255's own loopback with the board PA off, nothing is transmitted,
so they may also run outside 420 to 450 MHz. `rxdc` only receives.

## In the menu

Setup > Calibration shows what is stored and runs the measurements, one
at a time, while no radio mode, CARI or the spectrum holds the SX1255.
Each has a time limit, its result is checked and saved only on ENT.

| Key | |
|---|---|
| 1 | TX LO leakage, saved as `tx_dc_mix`, its value at the mixer gain of the settings also as `i_dc` `q_dc` |
| 2 | RX DC offset, saved as `rx_dc` |
| 3 | frequency correction `freq_corr`: by hand (up and down 0.1 ppm, left and right 0.01 ppm), or `#` measures it, a result better than 0.1 ppm lands in the editor |
| 4 | DPD, after a confirmation: each DPD entry of `tx_cal.yaml` and each point of the TX power levels of TETRA and SSB |
| 5 | IQ imbalance, saved as `iq_rx`, `iq_tx`, `iq_rx_pga`, `iq_tx_mix` |
| 6 | the battery-backed clock, saved as `rtc_xt` (the frequency of its crystal in mHz) with the temperature `rtc_temp`. linht-menu gives it to the driver at each start |
| 7 | clear, after a confirmation: `i_dc` `q_dc` 0, `rx_dc`, `iq_rx` and `iq_tx` empty, `freq_corr` 0 |

CAL 4 writes `dpd_re` and `dpd_im` of each entry into
`/var/lib/linht/factory/tx_cal.yaml`, a power level point without an
entry as a new one. The file as it was is kept once as
`tx_cal.yaml.factory`. An entry whose PA saturates is shown: there no
predistortion can help. Clear leaves `tx_cal.yaml` alone, it cannot be
measured again without a dummy load.

## The clock (CAL 6)

The crystal of the AB1805 is about 164 ppm off on the first LinHT measured. The
device tree corrects that much, CAL 6 the error of each radio, in steps of
1.9 ppm (0.16 s a day). Nothing outside is needed: the SX1255 is known to
about 0.1 ppm after CAL 3, and the samples of it are timed with the same clock
of the processor as the seconds of the AB1805. Five runs in a row gave -4.3 to
-5.2 ppm (2026-12-20), a comparison with a PC on the network at the same
time -3.8.

A watch crystal is slower when it is warm. That radio had 44 degrees at the
charger after hours of work. The evening before it was at -0.2 ppm, the
temperature is the likely reason (not measured in a cold radio yet). So measure before the radio gets warm. Above 36 degrees the menu does not save
the value of the clock.

While the radio is on the crystal of the processor keeps the time, the AB1805
is only read at the start. CAL 6 measures that crystal as well (-39 ppm on the
first radio, 3.4 s a day) and saves it as `cpu_ppm`, at any temperature.
linht-menu sets the rate of the system clock with it at each start.

The AB1805 does not change its registers while they are read. Reading it often
makes its seconds late by 0.5 ms and more, so there is only one read in each
second.

## The tables (`caltab.h`)

In the `rf:` block of `/usr/share/linht/settings.yaml`, each as
`"X:RE:IM,X:RE:IM,..."`, ascending, linear in between, the end values
beyond. A missing or empty table corrects nothing.

| Key | X | |
|---|---|---|
| `rx_dc` | MHz | the receiver's DC offset (CAL 2), subtracted |
| `iq_rx` | MHz | the receiver's IQ correction w (CAL 5): z - w conj(z) |
| `iq_tx` | MHz | the transmitter's IQ correction v (CAL 5): x - v conj(x) |
| `iq_rx_pga` | dB | w against the PGA gain (CAL 5), added to `iq_rx` |
| `iq_tx_mix` | dB | v against the mixer gain (CAL 5), added to `iq_tx` |
| `tx_dc_mix` | dB | the LO leakage correction against the mixer gain (CAL 1) |
| `tx_levels` | W | the power levels of FM and M17: `W:MIX:SCALE` |
| `tx_levels_lin` | W | the power levels of TETRA, SSB and CARI: `W:MIX:AMPLITUDE`, each with its DPD entry |

`freq_corr` (ppm) and `freq_corr_temp` (the charger's temperature at the
measurement) sit in the same block.

The IQ imbalance has two parts that add up: the frequency moves its phase
part, the gain its amplitude part (the PGA on receive, the mixer gain on
transmit). So `iq_rx` and `iq_tx` are measured over the frequency at the
gain of the settings, `iq_rx_pga` and `iq_tx_mix` at one frequency over
the gain, as the difference to that gain.

The order on receive: the DC, the IQ correction, then the program's own DC
tracker. On transmit: the DPD, the IQ correction, then the LO leakage
correction (`txcor_apply` of `linht-tetra/mod.c`).

The power levels without `tx_levels` and `tx_levels_lin` are the defaults
in `caltab.h`, measured on one unit at 435 MHz with a Siglent SHA851A on
2026-12-08. TETRA and SSB stop at 1.2 W average (2.5 W PEP in SSB), above
that the PA leaves its linear range.

## txcomp.h

The SX1255's transmit interpolation drops 2.3 dB at 25 kHz and 9.7 dB at
50 kHz from the centre, the same in every chip. `txcomp.h` is a 63-tap
filter that makes it flat to 0.08 dB up to 45 kHz. linht-cari uses it for
the uplink of a CARI master, after the DPD (`-F` turns it off). The voice
modes do not need it.

## Build

`make` on the LinHT (ALSA, libsx1255, liblinht-ctrl and libsystemd are in
the image). `caltab.h` is header only: the programs that use it include
it from here.
