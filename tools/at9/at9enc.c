// EglantinePS5 - a small ATRAC9 encoder for the home screen's music (sce_sys/snd0.at9).
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// WAV (48 kHz stereo) in, RIFF ATRAC9 out: the container, the configuration and the choices in
// the bitstream are those of the snd0.at9 the app has shipped so far. The bitstream is the one
// LibAtrac9's decoder reads (third_party/libatrac9, MIT): its tables, codebooks and gradient code
// are linked, not copied, and every superframe written is decoded with it before the file is saved.
//
// How a frame (256 samples, both channels) is coded here:
//  - left and right each on their own, no band extension and no intensity stereo;
//  - the scale factors are the smallest that hold each unit (a unit well below its masking
//    threshold gets one large enough to quantize to zero);
//  - ATRAC9 has no word lengths in the stream: they follow from the scale factors and a
//    "gradient" of a few numbers. Nearly every useful gradient is tried; the noise it gives is
//    measured against a masking threshold, and the best one is kept for each size in bytes;
//  - the frames of a superframe share its bytes: the split with the least noise is taken;
//  - the bandwidth is a superframe's own: high bands are left out when the rest gains by it.

#include "bit_allocation.h"
#include "huffCodes.h"
#include "libatrac9.h"
#include "structures.h"
#include "tables.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum
{
    N = 256,              // samples in a frame at 48 kHz
    FRAMES = 4,           // frames in a superframe
    RATE = 48000,
    DELAY = N,            // the first frame only completes the overlap: 256 samples come before the sound
    MAX_UNITS = MAX_QUANT_UNITS,
    MAX_PRECISION = 30,   // LibAtrac9's fine step table ends there
    MAX_BYTES = 512,      // of a frame: 255 kbit/s, 1.5 times its share
    TOO_MANY = 1 << 20,   // bits of what cannot be coded
};

static void die(const char *what, const char *detail)
{
    fprintf(stderr, "at9enc: %s%s%s\n", what, detail != NULL ? ": " : "", detail != NULL ? detail : "");
    exit(1);
}

static void *allocate(size_t count, size_t size)
{
    void *memory = calloc(count != 0 ? count : 1, size);
    if (memory == NULL)
        die("out of memory", NULL);
    return memory;
}

// --- WAV ---------------------------------------------------------------------------------------

typedef struct
{
    float *samples; // left, right, left, ... in 16-bit units
    long long length;
} Sound;

static uint32_t get(const unsigned char *p, int bytes)
{
    uint32_t value = 0;
    for (int i = 0; i < bytes; i++)
        value |= (uint32_t)p[i] << (8 * i);
    return value;
}

static Sound read_wav(const char *path)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL)
        die("cannot open", path);
    unsigned char header[12], chunk[8], format[40];
    int tag = 0, bits = 0, align = 0;
    if (fread(header, 1, 12, file) != 12 || memcmp(header, "RIFF", 4) != 0 || memcmp(header + 8, "WAVE", 4) != 0)
        die("not a WAV file", path);
    for (;;)
    {
        if (fread(chunk, 1, 8, file) != 8)
            die("no \"data\" chunk", path);
        const uint32_t size = get(chunk + 4, 4);
        if (memcmp(chunk, "data", 4) == 0)
        {
            if (tag == 0)
                die("no \"fmt \" chunk before the data", path);
            unsigned char *raw = allocate(size, 1);
            const long long length = (long long)(fread(raw, 1, size, file) / (size_t)align);
            fclose(file);
            Sound sound = {allocate((size_t)length * 2, sizeof(float)), length};
            const int bytes = bits / 8;
            for (long long i = 0; i < length * 2; i++)
            {
                const uint32_t word = get(raw + i * bytes, bytes);
                float value;
                if (tag == 3)
                {
                    memcpy(&value, &word, 4);
                    value *= 32768.0f;
                }
                else
                    value = (float)((double)(int32_t)(word << (32 - bits)) / 65536.0);
                if (!isfinite(value))
                    die("holds a sample that is not a number", path);
                sound.samples[i] = fminf(fmaxf(value, -32768.0f), 32767.0f);
            }
            free(raw);
            return sound;
        }
        if (memcmp(chunk, "fmt ", 4) == 0)
        {
            memset(format, 0, sizeof(format));
            const uint32_t part = size < sizeof(format) ? size : (uint32_t)sizeof(format);
            if (size < 16 || fread(format, 1, part, file) != part)
                die("damaged \"fmt \" chunk", path);
            tag = (int)get(format, 2);
            align = (int)get(format + 12, 2);
            bits = (int)get(format + 14, 2);
            if (tag == 0xfffe && size >= 40)
                tag = (int)get(format + 24, 2);
            if (get(format + 2, 2) != 2 || get(format + 4, 4) != RATE)
                die("must be 48000 Hz stereo", path);
            if (!((tag == 1 && (bits == 16 || bits == 24 || bits == 32)) || (tag == 3 && bits == 32)) ||
                align != bits / 4)
                die("must be 16, 24 or 32-bit PCM or 32-bit float", path);
            fseek(file, (long)(size - part + (size & 1)), SEEK_CUR);
        }
        else if (fseek(file, (long)(size + (size & 1)), SEEK_CUR) != 0)
            die("damaged", path);
    }
}

// --- Transform ---------------------------------------------------------------------------------

static double g_dct[N][N];

static void init_transform(void)
{
    for (int n = 0; n < N; n++)
        for (int k = 0; k < N; k++)
            g_dct[n][k] = 2.0 / N * cos(3.14159265358979323846 / N * (n + 0.5) * (k + 0.5));
}

