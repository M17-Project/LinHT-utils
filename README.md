# LinHT-utils

Programs and scripts for the LinHT handheld transceiver: the charger and GNSS daemons, the menu, the
M17, TETRA and analog voice programs, calibration, GPIO and test tools. Each directory builds on its
own with its Makefile, and the Yocto recipes of the LinHT image build them from this repository.

## Licence

LinHT-utils is free software: you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation, either version 3 of the
License, or (at your option) any later version. See [LICENSE](LICENSE) for the full text.

SPDX-License-Identifier: `GPL-3.0-or-later`

Two parts have their own licence, written in the header of their files:

- `linht-m17/m17sig.c` and `linht-m17/m17sig.h` are under the MIT licence, so that other M17
  programs can use the same two files.
- `linht-menu/font6x12.h` and `linht-menu/font6x12_ext.h` are derived from the Terminus Font and are
  under the SIL Open Font License 1.1, see
  [linht-menu/assets/font6x12-OFL.txt](linht-menu/assets/font6x12-OFL.txt).

The submodules in `linht-m17/` (Codec2-mod, micro-ecc, sha-2) keep the licences of their own
repositories.
