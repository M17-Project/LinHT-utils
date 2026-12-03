/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * linht-acelp-play: decode TETRA speech frames in ETSI serial format
 * (tetra_rx -s: per frame 138 16-bit words, the BFI and then the 137
 * bits) with OpenACELP and write 8 kHz 16-bit PCM to stdout.
 * Usage: linht-acelp-play FILE_OR_FIFO
 */
#include <stdint.h>
#include <stdio.h>
#include <openacelp.h>

int main(int argc, char **argv)
{
    FILE *in;
    oa_dec_t dec;
    int16_t w[1 + OA_FRAME_BITS];
    uint8_t bits[OA_FRAME_BITS];
    int16_t pcm[OA_FRAME_SAMPLES];

    if (argc != 2) {
        fprintf(stderr, "usage: linht-acelp-play FILE\n");
        return 2;
    }
    in = fopen(argv[1], "rb");
    if (!in) {
        perror(argv[1]);
        return 1;
    }
    oa_dec_init(&dec, &oa_tables_tetra);
    while (fread(w, sizeof(w[0]), 1 + OA_FRAME_BITS, in) == 1 + OA_FRAME_BITS) {
        for (int i = 0; i < OA_FRAME_BITS; i++)
            bits[i] = w[1 + i] != 0;
        oa_dec_frame(&dec, bits, w[0] != 0, pcm);
        if (fwrite(pcm, sizeof(pcm[0]), OA_FRAME_SAMPLES, stdout) != OA_FRAME_SAMPLES)
            break;
        fflush(stdout);
    }
    fclose(in);
    return 0;
}