// The transform LibAtrac9's RunImdct() undoes: 512 windowed samples, folded, then a DCT-IV.
static void forward_mdct(const double *in, float *out)
{
    const int half = N / 2;
    const double *window = MdctWindow[2];
    double folded[N], sum[N] = {0};
    for (int i = 0; i < half; i++)
    {
        folded[i + half] = window[i] * in[i] - window[N - 1 - i] * in[N - 1 - i];
        folded[i] = -window[half - 1 - i] * in[N + half + i] - window[half + i] * in[N + half - 1 - i];
    }
    for (int n = 0; n < N; n++)
        for (int k = 0; k < N; k++)
            sum[k] += folded[n] * g_dct[n][k];
    for (int k = 0; k < N; k++)
        out[k] = (float)sum[k];
}

// --- Masking -----------------------------------------------------------------------------------

static double g_spread[MAX_UNITS][MAX_UNITS]; // [masker][masked]
static double g_quiet[MAX_UNITS];             // energy per coefficient that is not heard

static double bark(double hz)
{
    return 13.0 * atan(0.00076 * hz) + 3.5 * atan(hz * hz / (7500.0 * 7500.0));
}

static void init_masking(void)
{
    double z[MAX_UNITS];
    for (int u = 0; u < MAX_UNITS; u++)
    {
        const double low = QuantUnitToCoeffIndex[u] * (RATE / 2.0) / N;
        const double high = QuantUnitToCoeffIndex[u + 1] * (RATE / 2.0) / N;
        z[u] = bark((low + high) / 2);
        // The lowest threshold of hearing in the unit (Terhardt), full scale taken as 96 dB, 10 dB
        // to spare, never below the noise of the 16 bits the decoder writes.
        double quiet = 45.0; // no more than that: what is loud up there is coded
        for (double hz = low + 30; hz < high; hz += 30)
        {
            const double k = hz / 1000;
            quiet = fmin(quiet, 3.64 * pow(k, -0.8) - 6.5 * exp(-0.6 * (k - 3.3) * (k - 3.3)) + 1e-3 * k * k * k * k);
        }
        g_quiet[u] = pow(10.0, (quiet - 6 - 10) / 10) + 6.5e-4;
    }
    for (int a = 0; a < MAX_UNITS; a++)
        for (int b = 0; b < MAX_UNITS; b++)
        {
            const double distance = z[b] - z[a];
            const double loss = distance < 0 ? -27.0 * distance : 12.0 * distance;
            // Low sounds are rather tones, which hide less than noise does.
            g_spread[a][b] = pow(10.0, -(loss + 20.0 - 0.3 * z[b]) / 10);
        }
}

// The energy (per coefficient) of the noise each unit hides. "before" is the same of the frame
// before, NULL for none: noise spreads over the whole frame and may be heard ahead of an attack,
// so an attack hides less (by up to 15 dB).
static void masking(const float *x, const double *before, double *own, double *mask, double *energy)
{
    for (int u = 0; u < MAX_UNITS; u++)
    {
        double sum = 0;
        for (int k = QuantUnitToCoeffIndex[u]; k < QuantUnitToCoeffIndex[u + 1]; k++)
            sum += (double)x[k] * x[k];
        energy[u] = sum / QuantUnitToCoeffCount[u];
    }
    for (int u = 0; u < MAX_UNITS; u++)
    {
        double sum = 0;
        for (int a = 0; a < MAX_UNITS; a++)
            sum += energy[a] * g_spread[a][u];
        own[u] = sum;
        mask[u] = fmax(before != NULL ? fmin(sum, fmax(8 * before[u], sum / 30)) : sum, g_quiet[u]);
    }
}

// --- Bits --------------------------------------------------------------------------------------

typedef struct
{
    unsigned char *data;
    int position;
} Writer;

static void put(Writer *w, uint32_t value, int bits)
{
    for (int i = bits - 1; i >= 0; i--, w->position++)
        if (value >> i & 1)
            w->data[w->position >> 3] |= (unsigned char)(0x80 >> (w->position & 7));
}

static int huffman_index(const HuffmanCodebook *book, int value)
{
    return value & ((1 << book->ValueBits * book->ValueCount) - 1);
}

static int huffman_bits(const HuffmanCodebook *book, int value)
{
    const int bits = book->Bits[huffman_index(book, value)];
    return bits != 0 ? bits : TOO_MANY;
}

static void put_huffman(Writer *w, const HuffmanCodebook *book, int value)
{
    const int index = huffman_index(book, value);
    put(w, book->Codes[index], book->Bits[index]);
}

// Some neighbouring coefficients as the one value of a codebook, the first in the low bits.
static int pack(const int *q, const HuffmanCodebook *book)
{
    int value = 0;
    for (int j = 0; j < book->ValueCount; j++)
        value |= (q[j] & ((1 << book->ValueBits) - 1)) << (j * book->ValueBits);
    return value;
}

// --- Scale factors -----------------------------------------------------------------------------

typedef enum
{
    SF_DELTA,         // differences from unit to unit, on top of one of 8 fixed curves
    SF_PLAIN,         // plain numbers
    SF_DISTANCE,      // distances to other scale factors (the frame before's, or the left channel's)
    SF_DELTA_DISTANCE // the differences between these distances
} SfKind;

typedef struct
{
    int bits; // all of them, the 2 of the mode included
    SfKind kind;
    int mode, length, weight, base;
    int previous; // against the frame before, not the left channel
} SfCoding;

enum { MAX_SF_CODINGS = 64 };

typedef struct
{
    int sf[31];
    int units;
} SfState;

