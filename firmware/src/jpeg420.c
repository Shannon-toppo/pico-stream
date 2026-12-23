// SPDX-License-Identifier: Apache-2.0
//
// Baseline 4:2:0 and 4:4:4 JPEG decoder, see jpeg420.h.
//
// The IDCT arithmetic and the colour conversion constants follow
// bitbank2/JPEGDEC (src/jpeg.inl), https://github.com/bitbank2/JPEGDEC,
// Copyright 2020 BitBank Software, Inc., Apache License 2.0
// (LICENSES/JPEGDEC-Apache-2.0.txt). This file and jpeg420_m0.S are therefore
// under the same license; the rest of pico-stream is MIT.
#include "jpeg420.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

// The four inner loops exist twice: portable C below, and hand-written Thumb
// code for the Cortex-M0+ (jpeg420_m0.S) that gives bit-identical results.
#if defined(__ARM_ARCH_6M__) && !defined(JPEG420_FORCE_C)
#define USE_ASM 1
#else
#define USE_ASM 0
#endif

#define FAST_BITS 9

// Indexed by Y (0..255) plus a chroma offset (-227..227), so they also clamp.
#define CLIP_LO 256
#define CLIP_HI 512
static uint16_t clip_r[CLIP_LO + CLIP_HI], clip_g[CLIP_LO + CLIP_HI], clip_b[CLIP_LO + CLIP_HI];  // RGB565
// RGB888, all channels, rounded to 6 bits. Both parts of the index are in quarters
// here (Y keeps FINE of its fraction bits): with whole numbers, the two roundings
// before the one to 6 bits often add up to the wrong level.
#define FINE 2  // also hard-coded in jpeg420_m0.S
static uint8_t clip_8[(CLIP_LO + CLIP_HI) << FINE];

// Chroma value -> start of the Y index in the tables above. Green depends on
// both: the Cb part is a pointer, the Cr part an offset in bytes.
typedef struct {
    const uint8_t *g, *b;
} cb_entry_t;
typedef struct {
    const uint8_t *r;
    int32_t g;
} cr_entry_t;
static cb_entry_t cb_table[2][256];  // [format]
static cr_entry_t cr_table[2][256];

