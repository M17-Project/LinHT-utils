# nr: noise reduction

Takes noise out of speech with a small neural network, for the radio programs
(`linht-analog`, `linht-m17`, `linht-tetra`, `linht-rade`).

The network is [GTCRN](https://github.com/Xiaobin-Rong/gtcrn) by Xiaobin Rong,
as trained by its authors on the DNS3 data (MIT license, see
`gtcrn_weights.h`). `gtcrn.c` is an implementation of its streaming version in
plain C without libraries. Its output is the same as the original's, the
difference is 48 dB below the signal (16 bit samples).

| | |
|---|---|
| Weights | 48000, half of them fixed band filters |
| Blocks | 256 samples at 16 kHz, 16 ms |
| Delay | 35 ms with the resampling |

`nr.c` puts it into an audio stream at 48, 16 or 8 kHz. What the network takes
for noise is lowered by 24 dB at most (`FLOOR`), complete silence sounds like a
fault.

`export.py` makes `gtcrn_weights.h` from a clone of GTCRN, it needs PyTorch:

    python3 export.py path/to/gtcrn