// The numbers a coding writes, less their base. 0 if they do not fit.
static int sf_values(SfCoding *c, const int *sf, const int *baseline, int count, int *v)
{
    int low = 99, high = -99;
    for (int i = 0; i < count; i++)
    {
        v[i] = c->kind == SF_DELTA            ? sf[i] + ScaleFactorWeights[c->weight][i]
               : c->kind == SF_DELTA_DISTANCE ? sf[i] - baseline[i]
                                              : sf[i];
        low = v[i] < low ? v[i] : low;
        high = v[i] > high ? v[i] : high;
    }
    const int least = c->kind == SF_DELTA_DISTANCE ? -16 : 0;
    if (low < least)
        return 0;
    c->base = low > least + 31 ? least + 31 : low;
    if (c->kind == SF_PLAIN && c->length == 5)
        c->base = 0;
    for (int i = 0; i < count; i++)
        v[i] -= c->base;
    return high - c->base < 1 << c->length;
}

static int sf_delta_bits(const int *v, int count, int length)
{
    const HuffmanCodebook *book = &HuffmanScaleFactorsUnsigned[length];
    int bits = length;
    for (int i = 1; i < count; i++)
        bits += huffman_bits(book, v[i] - v[i - 1]);
    return bits;
}

static void sf_add(SfCoding *list, int *count, SfCoding c)
{
    if (c.bits >= TOO_MANY)
        return;
    int i = (*count)++;
    for (; i > 0 && c.bits < list[i - 1].bits; i--)
        list[i] = list[i - 1];
    list[i] = c;
}

// Every way to code a channel's scale factors, the shortest first.
static int sf_codings(const int *sf, int units, int channel, const SfState *previous, const int *left, SfCoding *list)
{
    int n = 0, v[31];
    for (int weight = 0; weight < 8; weight++)
        for (int length = 3; length <= 6; length++)
        {
            SfCoding c = {.kind = SF_DELTA, .mode = 0, .length = length, .weight = weight};
            if (!sf_values(&c, sf, NULL, units, v))
                continue;
            c.bits = 2 + 3 + 5 + 2 + sf_delta_bits(v, units, length);
            sf_add(list, &n, c);
        }
    for (int length = 2; length <= 5 && channel == 0; length++)
    {
        SfCoding c = {.kind = SF_PLAIN, .mode = 1, .length = length};
        if (!sf_values(&c, sf, NULL, units, v))
            continue;
        c.bits = 2 + 2 + (length < 5 ? 5 : 0) + units * length;
        sf_add(list, &n, c);
    }
    for (int from_left = 0; from_left < 2; from_left++)
    {
        if (from_left ? channel == 0 : previous == NULL)
            continue;
        const int *baseline = from_left ? left : previous->sf;
        const int count = !from_left && previous->units < units ? previous->units : units;
        for (int length = 2; length <= 5; length++)
        {
            SfCoding c = {.kind = SF_DISTANCE, .length = length, .previous = !from_left};
            c.mode = channel == 0 ? 2 : from_left ? 1 : 3;
            c.bits = 2 + 2 + 5 * (units - count);
            for (int i = 0; i < count; i++)
            {
                const int distance = sf[i] - baseline[i], limit = 1 << (length - 1);
                c.bits += distance >= -limit && distance < limit
                              ? huffman_bits(&HuffmanScaleFactorsSigned[length], distance)
                              : TOO_MANY;
            }
            sf_add(list, &n, c);
        }
        if (channel == 1 && !from_left)
            continue; // has no such mode
        for (int length = 1; length <= 4; length++)
        {
            SfCoding c = {.kind = SF_DELTA_DISTANCE, .length = length, .previous = !from_left};
            c.mode = channel == 0 ? 3 : 2;
            if (!sf_values(&c, sf, baseline, count, v))
                continue;
            c.bits = 2 + 5 + 2 + sf_delta_bits(v, count, length) + 5 * (units - count);
            sf_add(list, &n, c);
        }
    }
    return n;
}

static void sf_write(Writer *w, SfCoding c, const int *sf, const int *baseline, int count, int units)
{
    int v[31];
    put(w, (uint32_t)c.mode, 2);
    if (c.kind == SF_DISTANCE)
    {
        put(w, (uint32_t)c.length - 2, 2);
        for (int i = 0; i < count; i++)
            put_huffman(w, &HuffmanScaleFactorsSigned[c.length], sf[i] - baseline[i]);
    }
    else
    {
        sf_values(&c, sf, baseline, count, v);
        if (c.kind == SF_PLAIN)
        {
            put(w, (uint32_t)c.length - 2, 2);
            if (c.length < 5)
                put(w, (uint32_t)c.base, 5);
            for (int i = 0; i < count; i++)
                put(w, (uint32_t)v[i], c.length);
            return;
        }
        if (c.kind == SF_DELTA)
        {
            put(w, (uint32_t)c.weight, 3);
            put(w, (uint32_t)c.base, 5);
            put(w, (uint32_t)c.length - 3, 2);
        }
        else
        {
            put(w, (uint32_t)(c.base + 16), 5);
            put(w, (uint32_t)c.length - 1, 2);
        }
        put(w, (uint32_t)v[0], c.length);
        for (int i = 1; i < count; i++)
            put_huffman(w, &HuffmanScaleFactorsUnsigned[c.length], v[i] - v[i - 1]);
    }
    for (int i = count; i < units; i++)
        put(w, (uint32_t)sf[i], 5);
}

// --- Gradients ---------------------------------------------------------------------------------

typedef struct
{
    int mode_from, mode_to; // the modes it serves: 0, or 1 to 3
    int start_unit, end_unit, start_value, end_value;
    unsigned char value[31];
} Gradient;

static Gradient *g_gradients;
static int g_gradient_count;

