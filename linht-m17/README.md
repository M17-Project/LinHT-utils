# linht-m17

M17 voice and SMS for the LinHT in C, in place of the GNU Radio flowgraph
`som_m17_ptt.py` and its launcher `linht-m17-fg`. It takes the same
options and talks the same ZMQ messages, so a program that ran the
flowgraph (`gui_test`, removed in December 2026) can run it in the same way. Which one runs is set by `fg` of the channel in
`settings.yaml`: a `.py` file is a GNU Radio flowgraph, anything else a
program such as `/usr/bin/linht-m17`.

```
linht-m17 [-o DC] [-S SRC] [-D DST] [-C CAN] [-T META] [-O] [-E 0|1] [-a AUDIO] [-v]
linht-m17 -r IQ.raw [-w AUDIO.s16 [-F]] [-v]
linht-m17 -K | -k | -U
```

- `-o` DC correction of the transmitter, as `0.0430+0.0310j`
- `-E 0|1`: FARGAN off or on for this run instead of `settings: m17: fargan`.
- `-O`: `-D`, `-C` and `-T` (META: none, text or gnss) instead of `channels.vfo_0.extra` of
  `settings.yaml`. linht-menu starts it so for a memory channel (MEM).
- `-S`, `-D`, `-C` source, destination and CAN, used when `settings.yaml`
  does not have them. The source is the station's callsign,
  `settings: callsign`, or `channels.vfo_0.extra.src` in older files
- `-a` ALSA device for the microphone and the speaker (`plughw:AUDIO`)
- `-r` decode a recording (int32 I/Q at 125 kS/s) without the radio,
  `-w` writes its audio (16-bit, 8 kHz, mono)
- `-v` lock and EOT details in the log
- `-K` makes a new signing key pair for the source callsign (see Stream
  signatures below) and prints `CALLSIGN X||Y`, `-k` prints the public
  key of the key there is, `-U` puts it under the new callsign in
  `m17-keys` after the callsign was changed (Setup in the menu runs it)

## Radio mode (`-R`), for linht-menu

```
linht-m17 -R [-f HZ] [-x PPM] [-l LNA] [-p PGA] [-A ATT0:ATT1] [-M MIX] [-d DAC] [-G]
             [-o DC] [-S SRC] [-P W]
```

`-P` is the transmit power level in W: 0.1, 0.2, 0.5, 1, 2 or 5 (5 gives
about 4.5 W). The mixer gain and the amplitude of each level come from
`rf: tx_levels` in `settings.yaml`, or the defaults of
`../linht-cal/caltab.h`, `-M` is then ignored.

As `linht-tetra`: the SX1255, `hw:SX1255` and the transmit chain belong
to `linht-m17`, without `zmq_proxy`. The menu sends one command a line on
stdin and reads one event a line on stdout.

| Commands | |
|---|---|
| `ptt 1`, `ptt 0` | voice transmission on, off |
| `sms DST TEXT` | an SMS to the callsign DST |
| `freq HZ` | tune, 356 to 511.999969 MHz |
| `power W` | the power level from the next transmission on |
| `quit` | |

| Events | |
|---|---|
| `RX m17 HZ` | receiving |
| `STAT level DBFS`, `STAT tx S s` | once a second |
| `CALL SRC > DST CAN N TYPE XXXX DEC D`, `END FRAMES` | a call starts (DEC: see Encryption), ends |
| `TEXT SRC > DST TEXT` | an SMS came |
| `SIG RESULT SIGNER DST TIME CHECK WARN` | the signature of a signed call, before its `END` |
| `SET power W mixer DB scale S` | a new power level |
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
| `ipc:///tmp/fg_aux_data_in` | from that program | PMT `SOT`, `EOT`, `("SMS" . text)` |
| `ipc:///tmp/fg_aux_data_out` | to that program | PMT dict `src dst type meta [sms]` |

The log on stderr has the lines of gr-m17 (`[M17_DEC] RX start`,
`FN xxxx ... e=`, `RX end`), to follow the calls in it.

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

Received speech comes from the Codec2 synthesis (8 kHz) or, with
`settings: m17: fargan: true`, from FARGAN (16 kHz), a neural synthesis from
the same Codec2 frames (Codec2-mod-neural, a submodule). M17 SET switches it,
also during a call. It takes 8.8 ms of one Cortex-A55 for 20 ms of speech, only
while there is speech, and is 10 ms later than Codec2. What is sent does not
change. `settings: m17: audio_agc: false` switches the level control of the
speech off, for both.

## Encryption

**Disclaimer: encrypted transmissions may be illegal where you are, for
example on the amateur radio bands of many countries, and between
countries (ITU Radio Regulations 25.2A). You are responsible for checking
the local rules before you use this.**

