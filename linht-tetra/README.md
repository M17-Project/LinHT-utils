# linht-tetra

TETRA receiver and transmitter of the LinHT, TMO and DMO, in C: libtetra,
OpenACELP, ALSA and the SX1255 at 125 kS/s. No GNU Radio. linht-menu starts
it and controls it over stdin and stdout, see the top of `linht-tetra.c`.

- `slots.c` builds the transmit slots, `mod.c` modulates them and applies
  the LO and gain correction of `/var/lib/linht/factory/tx_cal.yaml`,
  `dem.c` is the demodulator. These three have no hardware in them.
- Without a matching entry in `tx_cal.yaml` the transmitter works with half
  the amplitude and no correction.
- TMO: a cell 901-9999, colour code 1, speech in timeslot 2. DMO: a group
  call from 2002 to 1001. These are placeholders, see the options.
- The transmitter goes off at the end, on SIGTERM, after 180 s and when a
  thread hangs. After a crash linht-tx-off does it, called by linht-menu and
  its service.