static void add_gradient(int mode, int start_unit, int end_unit, int start_value, int end_value)
{
    static Block block;
    block.QuantizationUnitCount = MAX_UNITS;
    block.GradientStartUnit = start_unit;
    block.GradientEndUnit = end_unit;
    block.GradientStartValue = start_value;
    block.GradientEndValue = end_value;
    CreateGradient(&block);
    const Gradient made = {mode, mode != 0 ? 3 : 0, start_unit, end_unit, start_value, end_value, {0}};
    Gradient *g = &g_gradients[g_gradient_count++];
    *g = made;
    for (int i = 0; i < 31; i++)
        g->value[i] = (unsigned char)block.Gradient[i];
}

static void init_gradients(void)
{
    // Mode 0 (noise that does not follow the signal) serves pure tones and near silence. An end
    // unit past 31 is legal, but LibAtrac9 would write past its array.
    static const int spans[5][2] = {{0, 31}, {8, 31}, {16, 31}, {0, 16}, {8, 24}};
    g_gradients = allocate(6 * 32 * 32, sizeof(Gradient));
    for (int unit = 0; unit < 32; unit++)
        for (int value = 0; value < 32; value++)
            add_gradient(1, unit, 31, value, 31);
    for (int s = 0; s < 5; s++)
        for (int from = 0; from < 32; from++)
            for (int to = 0; to < 32; to++)
                if (abs(from - to) <= 14 && (s == 0 || from != to))
                    add_gradient(0, spans[s][0], spans[s][1], from, to);
}

// --- A frame -----------------------------------------------------------------------------------

typedef struct
{
    float cost; // the sum over the coefficients of noise / masking threshold
    int bits;
    int gradient, mode, boundary;
} Choice;

typedef struct
{
    float x[2][N];
    double mask[2][MAX_UNITS], energy[2][MAX_UNITS];
    int units;
    int sf[2][31];
    int precision_mask[2][MAX_UNITS];
    int codebook[2][MAX_UNITS];
    SfCoding codings[2][MAX_SF_CODINGS];
    int coding_count[2];
    Choice best[MAX_BYTES + 1]; // for each size in bytes
} Work;

static int quantize(double normalized, int precision)
{
    const int limit = (1 << precision) - 1;
    const int q = (int)floor(normalized * QuantizerInverseStepSize[precision] + 0.5);
    return q > limit ? limit : q < -limit ? -limit : q;
}

// As LibAtrac9's CalculateSpectrumCodebookIndex(), which it keeps to itself.
static void choose_codebooks(const int *scale_factors, int units, int *codebook)
{
    int sf[32], average = 0;
    memset(codebook, 0, MAX_UNITS * sizeof(int));
    if (units <= 1)
        return;
    memcpy(sf, scale_factors, (size_t)units * sizeof(int));
    sf[units] = sf[units - 1];
    if (units > 12)
    {
        for (int i = 0; i < 12; i++)
            average += sf[i];
        average = (average + 6) / 12;
    }
    for (int i = 8; i < units; i++)
    {
        const int least = sf[i - 1] < sf[i + 1] ? sf[i - 1] : sf[i + 1];
        codebook[i] = sf[i] - least >= 3 || 2 * sf[i] - sf[i - 1] - sf[i + 1] >= 3 ||
                      (i >= 12 && sf[i] - least >= 2 && sf[i] >= average - (QuantUnitToCoeffCount[i] == 16));
    }
}

static const HuffmanCodebook *spectrum_book(int unit, int precision, int codebook)
{
    return &HuffmanSpectrum[codebook][precision + 1][QuantUnitToCodebookIndex[unit]];
}

// The value of a codebook nearest to some coefficients that has a code: the first units have none
// for what a tight scale factor never gives (all of them near zero), which silence would need.
static void nearest_code(const HuffmanCodebook *book, const double *wanted, double step, int *q)
{
    const int half = 1 << (book->ValueBits - 1), mask = 2 * half - 1;
    double least = INFINITY;
    int best = 0;
    for (int value = 0; value < book->Length; value++)
    {
        double error = 0;
        for (int j = 0; j < book->ValueCount; j++)
        {
            const int part = ((value >> (j * book->ValueBits) & mask) ^ half) - half;
            error += (wanted[j] - part * step) * (wanted[j] - part * step);
        }
        if (book->Bits[value] != 0 && error < least)
        {
            least = error;
            best = value;
        }
    }
    for (int j = 0; j < book->ValueCount; j++)
        q[j] = ((best >> (j * book->ValueBits) & mask) ^ half) - half;
}

// Quantizes a unit (its coarse part). Returns the bits it takes, a fine part included.
static int quantize_unit(const float *x, double scale, int unit, int precision, int codebook, int *q)
{
    const int count = QuantUnitToCoeffCount[unit];
    const int coarse = precision > 15 ? 15 : precision;
    double wanted[16];
    for (int k = 0; k < count; k++)
    {
        wanted[k] = x[k] / scale;
        q[k] = quantize(wanted[k], coarse);
    }
    if (precision > 15)
        return count * (16 + precision - 15 + 1);
    if (precision + 1 > MaxHuffPrecision[0])
        return count * (precision + 1);
    const HuffmanCodebook *book = spectrum_book(unit, precision, codebook);
    int bits = 0;
    for (int i = 0; i < count; i += book->ValueCount)
    {
        if (huffman_bits(book, pack(q + i, book)) == TOO_MANY)
            nearest_code(book, wanted + i, QuantizerStepSize[precision], q + i);
        bits += huffman_bits(book, pack(q + i, book));
    }
    return bits;
}

