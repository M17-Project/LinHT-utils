# linht-tetra

TETRA receiver and transmitter of the LinHT, TMO and DMO, in C: libtetra,
OpenACELP, ALSA and the SX1255 at 125 kS/s. No GNU Radio. linht-menu starts
it and controls it over stdin and stdout, see the top of `linht-tetra.c`.

Received speech comes from OpenACELP (8 kHz) or, with `tetra: fargan: true`
in settings.yaml, from FARGAN (16 kHz), a neural synthesis from the same
frames (OpenACELP-neural, a submodule that also brings the OpenACELP for
both directions, all compiled in). TETRA SET switches it, also during a
call: linht-tetra reads the file again when it changes. `-E 0|1` sets it for
the run instead (a memory channel). FARGAN takes 13.4 ms of one Cortex-A55
for 30 ms of speech, linht-tetra about half a core during a call (a quarter
with OpenACELP). It has no input for a bad frame: the last good frame is
played again, twice at most, then silence until the next good one. What is
sent does not change.

- `slots.c` builds the transmit slots, `mod.c` modulates them and applies
  the LO and gain correction of `/var/lib/linht/factory/tx_cal.yaml`,
  `dem.c` is the demodulator. These three have no hardware in them.
- Without a matching entry in `tx_cal.yaml` the transmitter works with half
  the amplitude and no correction.
- Power levels (option -w W, or `power W` on stdin): 0.1, 0.2, 0.5, 1 and
  2 W of average power, 2 and 5 give the top level of 1.2 W. Each level is
  a mixer gain and peak amplitude from `rf: tx_levels_lin` in
  settings.yaml (or the defaults of `../linht-cal/caltab.h`) with its own
  entry in `tx_cal.yaml`. Measured on 2026-12-08 with an SHA851A at 435
  MHz, adjacent channel power -53 to -56 dBc at every level. Above 1.2 W
  the PA leaves its linear range (1.5 W gave -48 dBc). CAL 4 makes the
  entries of the levels on a unit that does not have them yet.
- Before each transmission the LO leakage is measured in the SX1255's own
  RF loopback, with the board PA off, and the correction from `tx_cal.yaml`
  is improved (about 0.35 s, option -K skips it). On the bench the carrier
  between DMO bursts went from -37 to -56 dBc. Without `tx_cal.yaml` it
  starts from no correction with a coarse round first (0.7 s, the first
  transmission only) and finds the same value.
- DMO: the board PA is on only from 3 ms before to 3 ms after each burst
  (option -P keeps it on). Between the bursts nothing measurable is left,
  the PA is off for about 70 % of a call. It costs about 2 dB of adjacent
  channel power in the bursts: the predistortion was measured with the PA
  on all the time.
- Receive AGC (rx_agc.h of LinHT-utils/rxagc): the gains of -l, -p and -a
  are the most sensitive step, the AGC takes gain away when the samples
  near full scale and gives it back slowly. -G turns it off.
- Option -W takes the speech from a file (raw 16-bit, 8 kHz, mono) instead
  of the microphone, for tests. The microphone goes through a 200 Hz
  high-pass, received speech is played 6 dB louder.
- Identity (options -c, -u, -g, -t): MNI 260-1717, colour code 1, group
  1000, TMO speech in timeslot 2 (2 to 4, TN1 is the control channel). The
  own ISSI, by convention the DMR ID, has no default: without -u nothing is
  transmitted. linht-menu takes the ISSI from `settings: tetra_issi` of
  settings.yaml (0: `settings: dmr_id`), the others from its `tetra:`
  section. DMO: a group call.
- Encryption (TEA1 to TEA3, the keys in `/var/lib/linht/tetra-keys`, mode
  0600, entered in TETRA SET > Cipher keys): received TMO (CCK, SCK) and
  DMO (DM-2-A, DM-2-B, the SCK of the number sent on the air) is
  decrypted. Option -k N (TETRA SET > TX cipher) encrypts the DMO
  transmissions with SCK N, class DM-2-A: the addresses stay clear. With
  -k and no such key nothing is transmitted, and TMO is not transmitted
  with -k. Tested against libtetra's receiver only, not yet with another
  radio.

  **Disclaimer: encrypted transmissions may be illegal where you are, for
  example on the amateur radio bands of many countries, and between
  countries (ITU Radio Regulations 25.2A). You are responsible for
  checking the local rules before you use -k.**
- TMO, receive only (`tetra_roam.h`, tested in `test_roam.c` against a
  simulated network): calls are followed to the other carriers of the cell
  and back (libtetra's retune). A lost cell (no lock for 2.5 s, or no good
  block for 1 s) is searched for: the neighbour cells of the network
  broadcast, the last cell and the configured frequency are measured, about
  40 ms each, and tried from the strongest down, 3 s each; after the whole
  list it waits 10 s on the configured frequency. With -r LEVEL (dB as the
  S-meter's LEV) the neighbours are also measured every 3 s while the cell
  is below that level, and a neighbour 6 dB stronger in two checks in a row
  is moved to, not during a call. On a carrier that is not its cell's main
  carrier it moves to the main one. The menu shows where it listens ("RX
  on"). A transmission stays on the configured frequency. Not yet tried on
  a real network.
- Receives from 356 MHz (where the SX1255 PLL still locks) to 511.999969 MHz (the top of its frequency register),
  transmits only from 420 to 450 MHz.
- The transmitter goes off at the end, on SIGTERM, after 180 s, when a
  thread hangs, and at any key pressed after the transmission started (a
  local stop that works also when nothing else reads the keypad). After a
  crash linht-tx-off does it, called by linht-menu and
  its service.
