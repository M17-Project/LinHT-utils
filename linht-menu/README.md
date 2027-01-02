# linht-menu

The main menu of the LinHT, started at boot. It draws on the 160x128
display with raylib (DRM), reads the keypad, runs the radio modes and the
calibration as child programs and keeps the settings in
`/usr/share/linht/settings.yaml`.

The look follows the FART field UI: the Terminus 6x12 bitmap font
(`font6x12.h`, Latin-1, Latin Extended-A and Cyrillic in
`font6x12_ext.h`), a 9-colour palette, a 12 px header (callsign, clock,
GNSS, battery) and a 12 px footer with the key hints.

## Keys

Arrows move, 1..9 open a cell directly, ENT opens, ESC goes back. The
first key after the display went dark only lights it. Text is typed with
T9 (`#` switches the mode).

**Keypad lock:** hold `*` (the padlock on the key) for 1.5 s, then ENT
confirms. The same unlocks. A short `*` acts when it is let go. While the
keys are locked, all keys and PTT do nothing, in every screen and radio
mode. A key lights the display for 2 s and says how to unlock, and a padlock is in
the top line. EXTRA (apps, tests, games) is not locked. The lock stays when
the menu starts again (after FART or Doom), not after a restart of the
radio.

## Main menu

| Cell | |
|---|---|
| 1 RADIO | the radio modes, see below |
| 2 FART | the IP packet network FART, with its own screen |
| 3 MSG | the M17 SMS, TETRA SDS and DAPNET pages received and sent, `/var/lib/linht/messages.db` (the menu makes its table at the first message). New message asks the mode it goes out with (M17, TETRA DMO, TETRA TMO, DAPNET not yet), the last choice is kept. ENT on a received SMS or SDS replies in its mode |
| 4 GNSS | the receiver, fix, position and altitude, from linht-gnssd |
| 5 SPECTR | a spectrum and waterfall over 500, 250 or 125 kHz, 10 dB per division, 15 while a signal needs it |
| 6 LOG | what the radio heard and sent, newest first, in `/home/log/log.db` (it stays over updates): calls of M17 (CAN, payload, via, position, META text) and TETRA (talker, call type, cell with location area or DMO channel, bad voice frames, each talker a row), own transmissions (FM too), RADE signals from squelch opening to closing (FM squelch openings are not logged), DMR calls on both slots, YSF, D-STAR, NXDN and dPMR calls, DAPNET pages, APRS packets, FT8/FT4/WSPR decodes, one row per RS41. ENT shows all of an entry, P1 deletes it. `log.c` writes it, the web UI's Log lists, exports (CSV, ADIF) and deletes |
| 7 SETUP | the settings below |
| 8 SYSTEM | image version, kernel, uptime, CPU, free memory and storage, USB network |
| 9 POWER | battery, charger, USB input, from linht-chargerd, and the run mode of the chip |
| SATS | amateur satellite passes from `/var/lib/linht/tle.txt` (`linht-tle-fetch` updates it) |
| CARI | the radio as a CARI 2.1 slave for a master on the network (linht-cari) |
| EXTRA | a tone generator, screenshots, tests and games, see below |

The header shows the satellite icon only when GNSS is on in Setup, and
`--` for the battery until linht-chargerd has a value.

**Run mode:** the menu sets the speed of the chip by itself. LD/625
(processor 0.9 GHz, memory 625 MT/s, lower voltage) while it waits and for
FM, AM, SSB, the signalling modes, RS41 and M17 without FARGAN: 450 mW
instead of 618 mW with the display dark. OD (1.7 GHz) for M17 with FARGAN,
TETRA, RADE, FT8/WSPR, CARI, FART, EXTRA, the spectrum and while
transmitting. POWER shows it.

## Radio modes