// The precision LibAtrac9's CalculatePrecisions() gives (above 15: 15 and a fine part).
static int precision_of(int mode, int sf, int precision_mask, int gradient)
{
    int p = sf - gradient + (mode != 0 ? precision_mask : 0);
    if (p > 0)
        p = mode == 1 ? p / 2 : mode == 2 ? 3 * p / 8 : mode == 3 ? p / 4 : p;
    return p < 1 ? 1 : p;
}

static void choose_scale_factors(Work *f, const SfState *previous)
{
    for (int c = 0; c < 2; c++)
    {
        int *sf = f->sf[c];
        for (int u = 0; u < f->units; u++)
        {
            float peak = 0;
            for (int k = QuantUnitToCoeffIndex[u]; k < QuantUnitToCoeffIndex[u + 1]; k++)
                peak = fmaxf(peak, fabsf(f->x[c][k]));
            sf[u] = 0;
            while (sf[u] < 31 && peak > SpectrumScale[sf[u]])
                sf[u]++;
            if (u >= 12 && f->energy[c][u] < 0.1 * f->mask[c][u]) // below 12 zeros have no code
                sf[u] = sf[u] + 2 > 31 ? 31 : sf[u] + 2;
        }
        choose_codebooks(sf, f->units, f->codebook[c]);
        memset(f->precision_mask[c], 0, sizeof(f->precision_mask[c]));
        for (int u = 1; u < f->units; u++)
        {
            const int delta = sf[u] - sf[u - 1];
            const int more = abs(delta) - 1 > 5 ? 5 : abs(delta) - 1;
            if (more > 0)
                f->precision_mask[c][delta > 0 ? u : u - 1] += more;
        }
        f->coding_count[c] =
            sf_codings(sf, f->units, c, previous != NULL ? &previous[c] : NULL, f->sf[0], f->codings[c]);
    }
}

// Tries the gradients: fills best[bytes] for the sizes up to max_bytes.
static void search(Work *f, int first, int max_bytes)
{
    // The bits and the noise of each unit, both channels together, for a gradient value there; and
    // the same with the one more bit of the units before the boundary.
    static int bits[4][2][32][MAX_UNITS];
    static float cost[4][2][32][MAX_UNITS];
    static int unit_b[2][MAX_UNITS][MAX_PRECISION + 1];
    static float unit_c[2][MAX_UNITS][MAX_PRECISION + 1];

    for (int c = 0; c < 2; c++)
        for (int u = 0; u < f->units; u++)
        {
            const float *x = f->x[c] + QuantUnitToCoeffIndex[u];
            const int count = QuantUnitToCoeffCount[u];
            const double scale = SpectrumScale[f->sf[c][u]];
            for (int p = 1; p <= MAX_PRECISION; p++)
            {
                int q[16];
                double noise = 0;
                unit_b[c][u][p] = quantize_unit(x, scale, u, p, f->codebook[c][u], q);
                if (p + 1 <= MaxHuffPrecision[0])
                    for (int k = 0; k < count; k++)
                    {
                        const double error = x[k] / scale - q[k] * QuantizerStepSize[p];
                        noise += error * error;
                    }
                else
                {
                    const double step = p <= 15 ? QuantizerStepSize[p] : QuantizerFineStepSize[p - 15];
                    noise = count * step * step / 12;
                }
                unit_c[c][u][p] = (float)(noise * scale * scale / f->mask[c][u]);
            }
        }
    for (int mode = 0; mode < 4; mode++)
        for (int more = 0; more < 2; more++)
            for (int g = 0; g < 32; g++)
                for (int u = 0; u < f->units; u++)
                {
                    int b = 0;
                    float n = 0;
                    for (int c = 0; c < 2; c++)
                    {
                        const int p = precision_of(mode, f->sf[c][u], f->precision_mask[c][u], g) + more;
                        b += p > MAX_PRECISION ? TOO_MANY : unit_b[c][u][p];
                        n += p > MAX_PRECISION ? 0 : unit_c[c][u][p];
                    }
                    bits[mode][more][g][u] = b;
                    cost[mode][more][g][u] = n;
                }

    for (int i = 0; i <= max_bytes; i++)
        f->best[i].cost = INFINITY;
    const int boundaries = f->units < 15 ? f->units : 15;
    for (int i = 0; i < g_gradient_count; i++)
    {
        const Gradient *g = &g_gradients[i];
        for (int mode = g->mode_from; mode <= g->mode_to; mode++)
        {
            int total = 2 + (first ? 4 + 4 + 1 : 0) + 2 + (mode != 0 ? 10 : 22) + 4 + 2 + 1 +
                        f->codings[0][0].bits + f->codings[1][0].bits;
            float sum = 0;
            for (int u = 0; u < f->units; u++)
            {
                total += bits[mode][0][g->value[u]][u];
                sum += cost[mode][0][g->value[u]][u];
            }
            for (int boundary = 0;; boundary++)
            {
                const int bytes = (total + 7) >> 3;
                if (bytes <= max_bytes && sum < f->best[bytes].cost)
                {
                    const Choice choice = {sum, total, i, mode, boundary};
                    f->best[bytes] = choice;
                }
                if (boundary == boundaries)
                    break;
                const int value = g->value[boundary];
                total += bits[mode][1][value][boundary] - bits[mode][0][value][boundary];
                sum += cost[mode][1][value][boundary] - cost[mode][0][value][boundary];
            }
        }
    }
}

