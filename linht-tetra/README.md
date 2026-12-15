# linht-tetra

TETRA receiver and transmitter of the LinHT, TMO and DMO, in C: libtetra,
OpenACELP, ALSA and the SX1255 at 125 kS/s. No GNU Radio. linht-menu starts
it and controls it over stdin and stdout, see the top of `linht-tetra.c`.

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
- Receives from 356 MHz (where the SX1255 PLL still locks) to 510 MHz,
  transmits only from 420 to 450 MHz.
- The transmitter goes off at the end, on SIGTERM, after 180 s, when a
  thread hangs, and at any key pressed after the transmission started (a
  local stop that works also when nothing else reads the keypad). After a
  crash linht-tx-off does it, called by linht-menu and
  its service.