| Mode | Program | |
|---|---|---|
| FM, AM, USB, LSB | `linht-analog` | AM receives only |
| M17 | `linht-m17 -R` | voice, SMS (`#`), stream signing |
| TETRA DMO, TETRA TMO | `linht-tetra` | voice, SDS (`#`) |
| RADE2 | `linht-rade` | RADE V2, the neural speech modem of FreeDV, shows the SNR and the frequency error of what it receives, `*` sets the power |
| RS41 | `linht-sonde` | receives Vaisala RS41 radiosondes (weather balloons, 400 to 406 MHz), does not transmit: serial number, height with climb rate, distance, bearing and elevation from the own position (GNSS, else Setup's QTH), latitude and longitude |
| FT8/FT4/WSPR | `linht-ft8` | receives FT8, FT4 and WSPR (`*` steps through them), does not transmit: the last decodes with time, SNR and message, 432.174 MHz to start with (WSPR: 432.300 MHz) |
| APRS | `linht-aprs` | receives APRS at 1200 bit/s, does not transmit: the last stations with distance and bearing from the own position, messages to the own callsign go to MSG. 437.825 MHz to start with (the ISS when its packet is on UHF) |
| DMR | `linht-dmr` | DMR signalling, no voice, does not transmit: the last two calls (slot, talk group or unit, colour code, encrypted, emergency) with the caller from Contacts or RadioID, else the talker alias or the ID |
| YSF | `linht-ysf` | System Fusion signalling, no voice: callsigns, group or individual, DG-ID, the repeaters |
| D-STAR | `linht-dstar` | D-STAR signalling, no voice: MY, YOUR, RPT1, RPT2 and the slow data text |
| NXDN | `linht-nxdn` | NXDN48 signalling, no voice: RAN, unit and group IDs |
| dPMR | `linht-dpmr` | dPMR signalling, no voice: called and calling ID, colour code, emergency |
| DAPNET | `linht-dapnet` | receives the pages of the amateur paging network (POCSAG, 439.9875 MHz in most of Europe), does not transmit. Pages to the own RICs and to the chosen news rubrics go to MSG, the others are only counted |

All of them open `hw:SX1255` themselves, so `linht-zmq-proxy` is stopped
while they run. The menu sends one command a line on their stdin (`ptt 1`,
`freq HZ`, `power W` and others) and reads one event a line on their
stdout (`CALL`, `TEXT`, `SIG`, `TX on` and others): see the READMEs of the
programs.

On a mode screen: up and down tune by the step, left and right change the
step, 0..9 type a frequency (`*` is the point), PTT transmits (only from
420 to 450 MHz). `*` opens the settings window of the mode:

- FM SET: width, squelch, repeater shift, RX and TX tone (CTCSS, DCS),
  TX power, pre- and de-emphasis, microphone gain. `#` held sends
  1750 Hz (3 s at most), also without PTT. Squelch 0 is always open, 1 to 9
  open from about 2, 3, 4.5, 6, 8, 10, 12, 15 and 18 dB of audio S+N/N
  (see `../linht-analog`).
- M17 SET: CAN, destination, META (none, text, GNSS), META text, TX
  power, FARGAN (the neural voice for received speech) on or off, signing
  on or off, New key (ENT twice: a new key replaces the one others trust).
- M17 SET, Encryption and Cipher keys: named AES keys (128, 192, 256 bits)
  and scrambler seeds (8, 16, 24 bits) in `/var/lib/linht/m17-cipher-keys`,
  one of them for the channel (`channels.vfo_0.extra.encr_key`), RX and TX.
  Switching it on shows a warning to confirm, the TX bar says "TX
  encrypted". No META then, SMS stay clear. **Encrypted transmissions may be
  illegal where you are, for example on the amateur bands of many
  countries: you are responsible for checking the local rules.**
- TETRA SET: MCC, MNC, colour code, own ISSI (0: the DMR ID of Setup),
  group, TMO timeslot, TX power, noise reduction, the cipher keys for
  receiving (`/var/lib/linht/tetra-keys`) and TX cipher: DMO transmissions
  encrypted with one of the SCKs (`tetra: tx_cipher`, 0 off). Switching TX
  cipher on shows a warning to confirm, and the TX bar says "TX encrypted".
  **Encrypted transmissions may be illegal where you are, for example on
  the amateur bands of many countries: you are responsible for checking
  the local rules.**
- DAPNET SET: the own RICs (pager addresses) and the news rubrics (1 to
  95, sent to RIC 1000 + rubric) whose pages are kept, numbers with `*` as
  the comma, `settings: dapnet: rics, rubrics`.
- AM, USB, LSB and RADE2 have no window: `*` steps through what the mode has of
  the low and high edge of the audio filter, the TX power and the noise
  reduction, left and right change it, ESC undoes.

Ringtones: Setup > SMS tone is the sound of a message that arrives (M17 SMS,
TETRA SDS, a DAPNET page), also while the display is off. The display lights up,
an envelope stays in the header until the message is read, and the bottom line
of the mode window says "new message, ENT read": ENT opens it, ESC goes back to
the mode. During a call it waits for the end,
a new call, PTT or any key stops it. Own ones are files in
`/var/lib/linht/ringtones`, the file manager of the web interface
(http://10.17.17.17) can put them there: MP3, OGG or WAV (up to 5 MB, the first
30 s are played), or RTTTL, the format of the Nokia days, as `NAME.rtttl` or
`NAME.txt` (`name:d=4,o=6,b=200:e,e,f,g`, 12 s at most). The file's name is the
name in Setup.

Noise reduction (`../nr`, a small neural network) is a setting of each mode:
RX cleans what is received (FM, AM, USB, LSB), TX the microphone. It is off at
first, "NR" next to the name of the mode says that it is on. It adds 35 ms of
delay. AM, USB and LSB share the setting.

The line below the frequency: the level of the received channel, 3 dB a
block from the noise of the receiver on, not calibrated in S units, the AGC
does not change it. In FM the white mark is the squelch setting (0 to 9,
the squelch itself listens to the noise, not to the level). On the right the
position of the volume knob, the loudspeaker is red when it is off. The
programs say the level 10 times a second, the display is drawn only when a
block changes.

Each mode keeps its own TX power level (see linht-cal and `caltab.h`).
The M17 screen shows the result of a signed call in its last row.

## MEM

The channels of the web UI's Channels page (`/var/lib/linht/channels.db`, up to 5000). In a receive
screen ENT held for a second switches between the frequency (VFO) and the channels; a short press
does what it always did.

- The channel's name stands where the frequency is, `CH 3/8` beside it, the receive frequency to the
  hertz below, a repeater's transmit frequency under that. A white M on blue in the header says MEM.
- Up and down: the next or the previous channel, in the order of the Channels page. A channel of
  another mode starts that mode.
- Left or right: the list of channels (number, mode, name, frequency), ENT uses one.
- Digits and ENT: a channel by its number.
- ESC leaves the mode, ENT held goes back to the VFO: its mode, frequencies and settings as they were.
- A channel's settings are given to the mode's program as its arguments and do not change the VFO's:
  FM shift (TX minus RX), bandwidth, squelch, tones, power; M17 destination, CAN, META (linht-m17
  `-O`); TETRA MCC, MNC, colour code, timeslot, GSSI; SSB and AM the audio band; FT8 the submode. A
  channel without a TX frequency (0) only receives.
- Channels are made in the web UI only. The channel last used is kept (`mem_last` in `menu-state`).

## FART

[FART](https://github.com/M17-Project/FART) has its own screen, the field
UI (`fart-field-ui`, see its manual). Two programs cannot share the
display, so `fart.c` writes the configuration and starts
`linht-fart-ui.service` (meta-linht-software, recipe `fart`). systemd then
ends the menu, and starts it again when the UI ends, also after a crash.
`fartd` (`linht-fart.service`) runs only as long as the UI does.

ESC on one of the four tabs of the UI goes back to the menu after a
question. The PTT held for 1.5 s switches the link on, and with it the
transmitter, which is off at the start. FART does not open with the
callsign of a fresh image.

At every start the menu puts in the callsign and the frequency correction
of the LinHT, so a change of these two in the UI lasts until the next
start. Frequency, profile and power are those of the UI. Only before its
first start they come from `settings: fart` (`freq`, `profile`,
`tx_level`). The files are in `/var/lib/linht-fart`, with the secret key
of the station (`station.key`).

## EXTRA

The `#` tile: apps, tests and games, left and right change the page. The
tests and games have the whole display (`extra.c`), they draw into their own
picture, so they can be tested on a PC without raylib.

- Signal (its entry in `xpage` of `menu.c` is commented out until it has been
  measured): an RF signal generator (`linht-siggen`), 420 to 450 MHz, 0.1 to
  5 W: a carrier, a carrier with an FM tone, or a sweep of up to 100 kHz. ENT
  switches the output. **There is no time limit and no PTT**, a red box says
  so while it transmits, the display stays lit. The output goes off with ENT
  or ESC, when the menu ends, and above 85 degrees C of the CPU.
- Tone: an audio generator to the speaker, 20 Hz to 20 kHz, sine, square or a
  sweep from 100 Hz in 5 s. The volume knob sets the level.
- Pictures: the screenshots. **The button below PTT held, then up, saves one**
  on any screen of the menu, the display blinks. They are PNG files in
  `/var/lib/linht/pictures`, other PNG files copied there are shown too. Left
  and right go through them, `#` deletes one after a question.
- FART Racer: a kart race against two others (`racer.c`, sounds `racer_snd.c`).
  4 and 6 or left and right steer, 8 or down brakes, the kart accelerates by
  itself. Coins are ammunition, four at most: 2 or up fires a QRM shell (2
  coins), 5 the flashlight of a Baofeng (1), 0 drops oil (2), PTT is the turbo
  with its cloud (4). PTT transmits nothing here. `#` switches the music of the
  title off. The title left alone for 8 s starts a demo race.
  - Tracks (table `trk`): SOTA HILLS, DXPEDITION (islands, piers, a jump),
    GREYLINE (a highway that crosses itself, boosts), AURORA (hairpins, a
    frozen lake), MOONBOUNCE (low gravity, crevasses), CONTEST CITY (streets,
    three crossings) and WATERFALL (a road in space without edges). On
    PILE-UP the others drive the racing line, work together, and a hit by a
    shell takes all coins. A track is a list of points with the radius of the corner, the
    width and what the road is from there on.
  - Levels (table `lev`), up and down next to the driver: QRP (easy), QSO,
    CONTEST and PILE-UP. On the last two the others get ammunition over time,
    attack more and block, shells and flashlight cost a coin more, and there are
    oil spills, QRM (noise in the picture), QSB (it fades) and wild ionosondes,
    in PILE-UP the Woodpecker too.
  - The best times of each track and level are in `/var/lib/linht/racer-best`.
    `dev/racer_assets.py` makes the pictures. The title picture
    (`assets/racer-title.png`) is by OE3ANC.
- Blocks and Snake: the arrows, or 2 4 6 8 as a joypad. In Blocks up or 5
  turns, down is faster, ENT, 0 or PTT drops. ESC pauses, ESC again leaves.
  The best scores are in `/var/lib/linht/extra-scores`.
- Doom: `linht-doom` (`../doom`), it takes over the display as FART does.
- Memory: RAM (one core) and eMMC speed, the eMMC is only read. About 4.2 GB/s
  reading, 5 GB/s writing, 150 ns for an access, eMMC 330 MB/s.
- CPU A55: [CoreMark](https://github.com/eembc/coremark) (submodule
  `coremark`, `linht-coremark`) on one core, then on both, about 40 s. About
  6300 and 11400 on the LinHT.
- CPU M33: the same CoreMark as the firmware of the Cortex-M33
  (`../coremark-m33`), about 20 s: 698 at 250 MHz, 2.79 per MHz. The clock is
  raised for the test only, it is 67 MHz otherwise. Not while FART uses the M33.
- Stress: both cores at full load with a small software renderer
  (`render3d.c`), seven scenes from a wireframe to ray marching, 12 s each,
  then again with antialiasing (AA, four points a pixel). 1 to 7 or the arrows
  hold one scene, `#` switches AA, ENT goes on. The header shows the time
  to render a frame and the frames per second (the display makes about 24),
  below are the temperature and the power that the radio uses. It stops at
  90 degrees C or below 10 % battery.

## Setup

Callsign (ENT edits it), DMR ID (type it, ENT takes it), display off
after, display brightness, keypad light, keypad brightness, RX AGC, GNSS
(the receiver on or in standby), time from GNSS, time from network
(ENT: `linht-clock` asks a time server once, the PC has to share its internet
over USB), time zone, QTH
(Maidenhead locator), QTH altitude, and Calibration (see
`../linht-cal/README.md`). ESC saves.

The callsign is the station's, for all modes: `settings: callsign`. The
header, the M17 source and signer and both boot splashes use it. Settings
files without it fall back to `channels.vfo_0.extra.src`. When it changes,
the radio's own M17 public key moves to the new callsign in `m17-keys`.

The DMR ID and the TETRA ISSI are the station's too: `settings: dmr_id`
and `settings: tetra_issi`. With `tetra_issi: 0` TETRA uses the DMR ID as
the own ISSI, another number is used as it is. Without both nothing is
transmitted in TETRA. Settings files without `tetra_issi` fall back to
`tetra: issi`, those without `dmr_id` show the ISSI as the DMR ID. An ISSI
equal to the old DMR ID becomes 0 when the DMR ID is changed, so that it
follows.

## Files

| File | |
|---|---|
| `/usr/share/linht/settings.yaml` | `settings:` blocks `fm`, `ssb`, `m17`, `display`, `keyboard`, `gnss`, `qth`, `rx_agc`, `rf` (the calibration), `callsign`, `dmr_id`, `tetra_issi`, `timezone`, the `tetra:` section and `channels.vfo_0.extra` (CAN, destination, META, signed) |
| `/var/lib/linht/menu-state` | the frequency of each mode and the last mode |
| `/var/lib/linht/messages.db` | the messages (SQLite) |
| `/home/log/log.db` | the LOG (SQLite, table `log`, see `log.h`), made at the first entry |
| `/var/lib/linht/m17-meta-text` | the M17 META text |
| `/var/lib/linht/tle.txt` | the TLEs of SATS |

The menu writes a setting in place: the other lines, the indentation and
the comments stay.

## Service

`linht-menu.service` starts the menu as soon as the root file system is
writable, about 1.5 s after the kernel start, and it is on the display
about 2 s after the kernel start. It starts next to psplash and waits
itself until that has switched the display on, 3 s at most. It does not
wait for D-Bus, linht-chargerd or linht-gnssd, which are ready about half
a second later: the menu asks them five times a second until they answer,
after 10 s once a second, and opens the keypad when it is
there. Without a display the menu exits with an error and systemd starts
it again 2 s later. The systemd watchdog (20 s) restarts a menu whose loop
hangs, and `linht-tx-off` switches the transmitter off whenever the menu
stops.

`linht-keypad-dark.service` keeps the keypad light off until a program
lights it.

The display is drawn only when something changes, or once a second for
the clock and the battery, and not at all while it is dark. This keeps
the CPU and the SPI traffic, which the receiver can hear, low.

`kill -USR1` makes the next frame a screenshot in `/tmp/linht-menu.png`
(`linht-screenshot` does that).

## Build

`make` on the LinHT (raylib, libsystemd, SQLite, libsx1255,
liblinht-ctrl, libpredict, libm17-t9 and ALSA are in the image).
`make install` also installs `linht-tle-fetch` and the two units.