static void write_spectrum(Writer *w, const Work *f, const Choice *choice, int c)
{
    int precision[MAX_UNITS], q[N];
    for (int u = 0; u < f->units; u++)
    {
        const int start = QuantUnitToCoeffIndex[u], end = QuantUnitToCoeffIndex[u + 1];
        precision[u] = precision_of(choice->mode, f->sf[c][u], f->precision_mask[c][u],
                                    g_gradients[choice->gradient].value[u]) + (u < choice->boundary);
        const int coarse = precision[u] > 15 ? 15 : precision[u];
        quantize_unit(f->x[c] + start, SpectrumScale[f->sf[c][u]], u, precision[u], f->codebook[c][u], q + start);
        if (coarse + 1 > MaxHuffPrecision[0])
        {
            for (int k = start; k < end; k++)
                put(w, (uint32_t)q[k], coarse + 1);
            continue;
        }
        const HuffmanCodebook *book = spectrum_book(u, coarse, f->codebook[c][u]);
        for (int k = start; k < end; k += book->ValueCount)
            put_huffman(w, book, pack(q + k, book));
    }
    for (int u = 0; u < f->units; u++)
    {
        const int fine = precision[u] - 15;
        if (fine <= 0)
            continue;
        const int limit = (1 << fine) - 1;
        for (int k = QuantUnitToCoeffIndex[u]; k < QuantUnitToCoeffIndex[u + 1]; k++)
        {
            const double rest = f->x[c][k] / SpectrumScale[f->sf[c][u]] - q[k] * QuantizerStepSize[15];
            const int value = (int)floor(rest / QuantizerFineStepSize[fine] + 0.5);
            put(w, (uint32_t)(value > limit ? limit : value < -limit ? -limit : value), fine + 1);
        }
    }
}

static void write_frame(Writer *w, const Work *f, const Choice *choice, int first, int band,
                        const SfCoding *const coding[2], const SfState *previous)
{
    const Gradient *g = &g_gradients[choice->gradient];
    put(w, !first, 1); // 0 in a superframe's first frame
    put(w, !first, 1); // the others keep its band parameters
    if (first)
    {
        put(w, (uint32_t)(band - MinBandCount[0]), 4);
        put(w, (uint32_t)(band - MinBandCount[0]), 4); // stereo to the last band
        put(w, 0, 1);                                  // no band extension
    }
    put(w, (uint32_t)choice->mode, 2);
    put(w, (uint32_t)g->start_unit, choice->mode != 0 ? 5 : 6);
    if (choice->mode == 0)
        put(w, (uint32_t)g->end_unit - 1, 6);
    put(w, (uint32_t)g->start_value, 5);
    if (choice->mode == 0)
        put(w, (uint32_t)g->end_value, 5);
    put(w, (uint32_t)choice->boundary, 4);
    put(w, 0, 2); // the left channel is the primary one; no signs of intensity stereo
    put(w, 0, 1); // no extension data
    for (int c = 0; c < 2; c++)
    {
        const int from_previous = coding[c]->previous;
        const int count = from_previous && previous[c].units < f->units ? previous[c].units : f->units;
        sf_write(w, *coding[c], f->sf[c], from_previous ? previous[c].sf : f->sf[0], count, f->units);
        write_spectrum(w, f, choice, c);
    }
}

// The superframe's last frame ends where the superframe does, as in the old snd0.at9: a longer way
// to write the same scale factors takes what is left. Gives the bits it adds.
static int fill(const Work *f, int spare, const SfCoding *coding[2])
{
    const int least = f->codings[0][0].bits + f->codings[1][0].bits;
    int most = 0;
    for (int a = 0; a < f->coding_count[0]; a++)
        for (int b = 0; b < f->coding_count[1]; b++)
        {
            const int extra = f->codings[0][a].bits + f->codings[1][b].bits - least;
            if (extra <= spare && extra > most)
            {
                most = extra;
                coding[0] = &f->codings[0][a];
                coding[1] = &f->codings[1][b];
            }
        }
    return most;
}

// --- The split of a superframe -----------------------------------------------------------------

// Gives each frame its size: the least noise in all that fits superframe_bytes. Returns that
// noise, infinity if nothing fits.
static float split(const Work *frames, int max_bytes, int superframe_bytes, int *size)
{
    static float reach[FRAMES + 1][FRAMES * MAX_BYTES];
    static short taken[FRAMES + 1][FRAMES * MAX_BYTES];
    for (int i = 0; i <= FRAMES; i++)
        for (int b = 0; b <= superframe_bytes; b++)
            reach[i][b] = INFINITY;
    reach[0][0] = 0;
    for (int i = 0; i < FRAMES; i++)
    {
        float least = INFINITY;
        for (int bytes = 0; bytes <= max_bytes; bytes++)
        {
            const float cost = frames[i].best[bytes].cost;
            if (!(cost < least))
                continue; // a shorter one is as good
            least = cost;
            for (int used = 0; used + bytes <= superframe_bytes; used++)
                if (reach[i][used] + cost < reach[i + 1][used + bytes])
                {
                    reach[i + 1][used + bytes] = reach[i][used] + cost;
                    taken[i + 1][used + bytes] = (short)bytes;
                }
        }
    }
    int at = superframe_bytes;
    for (int b = 0; b < superframe_bytes; b++)
        if (reach[FRAMES][b] < reach[FRAMES][at])
            at = b;
    const float noise = reach[FRAMES][at];
    for (int i = FRAMES; i > 0 && isfinite(noise); i--)
    {
        size[i - 1] = taken[i][at];
        at -= size[i - 1];
    }
    return noise;
}

typedef struct
{
    Work frames[FRAMES];
    SfState previous[FRAMES + 1][2]; // [i]: the scale factors of the frame before i
    int size[FRAMES];
    int band; // the first band that is not coded
} Superframe;

