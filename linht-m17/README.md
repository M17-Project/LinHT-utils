# linht-m17

M17 voice and SMS for the LinHT in C, in place of the GNU Radio flowgraph
`som_m17_ptt.py` and its launcher `linht-m17-fg`. It takes the same
options and talks the same ZMQ messages, so `gui_test` runs it as it ran
the flowgraph. Which one runs is set by `fg` of the channel in
`settings.yaml`: a `.py` file is a GNU Radio flowgraph, anything else a
program such as `/usr/bin/linht-m17`.

```
linht-m17 [-o DC] [-S SRC] [-D DST] [-C CAN] [-a AUDIO] [-v]
linht-m17 -r IQ.raw [-w AUDIO.s16] [-v]
```

- `-o` DC correction of the transmitter, as `0.0430+0.0310j`
- `-S`, `-D`, `-C` source, destination and CAN, used when `settings.yaml`
  does not have them
- `-a` ALSA device for the microphone and the speaker (`plughw:AUDIO`)
- `-r` decode a recording (int32 I/Q at 125 kS/s) without the radio,
  `-w` writes its audio (16-bit, 8 kHz, mono)
- `-v` lock and EOT details in the log

## Radio mode (`-R`), for linht-menu

```
linht-m17 -R [-f HZ] [-x PPM] [-l LNA] [-p PGA] [-A ATT0:ATT1] [-M MIX] [-d DAC] [-G]
             [-o DC] [-S SRC]
```

As `linht-tetra`: the SX1255, `hw:SX1255` and the transmit chain belong
to `linht-m17`, without `zmq_proxy`. The menu sends one command a line on
stdin and reads one event a line on stdout.

| Commands | |
|---|---|
| `ptt 1`, `ptt 0` | voice transmission on, off |
| `sms DST TEXT` | an SMS to the callsign DST |
| `freq HZ` | tune, 356 to 511.999969 MHz |
| `quit` | |

| Events | |
|---|---|
| `RX m17 HZ` | receiving |
| `STAT level DBFS`, `STAT tx S s` | once a second |
| `CALL SRC > DST CAN N`, `END FRAMES` | a call starts, ends |
| `TEXT SRC > DST TEXT` | an SMS came |
| `TX on`, `TX off ...`, `SENT ok` or `SENT FAILED` | transmitting |
| `ERR ...` | |

Transmitting only from 420 to 450 MHz, for at most 180 s, a watchdog
switches the PA off when a thread hangs. The receive AGC runs here (`-G`
off), the ALSA writes pace the transmitter to the SX1255 clock.

## Messages

| Socket | Direction | Contents |
|---|---|---|
| `ipc:///tmp/bsb_rx` | from `zmq_proxy` | I/Q, int32, 125 kS/s |
| `ipc:///tmp/bsb_tx` | to `zmq_proxy` | I/Q, 1024 frames a message |
| `ipc:///tmp/fg_aux_data_in` | from `gui_test` | PMT `SOT`, `EOT`, `("SMS" . text)` |
| `ipc:///tmp/fg_aux_data_out` | to `gui_test` | PMT dict `src dst type meta [sms]` |

The log on stderr has the lines of gr-m17 (`[M17_DEC] RX start`,
`FN xxxx ... e=`, `RX end`): `gui_test` follows the calls in it.

## Transmitting

Before each transmission CAN, destination and META come from
`channels.vfo_0.extra` in `settings.yaml`. META is `NONE`, `TEXT` (the
text in `/var/lib/linht/m17-meta-text`, up to 52 bytes in 4 blocks that
take turns at each superframe) or `GNSS` (the position from
`linht-gnssd`, the last known one without a fix). A GNSS META is renewed
during the transmission once a second, from the next superframe on, so a
receiver sees the position move during a call.

Microphone 48 kHz, high pass at 100 Hz, low pass 3.6 kHz, to 8 kHz,
Codec2 3200 (Codec2-mod, branch split-no-doubles, a submodule compiled
in: no malloc, float math). The frames come from libm17. One polyphase interpolator
takes the symbols from 4800 Hz straight to 125 kS/s, its filter is the
RRC pulse shape (a symbol of 3 is 2.4 kHz). FM at half scale, plus the DC
correction. The preamble and the LSF go out at once, then a frame every
40 ms, 30 to 70 ms ahead of what `zmq_proxy` plays, so the last frame and
the EOT fit in the sustain time (`tx_sust`, 120 ms).

## Receiving

125 kS/s, channel filter 6 kHz and /10, DC block, FM discriminator, then
one polyphase resampler from 12.5 to 48 kHz whose filter is the RRC
matched filter: 10 samples per symbol.

Symbol sync as in OpenRTX: the LSF, stream and packet syncwords are
searched by correlation at every sample, the peak gives the sampling
point and the fit of the syncword the gain and offset, so deviation and
frequency error do not matter. The first frame is decoded before the
lock is taken (the LSF CRC, or the Viterbi error of a stream or packet
frame), which keeps noise out. Then every frame the syncword is checked
one sample early, on time and one sample late, which follows the symbol
clock of the other radio. A new lock is lost at the first missed
syncword, a confirmed one at the fifth missed in a row, and at an EOT.
A call starts with a valid LSF, or with one put together from the LICH
(late entry). Its audio is played only then, and only frames with a
Viterbi error up to 30.
