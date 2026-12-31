// EglantinePS5 - decodes a stereo ATRAC9 file (.at9) to a 16-bit WAV with LibAtrac9: the check of at9enc.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The WAV holds everything the decoder gives, the encoder's delay (256 samples) and the padding
// at the end included. For each octave it also prints the energy of the decoded spectrum against
// that of the quantizer's steps (step squared / 12): the noise the file was coded with, which can
// be told without its source.

#include "libatrac9.h"
#include "structures.h"
#include "tables.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t u32(const unsigned char *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

int main(int argc, char **argv)
{
    if (argc != 3)
    {
        fputs("usage: at9dec in.at9 out.wav\n", stderr);
        return 2;
    }
    FILE *in = fopen(argv[1], "rb");
    if (in == NULL || fseek(in, 0, SEEK_END) != 0)
        return fprintf(stderr, "at9dec: cannot open %s\n", argv[1]), 1;
    const long size = ftell(in);
    rewind(in);
    unsigned char *file = calloc((size_t)size + 16, 1);
    if (file == NULL || fread(file, 1, (size_t)size, in) != (size_t)size || size < 12 || memcmp(file, "RIFF", 4) != 0)
        return fprintf(stderr, "at9dec: cannot read %s\n", argv[1]), 1;
    fclose(in);

    unsigned char *config = NULL, *data = NULL;
    long data_size = 0;
    for (long at = 12; at + 8 <= size; at += 8 + (long)u32(file + at + 4) + (u32(file + at + 4) & 1))
    {
        if (memcmp(file + at, "fmt ", 4) == 0)
            config = file + at + 8 + 44;
        if (memcmp(file + at, "data", 4) == 0)
        {
            data = file + at + 8;
            data_size = (long)u32(file + at + 4);
            break;
        }
    }
    Atrac9Handle *decoder = Atrac9GetHandle();
    Atrac9CodecInfo info;
    if (config == NULL || data == NULL || data + data_size > file + size || Atrac9InitDecoder(decoder, config) != 0 ||
        Atrac9GetCodecInfo(decoder, &info) != 0 || info.channels != 2 || info.channelConfigIndex != 2)
        return fprintf(stderr, "at9dec: %s is not a stereo ATRAC9 file\n", argv[1]), 1;

    FILE *out = fopen(argv[2], "wb");
    const long superframes = data_size / info.superframeSize;
    const uint32_t bytes = (uint32_t)(superframes * info.framesInSuperframe * info.frameSamples * 4);
    const uint32_t rate = (uint32_t)info.samplingRate;
    const uint32_t header[11] = {0x46464952, 36 + bytes, 0x45564157, 0x20746d66, 16, 2 << 16 | 1,
                                 rate, rate * 4, 16 << 16 | 4, 0x61746164, bytes};
    if (out == NULL || fwrite(header, 4, 11, out) != 11)
        return fprintf(stderr, "at9dec: cannot write %s\n", argv[2]), 1;
    double signal[16] = {0}, noise[16] = {0};
    long frames = 0;
    for (long s = 0; s < superframes; s++)
    {
        int offset = 0;
        for (int i = 0; i < info.framesInSuperframe; i++, frames++)
        {
            short pcm[2 * MAX_FRAME_SAMPLES];
            int used = 0;
            const int error = Atrac9Decode(decoder, data + s * info.superframeSize + offset, pcm, &used);
            offset += used;
            if (error != 0 || offset > info.superframeSize)
                return fprintf(stderr, "at9dec: frame %ld: error %d, %d bytes\n", frames, error, offset), 1;
            fwrite(pcm, 4, (size_t)info.frameSamples, out);
            const Block *block = &decoder->Frame.Blocks[0];
            for (int c = 0; c < 2; c++)
                for (int u = 0; u < block->QuantizationUnitCount; u++)
                {
                    const Channel *channel = &block->Channels[c];
                    const int fine = channel->PrecisionsFine[u];
                    const double step = SpectrumScale[channel->ScaleFactors[u]] *
                                        (fine > 0 ? QuantizerFineStepSize[fine] : QuantizerStepSize[channel->Precisions[u]]);
                    for (int k = QuantUnitToCoeffIndex[u]; k < QuantUnitToCoeffIndex[u + 1]; k++)
                    {
                        const int octave = (int)floor(log2((k + 0.5) * rate / 2 / info.frameSamples / 125)) + 1;
                        signal[octave < 0 ? 0 : octave] += channel->Spectra[k] * channel->Spectra[k];
                        noise[octave < 0 ? 0 : octave] += step * step / 12;
                    }
                }
        }
    }
    if (fclose(out) != 0)
        return fprintf(stderr, "at9dec: cannot write %s\n", argv[2]), 1;
    printf("%ld frames, no errors; signal / quantizer noise by octave (dB):", frames);
    for (int o = 0; o < 9; o++)
        if (signal[o] > 0)
            printf(" %d-%d:%.1f", o != 0 ? 125 << (o - 1) : 0, 125 << o, 10 * log10(signal[o] / noise[o]));
    puts("");
    return 0;
}