// Plans a superframe whose spectra and thresholds are known, coded up to "band". Returns its
// noise, what is above the band included.
static float plan(Superframe *s, int band, int max_bytes, int superframe_bytes)
{
    float lost = 0;
    s->band = band;
    for (int i = 0; i < FRAMES; i++)
    {
        Work *f = &s->frames[i];
        f->units = BandToQuantUnitCount[band];
        for (int c = 0; c < 2; c++)
            for (int u = f->units; u < MAX_UNITS; u++)
                lost += (float)(f->energy[c][u] * QuantUnitToCoeffCount[u] / f->mask[c][u]);
        choose_scale_factors(f, i != 0 ? s->previous[i] : NULL);
        for (int c = 0; c < 2; c++)
        {
            memset(s->previous[i + 1][c].sf, 0, sizeof(s->previous[i + 1][c].sf));
            memcpy(s->previous[i + 1][c].sf, f->sf[c], (size_t)f->units * sizeof(int));
            s->previous[i + 1][c].units = f->units;
        }
        search(f, i == 0, max_bytes);
    }
    return lost + split(s->frames, max_bytes, superframe_bytes, s->size);
}

// --- The file ----------------------------------------------------------------------------------

typedef struct
{
    unsigned char bytes[256];
    int size;
} Header;

static void add(Header *h, long long value, int bytes)
{
    for (int i = 0; i < bytes; i++)
        h->bytes[h->size++] = (unsigned char)(value >> (8 * i));
}

static void add_bytes(Header *h, const void *bytes, int count)
{
    memcpy(h->bytes + h->size, bytes, (size_t)count);
    h->size += count;
}

static Header make_header(const unsigned char *config, int superframe_bytes, long long length,
                          long long loop_start, long long loop_end, long long data_size)
{
    // KSDATAFORMAT_SUBTYPE_ATRAC9: 47E142D2-36BA-4D8D-88FC-61654F8C836C, as stored.
    static const unsigned char guid[16] = {0xd2, 0x42, 0xe1, 0x47, 0xba, 0x36, 0x8d, 0x4d,
                                           0x88, 0xfc, 0x61, 0x65, 0x4f, 0x8c, 0x83, 0x6c};
    enum { SIZE = 168 };
    Header h = {.size = 0};
    add_bytes(&h, "RIFF", 4);
    add(&h, SIZE - 8 + data_size, 4);
    add_bytes(&h, "WAVEfmt ", 8);
    add(&h, 52, 4);
    add(&h, 0xfffe, 2);
    add(&h, 2, 2);
    add(&h, RATE, 4);
    add(&h, (long long)superframe_bytes * RATE / (N * FRAMES), 4);
    add(&h, superframe_bytes, 2);
    add(&h, 0, 2);
    add(&h, 34, 2);
    add(&h, N * FRAMES, 2);
    add(&h, 3, 4); // front left and right
    add_bytes(&h, guid, 16);
    add(&h, 1, 4);
    add_bytes(&h, config, 4);
    add(&h, 0, 4);
    add_bytes(&h, "fact", 4);
    add(&h, 12, 4);
    add(&h, length, 4);
    add(&h, DELAY, 4);
    add(&h, DELAY, 4);
    add_bytes(&h, "smpl", 4);
    add(&h, 60, 4);
    const long long sampler[9] = {0, 0, 1000000000 / RATE, 60, 0, 0, 0, 1, 24};
    for (int i = 0; i < 9; i++)
        add(&h, sampler[i], 4);
    // The loop: its first and its last sample, the encoder's delay counted.
    const long long loop[6] = {0, 0, loop_start + DELAY, loop_end - 1 + DELAY, 0, 0};
    for (int i = 0; i < 6; i++)
        add(&h, loop[i], 4);
    add_bytes(&h, "data", 4);
    add(&h, data_size, 4);
    if (h.size != SIZE)
        die("the header has another size than planned (this is a bug)", NULL);
    return h;
}

// Outside the sound: silence, or (when the whole of it loops) its other end, so that the frames
// at the seam see the music go on.
static double sample_at(const Sound *sound, int wrap, long long at, int channel)
{
    if (at < 0 || at >= sound->length)
    {
        if (!wrap)
            return 0;
        at = (at % sound->length + sound->length) % sound->length;
    }
    return sound->samples[at * 2 + channel];
}

static void usage(void)
{
    fputs("usage: at9enc [--loop START END] [--bitrate KBPS] [--quiet] in.wav out.at9\n"
          "  in.wav      48000 Hz stereo: 16, 24 or 32-bit PCM or 32-bit float\n"
          "  --loop      the samples that repeat, END not included (default: the whole file)\n"
          "  --bitrate   96 to 255, a multiple of 3 (default: 192, that of the first snd0.at9)\n",
          stderr);
    exit(2);
}

