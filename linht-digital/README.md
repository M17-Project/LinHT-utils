# linht-digital

The receive-only data and digital voice modes of the LinHT, a program each, all built from
`linht-digital.c` (the Makefile, `-DLINHT_DMR` and so on):

| Program | Mode |
|---|---|
| `linht-dapnet` | DAPNET, POCSAG pages |
| `linht-aprs` | APRS, AFSK 1200 |
| `linht-dmr` | DMR signalling |
| `linht-ysf` | YSF signalling |
| `linht-nxdn` | NXDN48 signalling |
| `linht-dstar` | D-STAR signalling |
| `linht-dpmr` | dPMR signalling |

Each is the FM receiver of linht-analog (`../linht-analog/rx.c`: the chip, the AGC, CAL, the channel,
the discriminator, the noise squelch) with that mode's decoder on the discriminator. No voice, no
speaker, no transmitter. linht-menu runs them like linht-analog, with the same options and the same
lines on stdout (`LEV`, `SQ`, `STAT`) plus each mode's own, and take `freq` and `quit` on stdin. The comment at
the top of `linht-digital.c` lists the lines, `-h` the options.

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

## APRS

`aprs.h` decodes APRS at 1200 bit/s (AFSK, Bell 202) on the discriminator: mark and space by two
correlators over one bit, each against its own envelope (one tone often comes 6 dB louder than the
other), a bit clock that follows the changes of the tones, NRZI, HDLC with bit stuffing, and only
frames whose FCS is right. Of the AX.25 UI frames it reads positions (plain, compressed, Mic-E),
objects, status and messages, as in the APRS Protocol Reference 1.0.1.

Each packet is one line on stdout, the whole packet in TNC2 form (`SRC>DST,PATH:info`) goes to the
journal:

    APRS SRC LAT LON TO TEXT

LAT and LON are degrees (north and east positive) or `-`, TO is the addressee of a message or `-`,
TEXT the object name, comment, status or message text. 9600 bit/s (G3RUH) is not decoded yet.

## DMR

`dmr.h` reads the signalling of DMR (ETSI TS 102 361) on the discriminator, on a 12.5 kHz channel:
who calls whom, on which slot and colour code, group or private, emergency, encrypted, the talker
alias and the GPS position of the link control, data headers and CSBKs. The voice (AMBE+2) is not
decoded, its bursts only keep a call going.

The 48-bit syncs are found by their correlation coefficient at the exact symbol spacing, the levels
and the offset come from the sync. A data sync is the voice sync inverted, so the receiver's
polarity is learnt from the first data burst whose code and CRC are right (or from voice bursts
whose EMB is right in one polarity only). After a sync, bursts are read every 30 ms: the voice
bursts B to F carry the embedded link control. A repeater's CACH tells the slot, a mobile's uplink
does not (slot 0). The codes (Golay 20,8, QR 16,7,6, BPTC 196,96 with RS 12,9, the embedded LC
with Hamming 16,11,4 and its CRC-5, CRC-CCITT, the CACH's Hamming 7,4) follow MMDVMHost and dsd-fme.

    DMR CALL SLOT CC G|P SRC DST FLAGS   FLAGS: E emergency, X encrypted, - neither
    DMR END SLOT SRC
    DMR ALIAS SLOT SRC TEXT
    DMR GPS SLOT SRC LAT LON
    DMR DATA SLOT CC G|P SRC DST FORMAT
    DMR CSBK SLOT CC OPCODE SRC DST

## YSF, NXDN, D-STAR, dPMR

The same for the other digital voice modes, signalling only, the voice is not decoded. `fsk4.h` is
their demodulator (as that of DMR: a frame sync by its correlation coefficient, either polarity,
levels and offset from the sync, two levels for D-STAR), `dvfec.h` their codes (Viterbi up to
K = 7 with erasures, Golay 24,12, CRC-CCITT).

The discriminator goes through the matched filter of each mode (`mfilt.h`, also for DMR): the root
raised cosine of roll-off 0.2 for DMR, YSF and dPMR, for NXDN times x / sin x (its transmitter adds
a sinc), as in MMDVM's firmware, limited to 4 kHz first (the noise between the bursts of a DMR
mobile). D-STAR keeps the average over a bit, which decoded more headers than a Gaussian. Measured
with the same transmissions from a USRP B210 near the threshold (2026-12-29), against the average
over a symbol: DMR 62 events to 55, YSF 26 to 12, NXDN 46 to 18, dPMR 38 to 26. Built with
`-DMF_OFF`, the decoders use the average again, for comparisons.

- **YSF** (`ysf.h`, 4800 symbols/s): the FICH (frame type, call mode, data type, DG-ID) and the
  callsigns, destination and source, the repeater's downlink and uplink: from the header and the
  terminator, and from V/D mode 1 and 2 frames (a late start).
- **NXDN** (`nxdn.h`, NXDN48, 2400 symbols/s): descrambled, the LICH, the SACCH (the RAN, the call
  in four parts for a late start) and the FACCH1 (the call and its release): unit and group IDs.
- **D-STAR** (`dstar.h`, GMSK 4800 bit/s): the header (MY with its suffix, YOUR, RPT1, RPT2,
  flags) and the 20 characters of the slow data text, the end pattern.
- **dPMR** (`dpmr.h`, 2400 symbols/s): the CCH of each voice frame (called and calling ID as their
  7 digits, communication mode, emergency) and the colour code, FS3 at the end.

The layouts follow MMDVMHost and MMDVM's firmware (YSF, NXDN, D-STAR) and dsd-fme (dPMR).

    YSF CALL SRC DST G|I DGID DT        YSF RPT SRC DOWN UP        YSF END SRC
    NXDN CALL|END|DATA RAN G|I SRC DST
    DSTAR CALL MY YOUR RPT1 RPT2 FLAGS  DSTAR TEXT MY TEXT         DSTAR END MY
    DPMR CALL|END CALLED CALLING CC E|-

## Tests

`make test` builds and runs the tests on the PC, no radio needed: pages built by a POCSAG
transmitter in the test go through the decoder at all three rates, inverted, with bit errors, a
carrier offset, noise, a gap and a cut transmission, and 5 minutes of noise must give no page.
`test_aprs` sends six APRS packets (a position with a path, a compressed one, an object, a message,
a status, Mic-E) as AFSK through the decoder, with a louder and a softer mark tone, noise and an
offset, and compares what it makes of them with aprslib 0.7.2. A wrong bit must be refused by the
FCS, and 5 minutes of noise must give no packet.

`test_dmr` takes DMR bursts made by MMDVMHost's encoders (a group call with its header, four voice
superframes with the call, a talker alias over two of them and a GPS position in the embedded link
control, its terminator, a private emergency call marked encrypted, a CSBK preamble, a data header)
straight into the decoder and with bit errors, then as 4FSK on the discriminator from a mobile
(a burst every 60 ms) and from a repeater (CACH, both slots, the call on slot 2), each way up, with
an offset and noise. 5 minutes of noise must give no event.

`test_ysf`, `test_nxdn` and `test_dstar` take frames made by MMDVMHost's encoders (the D-STAR
header's FEC, interleave and scrambling by MMDVM's firmware): calls with their callsigns or IDs
from the header and from a late start, straight in (YSF, NXDN, with bit errors) and as 4FSK or
GMSK on the discriminator each way up with an offset and noise. `test_dpmr` takes two dPMR calls
written apart from `dpmr.h` and checked with dsd-fme's own decoding functions. 5 minutes of noise
must give no event in any of them.