static const uint8_t zigzag[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

// AAN scale factors, 1.0 = 1 << 14: scale[row] * scale[column] of the fast IDCT.
static const uint16_t aan_scale[64] = {
    16384, 22725, 21407, 19266, 16384, 12873, 8867,  4520,  22725, 31521, 29692, 26722, 22725,
    17855, 12299, 6270,  21407, 29692, 27969, 25172, 21407, 16819, 11585, 5906,  19266, 26722,
    25172, 22654, 19266, 15137, 10426, 5315,  16384, 22725, 21407, 19266, 16384, 12873, 8867,
    4520,  12873, 17855, 16819, 15137, 12873, 10114, 6967,  3552,  8867,  12299, 11585, 10426,
    8867,  6967,  4799,  2446,  4520,  6270,  5906,  5315,  4520,  3552,  2446,  1247,
};

// Fraction bits of the IDCT (also hard-coded in jpeg420_m0.S). With fewer, the
// scaled quantiser steps of high frequencies get too coarse; with more, the
// products could overflow.
#define FRACTION 8
// Makes the IDCT output unsigned and rounds it.
#define DC_BIAS ((128 << FRACTION) + (1 << (FRACTION - 1)))

// Dither for RGB888: what is added to Y, in whole steps of 255, before the colour
// tables round to the panel's levels, which are 4 steps apart:
//     even rows  -1.5  +1.5
//     odd rows   +0.5  -0.5
// A level that lies between two of the panel's then becomes a fine mix of both.
// Along a row only the sign changes, so the IDCT can add it before its last
// butterflies. XOR with DITHER_FLIP leads from one row's value to the next one's.
#define DITHER_FLIP (-2 * (1 << FRACTION))
static inline int32_t first_dither(int32_t flip) { return flip - (flip >> 2); }  // -1.5, or 0 without

void jpeg420_init(void) {
    for (int i = 0; i < CLIP_LO + CLIP_HI; i++) {
        int v = i - CLIP_LO;
        v = v < 0 ? 0 : v > 255 ? 255 : v;
        clip_r[i] = (uint16_t)((v & 0xF8) << 8);
        clip_g[i] = (uint16_t)((v & 0xFC) << 3);
        clip_b[i] = (uint16_t)(v >> 3);
    }
    for (int i = 0; i < (CLIP_LO + CLIP_HI) << FINE; i++) {
        // The middle of the values with this index, in eighths. DC_BIAS has added a
        // half (4 eighths), which is meant for whole numbers.
        int v = 2 * (i - (CLIP_LO << FINE)) + 1 - 4;
        v = v < 0 ? 0 : v > 8 * 255 ? 8 * 255 : v;
        // The panel cuts off the lower 2 bits, and its 0..63 span the same range as
        // 0..255: round to the nearest of its levels here, where it costs nothing.
        clip_8[i] = (uint8_t)((v * 63 + 4 * 255) / (8 * 255) << 2);
    }
    for (int i = 0; i < 256; i++) {
        const int d = i - 128;
        const int cb_b = CLIP_LO + ((7258 * d + 2048) >> 12), cb_g = CLIP_LO + ((-1409 * d + 2048) >> 12);
        const int cr_r = CLIP_LO + ((5742 * d + 2048) >> 12), cr_g = (-2925 * d + 2048) >> 12;
        cb_table[JPEG420_RGB565][i] = (cb_entry_t){(const uint8_t *)(clip_g + cb_g), (const uint8_t *)(clip_b + cb_b)};
        cr_table[JPEG420_RGB565][i] = (cr_entry_t){(const uint8_t *)(clip_r + cr_r), cr_g * 2};

        const uint8_t *const fine = clip_8 + (CLIP_LO << FINE);
        const int shift = 12 - FINE, half = 1 << (shift - 1);
        cb_table[JPEG420_RGB888][i] =
            (cb_entry_t){fine + ((-1409 * d + half) >> shift), fine + ((7258 * d + half) >> shift)};
        cr_table[JPEG420_RGB888][i] =
            (cr_entry_t){fine + ((5742 * d + half) >> shift), (-2925 * d + half) >> shift};
    }
}

// ---------------------------------------------------------------- inner loops

static inline int clamp255(int32_t v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

// An IDCT output as an index into the colour tables, with `fine` fraction bits.
static inline int32_t sample(int32_t v, int fine) {
    const int32_t max = (256 << fine) - 1;
    v >>= FRACTION - fine;
    return v < 0 ? 0 : v > max ? max : v;
}

static inline void refill(jpeg420_bits_t *in) {
    if (in->left < 0) {
        const uint8_t *p = (const uint8_t *)in->src;
        in->bits |= (uint32_t)(p[0] << 8 | p[1]) << -in->left;
        in->src++;
        in->left += 16;
    }
}

static inline void skip_bits(jpeg420_bits_t *in, unsigned n) {
    in->bits <<= n;
    in->left -= (int)n;
    refill(in);
}

// Decode one block into coef[] (which must be all zero) and return the flags
// described at jpeg420_dq_t. The DC value is stored without DC_BIAS.
uint32_t jpeg420_block(jpeg420_bits_t *in, int32_t *coef, jpeg420_comp_t *c);
// First IDCT pass: columns of coef[] -> rows of work[]. Clears coef[].
void jpeg420_columns(int32_t *coef, int32_t *work, uint32_t flags);
// Second pass for a chroma block: 64 samples, clamped to 0..255, times 8,
// written to every other element of out[].
void jpeg420_rows_c(const int32_t *work, uint16_t *out, uint32_t flags);
// Second pass for a Y block, straight to RGB565 or RGB888. `rgb` points at the
// block's first chroma sample (each covers 2x2 pixels, 8 per row); `stride` in
// bytes; `flip` is DITHER_FLIP or 0.
void jpeg420_rows_y565(const int32_t *work, uint8_t *out, uint32_t flags, const uint8_t *const (*rgb)[3],
                       uint32_t stride);
void jpeg420_rows_y888(const int32_t *work, uint8_t *out, uint32_t flags, const uint8_t *const (*rgb)[3],
                       uint32_t stride, int32_t flip);
// The same for 4:4:4: one chroma sample per pixel, to RGB888.
void jpeg420_rows_y444(const int32_t *work, uint8_t *out, uint32_t flags, const uint8_t *const (*rgb)[3],
                       uint32_t stride, int32_t flip);
// Look both chroma blocks up in cb_table / cr_table.
void jpeg420_chroma(const uint16_t (*cbcr)[2], const uint8_t *(*rgb)[3], const cb_entry_t *cb,
                    const cr_entry_t *cr);
// The same for a single colour: fill rgb[0..63] with one entry.
void jpeg420_chroma_fill(const uint8_t *(*rgb)[3], const uint8_t *const entry[3]);

#if USE_ASM
// Offsets hard-coded in jpeg420_m0.S.
_Static_assert(offsetof(jpeg420_huff_t, limit) == 2048 && offsetof(jpeg420_huff_t, offset) == 2080 &&
                   offsetof(jpeg420_huff_t, symbols) == 2112, "jpeg420_huff_t");
_Static_assert(JPEG420_RUN_MCUS(JPEG420_RGB888) * JPEG420_BUFFERS(JPEG420_RGB888) * 768 <= JPEG420_PIXEL_BYTES &&
                   JPEG420_RUN_MCUS(JPEG420_RGB565) * JPEG420_BUFFERS(JPEG420_RGB565) * 512 <= JPEG420_PIXEL_BYTES,
               "pixels");
_Static_assert(sizeof(jpeg420_dq_t) == 8 && offsetof(jpeg420_comp_t, pred) == 12, "jpeg420_comp_t");
#else

// Symbol for a fast[] entry without a value; reads the long codes.
static unsigned symbol(jpeg420_bits_t *in, const jpeg420_huff_t *h, uint32_t e) {
    if (e) return e >> 8 & 0xFF;
    const uint32_t code = in->bits >> 16;
    int i = 0;
    while (i < 7 && code >= h->limit[i]) i++;
    if (i == 7) {  // no such code: give up on this block, 16 bits at a time
        skip_bits(in, 16);
        return 0;
    }
    const unsigned len = (unsigned)i + 10;
    const unsigned s = h->symbols[((int)(code >> (16 - len)) + h->offset[i]) & 0xFF];
    skip_bits(in, len);
    return s;
}

static int32_t value_bits(jpeg420_bits_t *in, unsigned size) {
    if (size == 0) return 0;
    int32_t v = (int32_t)(in->bits >> (32 - size));
    if (!(in->bits >> 31)) v -= (1 << size) - 1;
    skip_bits(in, size);
    return v;
}

uint32_t jpeg420_block(jpeg420_bits_t *in, int32_t *coef, jpeg420_comp_t *c) {
    uint32_t e = c->dc->fast[in->bits >> (32 - FAST_BITS)];
    skip_bits(in, e & 0xFF);
    int32_t v = (int32_t)e >> 16;
    if (v == 0) v = value_bits(in, symbol(in, c->dc, e) & 15);
    c->pred += v;
    const jpeg420_dq_t *dq = c->dq;
    coef[0] = c->pred * dq->quant;
    dq++;

    uint32_t flags = 0;
    do {
        e = c->ac->fast[in->bits >> (32 - FAST_BITS)];
        skip_bits(in, e & 0xFF);
        v = (int32_t)e >> 16;
        if (v) {
            dq += e >> 11 & 15;
        } else {
            const unsigned rs = symbol(in, c->ac, e);
            if ((rs & 15) == 0) {
                if (rs != 0xF0) break;  // end of block
                dq += 16;
                if (dq >= c->dq + 64) break;
                continue;
            }
            dq += rs >> 4;
            v = value_bits(in, rs & 15);
        }
        coef[(dq->where & 0xFF) / 4] = v * dq->quant;
        flags |= dq->where;
        dq++;
    } while (!(flags >> 31));
    return flags & 0x7FFFFFFF;
}

#define MUL(x, k) (((x) * (k)) >> 8)
#define MUL_SQRT2(x) (((x) * 181) >> 7)  // = MUL(x, 362), as the assembly does it

// 1-D AAN IDCT. `in` spans 2, 4 or 8 inputs; the rest are known to be zero.
static inline void idct8(const int32_t *in, int n, int32_t t[8]) {
    int32_t c10, c11, c12, c13, z5, z10, z11, z12, z13;
    if (n == 2) {
        t[0] = t[1] = t[2] = t[3] = in[0];
        t[7] = in[1];
        t[6] = MUL(in[1], 217);
        t[5] = MUL(in[1], 145);
        t[4] = -MUL(in[1], 51);
        return;
    }
    if (n == 4) {
        c10 = c11 = in[0];
        c13 = in[2];
        c12 = MUL(in[2], 106);
        z13 = in[3];
        z10 = -in[3];
        z11 = z12 = in[1];
    } else {
        c10 = in[0] + in[4];
        c11 = in[0] - in[4];
        c13 = in[2] + in[6];
        c12 = MUL_SQRT2(in[2] - in[6]) - c13;
        z13 = in[5] + in[3];
        z10 = in[5] - in[3];
        z11 = in[1] + in[7];
        z12 = in[1] - in[7];
    }
    t[0] = c10 + c13;
    t[3] = c10 - c13;
    t[1] = c11 + c12;
    t[2] = c11 - c12;
    t[7] = z11 + z13;
    z5 = MUL(z10 + z12, 473);
    t[6] = MUL(z10, -669) + z5 - t[7];
    t[5] = MUL_SQRT2(z11 - z13) - t[6];
    t[4] = MUL(z12, 277) - z5 + t[5];
}

void jpeg420_columns(int32_t *coef, int32_t *work, uint32_t flags) {
    for (int c = 0; c < 8; c++, coef += 8, work++) {
        if (!(flags >> (8 + c) & 1)) {
            for (int r = 0; r < 8; r++) work[r * 8] = coef[0];
            coef[0] = 0;
            continue;
        }
        int32_t t[8];
        idct8(coef, flags >> (16 + c) & 1 ? 8 : 4, t);
        work[0] = t[0] + t[7];
        work[8] = t[1] + t[6];
        work[16] = t[2] + t[5];
        work[24] = t[3] - t[4];
        work[32] = t[3] + t[4];
        work[40] = t[2] - t[5];
        work[48] = t[1] - t[6];
        work[56] = t[0] - t[7];
        memset(coef, 0, 8 * sizeof *coef);
    }
}

// Number of columns the second pass has to look at.
static inline int used_columns(uint32_t flags) {
    const uint32_t cols = (flags >> 8 & 0xFF) | (flags >> 24 & 0x7F) << 1;
    return cols & 0xF0 ? 8 : cols & 0x0C ? 4 : 2;
}

// `dither` is added to the even samples and subtracted from the odd ones.
static inline void row(const int32_t *work, int n, int fine, int32_t dither, int32_t p[8]) {
    int32_t t[8];
    idct8(work, n, t);
    t[7] += dither;
    t[6] -= dither;
    t[5] += dither;
    t[4] += dither;
    p[0] = sample(t[0] + t[7], fine);
    p[1] = sample(t[1] + t[6], fine);
    p[2] = sample(t[2] + t[5], fine);
    p[3] = sample(t[3] - t[4], fine);
    p[4] = sample(t[3] + t[4], fine);
    p[5] = sample(t[2] - t[5], fine);
    p[6] = sample(t[1] - t[6], fine);
    p[7] = sample(t[0] - t[7], fine);
}

void jpeg420_rows_c(const int32_t *work, uint16_t *out, uint32_t flags) {
    const int n = used_columns(flags);
    for (int r = 0; r < 8; r++, work += 8) {
        int32_t p[8];
        row(work, n, 0, 0, p);
        for (int i = 0; i < 8; i++, out += 2) *out = (uint16_t)(p[i] * 8);
    }
}

void jpeg420_rows_y565(const int32_t *work, uint8_t *out, uint32_t flags, const uint8_t *const (*rgb)[3],
                       uint32_t stride) {
    const int n = used_columns(flags);
    for (int r = 0; r < 8; r++, work += 8, out += stride) {
        int32_t p[8];
        row(work, n, 0, 0, p);
        for (int i = 0; i < 8; i++) {
            const uint8_t *const *t = rgb[i / 2];
            ((uint16_t *)out)[i] = (uint16_t)(((const uint16_t *)t[0])[p[i]] | ((const uint16_t *)t[1])[p[i]] |
                                              ((const uint16_t *)t[2])[p[i]]);
        }
        if (r & 1) rgb += 8;
    }
}

void jpeg420_rows_y888(const int32_t *work, uint8_t *out, uint32_t flags, const uint8_t *const (*rgb)[3],
                       uint32_t stride, int32_t flip) {
    const int n = used_columns(flags);
    int32_t dither = first_dither(flip);
    for (int r = 0; r < 8; r++, work += 8, out += stride, dither ^= flip) {
        int32_t p[8];
        row(work, n, FINE, dither, p);
        for (int i = 0; i < 8; i++)
            for (int c = 0; c < 3; c++) out[i * 3 + c] = rgb[i / 2][c][p[i]];
        if (r & 1) rgb += 8;
    }
}

void jpeg420_rows_y444(const int32_t *work, uint8_t *out, uint32_t flags, const uint8_t *const (*rgb)[3],
                       uint32_t stride, int32_t flip) {
    const int n = used_columns(flags);
    int32_t dither = first_dither(flip);
    for (int r = 0; r < 8; r++, work += 8, out += stride, rgb += 8, dither ^= flip) {
        int32_t p[8];
        row(work, n, FINE, dither, p);
        for (int i = 0; i < 8; i++)
            for (int c = 0; c < 3; c++) out[i * 3 + c] = rgb[i][c][p[i]];
    }
}

void jpeg420_chroma(const uint16_t (*cbcr)[2], const uint8_t *(*rgb)[3], const cb_entry_t *cb,
                    const cr_entry_t *cr) {
    for (int i = 0; i < 64; i++) {
        const cb_entry_t *b = cb + cbcr[i][0] / 8;
        const cr_entry_t *r = cr + cbcr[i][1] / 8;
        rgb[i][0] = r->r;
        rgb[i][1] = b->g + r->g;
        rgb[i][2] = b->b;
    }
}

void jpeg420_chroma_fill(const uint8_t *(*rgb)[3], const uint8_t *const entry[3]) {
    for (int i = 0; i < 64; i++) memcpy(rgb[i], entry, sizeof rgb[i]);
}

#endif  // USE_ASM

// ---------------------------------------------------------------- headers

static bool build_huffman(jpeg420_huff_t *h, const uint8_t *counts, const uint8_t *symbols, int n) {
    memcpy(h->symbols, symbols, (size_t)n);
    memset(h->fast, 0, sizeof h->fast);
    uint32_t code = 0;
    int k = 0;
    for (int len = 1; len <= 16; len++, code <<= 1) {
        if (len > FAST_BITS) h->offset[len - 10] = k - (int32_t)code;
        for (int i = counts[len - 1]; i > 0; i--, k++, code++) {
            if (code >> len) return false;  // more codes than fit
            if (len > FAST_BITS) continue;
            uint32_t *p = &h->fast[code << (FAST_BITS - len)];
            const uint32_t sym = symbols[k];
            const int size = (int)(sym & 15), spare = FAST_BITS - len - size;
            if (size == 0 || spare < 0) {
                for (int m = 1 << (FAST_BITS - len); m > 0; m--) *p++ = sym << 8 | (uint32_t)len;
                continue;
            }
            const uint32_t low = (sym >> 4) << 11 | (uint32_t)(len + size);
            for (int v = 0; v < 1 << size; v++) {
                const int value = v >> (size - 1) ? v : v - (1 << size) + 1;
                for (int m = 1 << spare; m > 0; m--) *p++ = (uint32_t)value << 16 | low;
            }
        }
        if (len > FAST_BITS) h->limit[len - 10] = code << (16 - len);
    }
    h->limit[7] = 0xFFFFFFFF;  // stops the search for a code that does not exist
    return true;
}

static void build_dequant(jpeg420_dq_t *dq, const uint8_t *q) {
    for (int k = 0; k < 64 + 16; k++, dq++) {
        const int pos = zigzag[k < 64 ? k : 63], row = pos >> 3, col = pos & 7;
        dq->quant = k < 64 ? (q[k] * aan_scale[pos] + (1 << (16 - FRACTION))) >> (17 - FRACTION) : 0;
        dq->where = (uint32_t)(col * 8 + row) * 4;
        if (row) dq->where |= 1u << (8 + col);
        if (row >= 4) dq->where |= 1u << (16 + col);
        if (row == 0 && col) dq->where |= 1u << (23 + col);
        if (k >= 63) dq->where |= 1u << 31;
    }
}

// Reads all segments up to the start of the scan. Returns its offset, or minus an error.
static int parse_header(jpeg420_t *j, const uint8_t *d, uint32_t len) {
    const uint8_t *quant[4] = {0};
    uint8_t quant_id[3] = {0}, comp_id[3] = {0};
    unsigned have = 0;  // bit 0..3: Huffman tables, bit 4: frame header
    if (len < 4 || d[0] != 0xFF || d[1] != 0xD8) return -JPEG420_ERR_FORMAT;
    j->restart = 0;
    for (uint32_t pos = 2;;) {
        if (pos + 4 > len || d[pos] != 0xFF) return -JPEG420_ERR_FORMAT;
        const uint8_t marker = d[pos + 1];
        if (marker == 0xFF) {  // fill byte
            pos++;
            continue;
        }
        const uint8_t *s = d + pos + 4;
        const uint32_t size = (uint32_t)(d[pos + 2] << 8 | d[pos + 3]);
        pos += 2 + size;
        if (size < 2 || pos > len) return -JPEG420_ERR_FORMAT;
        const uint8_t *const end = d + pos;
        if (marker == 0xDB) {  // quantisation tables
            for (; s < end; s += 65) {
                if (*s & 0xF0) return -JPEG420_ERR_UNSUPPORTED;  // 16-bit
                if (*s > 3 || s + 65 > end) return -JPEG420_ERR_FORMAT;
                quant[*s] = s + 1;
            }
        } else if (marker == 0xC4) {  // Huffman tables
            while (s < end) {
                int n = 0;
                if (s + 17 > end) return -JPEG420_ERR_FORMAT;
                for (int i = 1; i <= 16; i++) n += s[i];
                if (*s & 0xEE) return -JPEG420_ERR_UNSUPPORTED;
                if (n > 256 || s + 17 + n > end) return -JPEG420_ERR_FORMAT;
                if (!build_huffman(&j->huff[*s >> 4][*s & 1], s + 1, s + 17, n)) return -JPEG420_ERR_FORMAT;
                have |= 1u << ((*s >> 4) * 2 + (*s & 1));
                s += 17 + n;
            }
        } else if (marker == 0xC0) {  // baseline frame
            if (size < 8) return -JPEG420_ERR_FORMAT;
            j->height = s[1] << 8 | s[2];
            j->width = s[3] << 8 | s[4];
            if (s[0] != 8 || s[5] != 3 || size < 17) return -JPEG420_ERR_UNSUPPORTED;
            j->mcu = s[7] == 0x11 ? 8 : 16;
            for (int i = 0; i < 3; i++) {
                comp_id[i] = s[6 + i * 3];
                if (s[7 + i * 3] != (i || j->mcu == 8 ? 0x11 : 0x22)) return -JPEG420_ERR_UNSUPPORTED;
                quant_id[i] = s[8 + i * 3] & 3;
            }
            have |= 16;
        } else if (marker > 0xC0 && marker < 0xD0 && marker != 0xC8 && marker != 0xCC) {
            return -JPEG420_ERR_UNSUPPORTED;  // progressive, lossless, ...
        } else if (marker == 0xDD) {  // restart interval
            if (size < 4) return -JPEG420_ERR_FORMAT;
            j->restart = s[0] << 8 | s[1];
        } else if (marker == 0xDA) {  // scan
            if (!(have & 16) || j->width <= 0 || j->height <= 0) return -JPEG420_ERR_FORMAT;
            if (size < 12 || s[0] != 3) return -JPEG420_ERR_UNSUPPORTED;
            for (int i = 0; i < 3; i++) {
                const unsigned dc = s[2 + i * 2] >> 4, ac = s[2 + i * 2] & 15;
                if (s[1 + i * 2] != comp_id[i]) return -JPEG420_ERR_UNSUPPORTED;
                if (dc > 1 || ac > 1 || !(have >> dc & 1) || !(have >> (2 + ac) & 1) || !quant[quant_id[i]])
                    return -JPEG420_ERR_FORMAT;
                build_dequant(j->dq[i], quant[quant_id[i]]);
                j->comp[i] = (jpeg420_comp_t){j->dq[i], &j->huff[0][dc], &j->huff[1][ac], 0};
            }
            return (int)pos;
        }
    }
}

// Remove the stuffed zero after each FF and the restart markers, in place.
// Stops at any other marker. Returns the new end.
static uint8_t *unstuff(uint8_t *d, const uint8_t *s, const uint8_t *end) {
    while (s < end) {
        const uint8_t c = *s++;
        if (c == 0xFF) {
            if (s == end) break;
            const uint8_t m = *s++;
            if (m >= 0xD0 && m <= 0xD7) continue;
            if (m != 0) break;
        }
        *d++ = c;
    }
    return d;
}

// ---------------------------------------------------------------- blocks

// Y of a flat block, as indices into the colour tables: [row & 1][column & 1].
// Without dither they are all the same.
typedef int32_t flat_y_t[2][2];
static inline void flat_level(flat_y_t y, jpeg420_format_t format, int32_t dc, int32_t flip) {
    const int fine = format == JPEG420_RGB888 ? FINE : 0;
    int32_t dither = first_dither(flip);
    for (int r = 0; r < 2; r++, dither ^= flip) {
        y[r][0] = sample(dc + dither, fine);
        y[r][1] = sample(dc - dither, fine);
    }
}

// Fill w x h pixels with one colour, given by Y (from flat_level()) and the tables
// of its chroma. w must be 2 or a multiple of 4, h even.
static void fill(jpeg420_format_t format, uint8_t *out, int w, int h, uint32_t stride, const uint8_t *const rgb[3],
                 const flat_y_t y) {
    if (format == JPEG420_RGB565) {
        const int32_t i = y[0][0];
        uint32_t p = (uint32_t)(((const uint16_t *)rgb[0])[i] | ((const uint16_t *)rgb[1])[i] |
                                ((const uint16_t *)rgb[2])[i]);
        p |= p << 16;
        for (; h > 0; h--, out += stride)
            for (int i = 0; i < w / 2; i++) ((uint32_t *)out)[i] = p;
        return;
    }
    for (int first = 0; first < 2; first++, out += stride) {  // the even rows, then the odd ones
        const int32_t even = y[first][0], odd = y[first][1];
        const uint32_t r0 = rgb[0][even], g0 = rgb[1][even], b0 = rgb[2][even];
        const uint32_t r1 = rgb[0][odd], g1 = rgb[1][odd], b1 = rgb[2][odd];
        uint8_t *line = out;
        if (w == 2) {
            for (int i = first; i < h; i += 2, line += 2 * stride) {
                line[0] = (uint8_t)r0, line[1] = (uint8_t)g0, line[2] = (uint8_t)b0;
                line[3] = (uint8_t)r1, line[4] = (uint8_t)g1, line[5] = (uint8_t)b1;
            }
            continue;
        }
        // Four pixels are three words.
        const uint32_t p0 = r0 | g0 << 8 | b0 << 16 | r1 << 24, p1 = g1 | b1 << 8 | r0 << 16 | g0 << 24,
                       p2 = b0 | r1 << 8 | g1 << 16 | b1 << 24;
        for (int i = first; i < h; i += 2, line += 2 * stride) {
            uint32_t *o = (uint32_t *)line;
            for (int k = 0; k < w / 4; k++, o += 3) o[0] = p0, o[1] = p1, o[2] = p2;
        }
    }
}

// Look up the colours of the chroma blocks coef[cb] and coef[cb + 1]. Without AC
// coefficients it is only one, returned in flat[]; otherwise fill j->rgb.
static bool chroma_is_flat(jpeg420_t *j, int cb, const uint32_t flags[2], const uint8_t *flat[3]) {
    const cb_entry_t *const cb_entry = cb_table[j->format];
    const cr_entry_t *const cr_entry = cr_table[j->format];
    int32_t(*const coef)[64] = &j->coef[cb];
    if ((flags[0] | flags[1]) == 0) {
        const cb_entry_t *b = &cb_entry[clamp255(coef[0][0] >> FRACTION)];
        const cr_entry_t *r = &cr_entry[clamp255(coef[1][0] >> FRACTION)];
        flat[0] = r->r;
        flat[1] = b->g + r->g;
        flat[2] = b->b;
        coef[0][0] = coef[1][0] = 0;
        return true;
    }
    for (int i = 0; i < 2; i++) {
        jpeg420_columns(coef[i], j->work, flags[i]);
        jpeg420_rows_c(j->work, &j->cbcr[0][i], flags[i]);
    }
    jpeg420_chroma(j->cbcr, j->rgb, cb_entry, cr_entry);
    return false;
}

// 4:4:4: turn three decoded blocks into 8x8 pixels.
static void output_mcu444(jpeg420_t *j, const uint32_t flags[3], uint8_t *out, uint32_t stride) {
    for (int i = 0; i < 3; i++) j->coef[i][0] += DC_BIAS;
    const uint8_t *flat[3];
    const bool flat_chroma = chroma_is_flat(j, 1, &flags[1], flat);
    const uint8_t *const(*rgb)[3] = (const uint8_t *const(*)[3])j->rgb;
    if (flags[0]) {
        jpeg420_columns(j->coef[0], j->work, flags[0]);
        if (flat_chroma) {  // all samples are the same, so the faster loop for 4:2:0 will do
            jpeg420_chroma_fill(j->rgb, flat);
            jpeg420_rows_y888(j->work, out, flags[0], rgb, stride, j->flip);
        } else {
            jpeg420_rows_y444(j->work, out, flags[0], rgb, stride, j->flip);
        }
        return;
    }
    flat_y_t y;
    flat_level(y, JPEG420_RGB888, j->coef[0][0], j->flip);
    j->coef[0][0] = 0;
    if (flat_chroma) {
        fill(JPEG420_RGB888, out, 8, 8, stride, flat, y);
        return;
    }
    for (int r = 0; r < 8; r++, out += stride - 24)
        for (int i = 0; i < 8; i++, rgb++, out += 3) {
            const int32_t k = y[r & 1][i & 1];
            out[0] = (*rgb)[0][k];
            out[1] = (*rgb)[1][k];
            out[2] = (*rgb)[2][k];
        }
}

// 4:2:0: turn six decoded blocks into 16x16 pixels.
static void output_mcu420(jpeg420_t *j, const uint32_t flags[6], uint8_t *out, uint32_t stride) {
    const jpeg420_format_t format = j->format;
    const uint32_t half = 8 * (uint32_t)JPEG420_BYTES_PER_PIXEL(format);  // 8 pixels in bytes
    for (int i = 0; i < 6; i++) j->coef[i][0] += DC_BIAS;

    const uint8_t *flat[3];
    const bool flat_chroma = chroma_is_flat(j, 4, &flags[4], flat);
    if (flat_chroma && (flags[0] | flags[1] | flags[2] | flags[3])) jpeg420_chroma_fill(j->rgb, flat);

    for (int i = 0; i < 4; i++) {
        uint8_t *o = out + (uint32_t)(i >> 1) * 8 * stride + (uint32_t)(i & 1) * half;
        const uint8_t *const(*rgb)[3] = (const uint8_t *const(*)[3]) & j->rgb[(i >> 1) * 32 + (i & 1) * 4];
        if (flags[i]) {
            jpeg420_columns(j->coef[i], j->work, flags[i]);
            if (format == JPEG420_RGB565)
                jpeg420_rows_y565(j->work, o, flags[i], rgb, stride);
            else
                jpeg420_rows_y888(j->work, o, flags[i], rgb, stride, j->flip);
            continue;
        }
        flat_y_t y;  // no AC coefficients: one Y for all 8x8 pixels
        flat_level(y, format, j->coef[i][0], j->flip);
        j->coef[i][0] = 0;
        if (flat_chroma) {
            fill(format, o, 8, 8, stride, flat, y);
        } else {
            for (int r = 0; r < 4; r++, rgb += 8, o += 2 * stride)
                for (int c = 0; c < 4; c++) fill(format, o + (uint32_t)c * half / 4, 2, 2, stride, rgb[c], y);
        }
    }
}

int jpeg420_decode(jpeg420_t *j, uint8_t *data, uint32_t len, int max_h, jpeg420_format_t format,
                   const jpeg420_sink_t *sink) {
    const int start = parse_header(j, data, len);
    if (start < 0) return -start;
    j->flip = 0;
    if (format == JPEG420_RGB888_DITHERED) {
        j->flip = DITHER_FLIP;
        format = JPEG420_RGB888;  // which it is in all other respects
    }
    if (j->mcu == 8 && format != JPEG420_RGB888) return JPEG420_ERR_UNSUPPORTED;

    // The bit reader takes 16 bits at a time, so the data must start even.
    uint8_t *const scan = (uint8_t *)((uintptr_t)(data + start) & ~(uintptr_t)1);
    j->end = (const uint16_t *)((uintptr_t)(unstuff(scan, data + start, data + len) + 5) & ~(uintptr_t)1);
    j->in.src = (const uint16_t *)scan;
    j->in.bits = (uint32_t)scan[0] << 24 | (uint32_t)(scan[1] << 16 | scan[2] << 8 | scan[3]);
    j->in.left = 16;
    j->in.src += 2;
    memset(j->coef, 0, sizeof j->coef);
    if (j->format != format) {
        j->format = format;
        j->buf = 0;
    }

    static const uint8_t component[2][6] = {{0, 0, 0, 0, 1, 2}, {0, 1, 2}};  // of each block
    const int mcu = j->mcu;
    const bool full_chroma = mcu == 8;
    const int blocks = full_chroma ? 3 : 6;
    const int max_run = JPEG420_RUN_MCUS(format) * (full_chroma ? 4 : 1);
    const uint32_t mcu_bytes = (uint32_t)(mcu * JPEG420_BYTES_PER_PIXEL(format));  // one row of an MCU
    const uint32_t buf_bytes = (uint32_t)(max_run * mcu) * mcu_bytes;
    const int cols = (j->width + mcu - 1) / mcu;
    const int height = j->height < max_h ? j->height : max_h;
    int restart = j->restart;
    for (int y = 0; y < height; y += mcu) {
        int lo, hi;
        sink->span(sink->ctx, y, mcu, &lo, &hi);
        const int first = lo / mcu, last = hi < lo ? -1 : hi / mcu;  // visible MCUs
        for (int x = 0; x < cols;) {
            int run = 1;  // MCUs handled in this round
            const bool visible = x >= first && x <= last;
            if (visible) {
                const int limit = last < cols - 1 ? last : cols - 1;
                run = limit - x + 1 < max_run ? limit - x + 1 : max_run;
            }
            uint8_t *const px = j->pixels + (uint32_t)j->buf * buf_bytes;
            for (int m = 0; m < run; m++) {
                uint32_t flags[6];
                if (j->restart && restart-- == 0) {
                    restart = j->restart - 1;
                    const int odd = j->in.left & 7;  // the rest of the current byte
                    skip_bits(&j->in, (unsigned)odd);
                    for (int i = 0; i < 3; i++) j->comp[i].pred = 0;
                }
                for (int i = 0; i < blocks; i++)
                    flags[i] = jpeg420_block(&j->in, j->coef[i], &j->comp[component[full_chroma][i]]);
                if (j->in.src > j->end + 1) return JPEG420_ERR_DATA;
                if (visible)
                    (full_chroma ? output_mcu444 : output_mcu420)(j, flags, px + (uint32_t)m * mcu_bytes,
                                                                  (uint32_t)run * mcu_bytes);
                else
                    memset(j->coef, 0, sizeof j->coef);
            }
            if (visible) {
                j->buf = (j->buf + 1) % JPEG420_BUFFERS(format);
                sink->draw(sink->ctx, x * mcu, y, run * mcu, mcu, px);
            }
            x += run;
        }
    }
    return JPEG420_OK;
}