int main(int argc, char **argv)
{
    const char *paths[2];
    int path_count = 0, quiet = 0, kbps = 192;
    long long loop_start = 0, loop_end = -1;
    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--loop") == 0 && i + 2 < argc)
        {
            char *rest[2];
            loop_start = strtoll(argv[i + 1], &rest[0], 10);
            loop_end = strtoll(argv[i + 2], &rest[1], 10);
            if (*rest[0] != 0 || *rest[1] != 0 || loop_end < 0)
                usage();
            i += 2;
        }
        else if (strcmp(argv[i], "--bitrate") == 0 && i + 1 < argc)
            kbps = atoi(argv[++i]);
        else if (strcmp(argv[i], "--quiet") == 0)
            quiet = 1;
        else if (argv[i][0] != '-' && path_count < 2)
            paths[path_count++] = argv[i];
        else
            usage();
    }
    if (path_count != 2 || kbps < 96 || kbps > 255 || kbps % 3 != 0)
        usage();

    const Sound sound = read_wav(paths[0]);
    if (sound.length == 0)
        die("holds no sound", paths[0]);
    if (loop_end < 0)
        loop_end = sound.length;
    if (loop_start < 0 || loop_start >= loop_end || loop_end > sound.length)
        die("the loop does not lie in the sound", NULL);
    const int wrap = loop_start == 0 && loop_end == sound.length;

    const int frame_bytes = kbps * 1000 / 8 * N / RATE;
    const int superframe_bytes = frame_bytes * FRAMES;
    const int max_bytes = frame_bytes * 3 / 2; // no frame of the first snd0.at9 is longer
    const long long superframes = (sound.length + DELAY + N * FRAMES - 1) / (N * FRAMES);
    const long long data_size = superframes * superframe_bytes;
    if (data_size > 0x7fffff00LL)
        die("too long", paths[0]);
    // 0xFE; 48 kHz (7), one stereo block (2), 0; the frame's bytes less one (11 bits), 4 frames (2).
    unsigned char config[4] = {0xfe, 7 << 4 | 2 << 1, (unsigned char)((frame_bytes - 1) >> 3),
                               (unsigned char)(((frame_bytes - 1) & 7) << 5 | 2 << 3)};
    void *decoder = Atrac9GetHandle(); // its start also fills the tables the encoder uses
    if (decoder == NULL || Atrac9InitDecoder(decoder, config) != 0)
        die("LibAtrac9 does not take the configuration", NULL);
    init_transform();
    init_masking();
    init_gradients();

    unsigned char *data = allocate((size_t)data_size + 16, 1);
    Superframe *best = allocate(1, sizeof(Superframe)), *other = allocate(1, sizeof(Superframe));
    double before[2][MAX_UNITS];
    long long full = 0, clipped = 0;
    double signal = 0, noise = 0;

    for (long long s = 0; s < superframes; s++)
    {
        int needed = 0;
        for (int i = 0; i < FRAMES; i++)
            for (int c = 0; c < 2; c++)
            {
                Work *f = &best->frames[i];
                double block[2 * N], own[MAX_UNITS];
                const long long from = (s * FRAMES + i) * N - DELAY;
                for (int n = 0; n < 2 * N; n++)
                    block[n] = sample_at(&sound, wrap, from + n, c);
                forward_mdct(block, f->x[c]);
                masking(f->x[c], s + i > 0 ? before[c] : NULL, own, f->mask[c], f->energy[c]);
                memcpy(before[c], own, sizeof(own));
                for (int u = needed; u < MAX_UNITS; u++)
                    if (f->energy[c][u] > g_quiet[u] && f->energy[c][u] > 0.1 * f->mask[c][u])
                        needed = u + 1;
            }
        int band = 8; // 6 kHz at least
        while (BandToQuantUnitCount[band] < needed)
            band++;

        // Every unit coded costs bits, however coarse: a noisy sound may be better off with fewer.
        *other = *best;
        float least = plan(best, band, max_bytes, superframe_bytes);
        while (--band >= 8)
        {
            const float cost = plan(other, band, max_bytes, superframe_bytes);
            if (isfinite(least) && !(cost < least))
                break;
            least = cost;
            Superframe *swap = best;
            best = other;
            other = swap;
        }
        if (!isfinite(least))
            die("a frame does not fit (this is a bug)", NULL);

        unsigned char *out = data + s * superframe_bytes;
        Writer w = {out, 0};
        for (int i = 0; i < FRAMES; i++)
        {
            const Work *f = &best->frames[i];
            const Choice *choice = &f->best[best->size[i]];
            const SfCoding *coding[2] = {&f->codings[0][0], &f->codings[1][0]};
            int end = w.position + choice->bits;
            if (i == FRAMES - 1)
                end += fill(f, superframe_bytes * 8 - end, coding);
            write_frame(&w, f, choice, i == 0, best->band, coding, best->previous[i]);
            if (w.position != end)
                die("a frame has another size than planned (this is a bug)", NULL);
            w.position = (w.position + 7) & ~7;
        }
        full += w.position == superframe_bytes * 8;

        // The proof: LibAtrac9 decodes it, and what it gives is the sound.
        int offset = 0;
        for (int i = 0; i < FRAMES; i++)
        {
            short pcm[N * 2];
            int used = 0;
            if (Atrac9Decode(decoder, out + offset, pcm, &used) != 0)
                die("LibAtrac9 does not decode a frame written (this is a bug)", NULL);
            offset += used;
            for (int n = 0; n < N * 2; n++)
            {
                const long long time = (s * FRAMES + i) * N + n / 2 - DELAY;
                if (time < 0 || time >= sound.length)
                    continue;
                const double wanted = sound.samples[time * 2 + (n & 1)];
                signal += wanted * wanted;
                noise += (pcm[n] - wanted) * (pcm[n] - wanted);
                clipped += (pcm[n] == 32767 || pcm[n] == -32768) && fabs(wanted) < 32000;
            }
        }
        if (offset * 8 != w.position)
            die("LibAtrac9 reads another size than was written (this is a bug)", NULL);
    }

    const Header header = make_header(config, superframe_bytes, sound.length, loop_start, loop_end, data_size);
    FILE *file = fopen(paths[1], "wb");
    if (file == NULL || fwrite(header.bytes, 1, (size_t)header.size, file) != (size_t)header.size ||
        fwrite(data, 1, (size_t)data_size, file) != (size_t)data_size || fclose(file) != 0)
        die("cannot write", paths[1]);
    if (!quiet)
        printf("%s: %.2f s at %d kbit/s, loop %lld to %lld, %lld of %lld superframes full, SNR %.1f dB, "
               "%lld samples clipped by the coding\n",
               paths[1], (double)sound.length / RATE, kbps, loop_start, loop_end, full, superframes,
               noise > 0 && signal > 0 ? 10 * log10(signal / noise) : 0.0, clipped);
    return 0;
}