As in the M17 specification, section Encryption Types, and as gr-m17 does
it: AES-CTR with a 128, 192 or 256-bit key, or the scrambler (an LFSR of 8,
16 or 24 bits whose seed is the key). AES is tinier-aes (submodule, public
domain, the commit gr-m17 uses), `m17crypt.c` has the scrambler.

| File / setting | |
|---|---|
| `/var/lib/linht/m17-cipher-keys` | the keys, root only (0600): `aes256 NAME KEY` (64 hex digits, 48 for aes192, 32 for aes128) or `scr16 NAME SEED` (4 hex digits, 2 for scr8, 6 for scr24, not all zero), see `m17_keys.h` |
| `channels.vfo_0.extra.encr_key` | the name of the key of the channel, `null` off (the menu also sets `encrypted`) |

linht-menu writes both (M17 SET, Encryption and Cipher keys). linht-m17
reads them at each transmission and each received call.

- Transmitting: the TYPE has the encryption type and subtype of the key,
  the voice payload is encrypted. AES: the META is the nonce, 32 bits of
  seconds since 2020 and 80 random bits (getrandom), new for each
  transmission, the counter is the nonce and the FN without the end bit.
  So there is no META text or GNSS. A signed stream is signed over the
  encrypted payload, its Authentication and signature frames are not
  encrypted. A key that is named but not in the file, or no random
  numbers: `ERR encryption: ...`, nothing is sent (never in clear
  instead).
- Receiving: a stream of the same kind and length as the key of the
  channel is decrypted, also on late entry (AES: the nonce from the LICH,
  the scrambler from the seed advanced by 128 bits a frame). Otherwise its
  voice stays muted. `CALL` ends with `DEC 1` (decrypted), `DEC -1`
  (encrypted, no fitting key) or `DEC 0` (clear).
- SMS stay clear: M17 has no packet mode encryption.
- M17 has no key identifier: both stations need the same key set for the
  channel.

## Stream signatures

As in the M17 specification 2.2.0, section Digital Signatures: ECDSA
over secp256r1 (NIST P-256), the stream hash is SHA-256 over the tag
`M17-SIG-v2` and the frame number and payload of every frame, up to the
Authentication Frame. `m17sig.c` and `m17sig.h` are the same files as in
gr-m17 (MIT licence), micro-ecc and sha-2 are submodules at the commits
gr-m17 uses.

| File | |
|---|---|
| `/var/lib/linht/m17-sign.key` | the private key, 64 hex characters, root only (0600) |
| `/var/lib/linht/m17-keys` | the public keys this radio trusts, a line each: `CALLSIGN X\|\|Y` (128 hex characters), `#` starts a comment |

`linht-m17 -K` makes the key pair and puts its own public key into
`m17-keys`. The public keys of other stations are added there by hand:
the specification leaves their distribution open. The menu makes the key
with M17 SET, New key (ENT twice, a new key replaces the one others
trust).

Transmitting: with `signed: true` in `channels.vfo_0.extra` and a key,
the LSF has the Signed Stream bit, the last voice frame goes out without
the end of transmission bit, then the Authentication Frame (FN `7FFB`:
signer, destination, seconds since 2020-01-01 UTC), the 4 frames with the
signature `r||s` (FN `7FFC`, `7FFD`, `7FFE`, `FFFF`, the last with the
end bit) and the EOT. Each signature uses a fresh random k. Without a key
the stream goes out unsigned with `ERR signing: no key`. A signed stream
ends itself before its frame number would reach `7FFB` (about 21
minutes).

Receiving: the hash runs from FN 0, the Authentication Frame and the
signature frames are muted. At the end of a signed call `SIG` reports:

- `valid`, `invalid`: checked with the signer's key from `m17-keys`
- `unknown`: no key for the signer
- `missing`: the call ended before all 4 signature frames
- `unverified`: a late entry, a lost frame or one with errors, it cannot
  be checked

The timestamp is checked only against GNSS time (`TimeValid` of
linht-gnssd): within 300 s it is `fresh`, else `old`, a hash seen again
in that window is a `replay`. Without GNSS time it is `untimed`. `WARN`
is `signer` when the signer is not the originator of the call
(Callsign Field 1 of Extended Callsign Data, else SRC).

Tested with the test vector of the specification and on air against
gr-m17, in both directions.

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
After a syncword that does not match well enough the kind of frame is
taken from the best fit when it is clear (correlation 0.8 or more), so
the stream frame right after an LSF (FN 0) is not decoded as a second
LSF. A call starts with a valid LSF, or with one put together from the LICH
(late entry). Its audio is played only then, and only frames with a
Viterbi error up to 30.

## Conformance

`conformance/` has an adapter for the M17 conformance vectors of the
M17 Project: whole transmissions, robustness and baseband through this
receiver and transmitter, with the results.
