# linht-tetra

TETRA receiver and transmitter of the LinHT, TMO and DMO, in C: libtetra,
OpenACELP, ALSA and the SX1255 at 125 kS/s. No GNU Radio. linht-menu starts
it and controls it over stdin and stdout, see the top of `linht-tetra.c`.

- `slots.c` builds the transmit slots, `mod.c` modulates them and applies
  the LO and gain correction of `/var/lib/linht/factory/tx_cal.yaml`,
  `dem.c` is the demodulator. These three have no hardware in them.
- Without a matching entry in `tx_cal.yaml` the transmitter works with half
  the amplitude and no correction.
- Identity (options -c, -u, -g): MNI 260-1717, colour code 1, group 1000,
  own ISSI 2605336 (a DMR ID). TMO: speech in timeslot 2. DMO: a group call.
- Receives from 356 MHz (where the SX1255 PLL still locks) to 510 MHz,
  transmits only from 420 to 450 MHz.
- The transmitter goes off at the end, on SIGTERM, after 180 s and when a
  thread hangs. After a crash linht-tx-off does it, called by linht-menu and
  its service.
