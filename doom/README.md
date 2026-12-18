# linht-doom

Doom on the LinHT, in EXTRA > GAMES of linht-menu:
[doomgeneric](https://github.com/ozkl/doomgeneric) (a submodule, unchanged)
with the display, the keypad and the loudspeaker of the radio.

| Key | |
|---|---|
| arrows | walk, turn (P1, P2) |
| PTT | fire |
| button below PTT | open doors, switches |
| `*` `#` | step to the left, to the right |
| 1 to 7 | weapons |
| 8 | the map |
| 0 | walk or run, it runs at the start |
| ENT, ESC | select, menu. ENT also says yes to a question |
| ESC held for 2 s | leave Doom |

It also leaves after 5 minutes without a key.

The game data is [Freedoom](https://freedoom.github.io) Phase 1
(`/usr/share/games/doom/freedoom1.wad`, recipe `freedoom`). Your own game data
as `/var/lib/linht/doom/doom.wad` is used instead. Saved games are in that
folder too.

Sound effects, no music. The 320 x 200 picture becomes 160 x 120, so small
text is hard to read. `kill -USR1 $(pidof linht-doom)` saves
`/tmp/linht-doom.png`.

`linht-doom.service` conflicts with the menu, and starts it again at its end,
also after a crash. The code here is GPL-2.0-or-later, as Doom's.
