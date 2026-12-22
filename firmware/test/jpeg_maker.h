// Makes small baseline JPEGs from random DCT coefficients, for the tests.
//
// The caller sees the coefficients of every block, so it can compute what the
// decoder has to produce. No video, no other encoder needed; also runs on the Pico.
#pragma once
#include <stdint.h>
#include <string.h>

typedef enum {
    JM_FLAT,     // DC only
    JM_SPARSE,   // a few low frequencies, like most real blocks
    JM_SINGLE,   // one coefficient per block, walking through all 63 positions
    JM_DENSE,    // every coefficient set, all small
    JM_MIXED,    // each block one of the above
    JM_EXTREME,  // anything the format allows, far outside real pictures
    JM_STYLES
} jm_style_t;

typedef enum {
    JM_STANDARD,  // the tables of the JPEG standard (codes up to 16 bits)
    JM_EQUAL,     // all codes equally long: 8 bits for AC, 4 for DC
    JM_REVERSED,  // standard lengths, but the most common symbols get the longest codes
    JM_TABLES
} jm_tables_t;

typedef struct {
    int width, height;
    int restart;  // MCUs between restart markers, 0 = none
    jm_style_t style;
    jm_tables_t tables;
    uint32_t seed;
    int mcu;  // size of an MCU: 16 for 4:2:0, 8 for 4:4:4
} jm_spec_t;

// Quantised coefficients of one MCU (4:2:0: Y0..Y3, Cb, Cr; 4:4:4: Y, Cb, Cr),
// each block in zigzag order.
typedef void (*jm_mcu_fn)(void *ctx, int mx, int my, const int16_t level[6][64]);

static uint32_t jm_rand(uint32_t *s) {
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    return *s;
}

static int jm_range(uint32_t *s, int lo, int hi) { return lo + (int)(jm_rand(s) % (uint32_t)(hi - lo + 1)); }

// Quantiser steps in zigzag order: finer for low frequencies, different for Y and chroma.
static int jm_quant(int chroma, int k) { return chroma ? 4 + k / 3 : 3 + k / 5; }

static const uint8_t jm_dc_counts[2][16] = {
    {0, 1, 5, 1, 1, 1, 1, 1, 1},
    {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1},
};
static const uint8_t jm_ac_counts[2][16] = {
    {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 125},
    {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 119},
};
// The symbols of the standard tables that have codes of up to 12 bits; the
// others follow in ascending order.
static const uint8_t jm_ac_common[2][43] = {
    {0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61,
     0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xA1, 0x08, 0x23, 0x42, 0xB1, 0xC1, 0x15, 0x52,
     0xD1, 0xF0, 0x24, 0x33, 0x62, 0x72, 0x82},
    {0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61,
     0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xA1, 0xB1, 0xC1, 0x09, 0x23, 0x33,
     0x52, 0xF0, 0x15, 0x62, 0x72, 0xD1, 0x0A, 0x16, 0x24, 0x34, 0xE1, 0x25, 0xF1},
};
static const uint8_t jm_ac_ncommon[2] = {37, 43};

typedef struct {
    uint8_t counts[16], symbols[162];
    int n;
    uint16_t code[256];
    uint8_t len[256];
} jm_huff_t;

static void jm_huffman(jm_huff_t *h, int ac, int chroma, jm_tables_t kind) {
    memset(h, 0, sizeof *h);
    memcpy(h->counts, ac ? jm_ac_counts[chroma] : jm_dc_counts[chroma], 16);
    if (ac) {
        h->n = jm_ac_ncommon[chroma];
        memcpy(h->symbols, jm_ac_common[chroma], (size_t)h->n);
        for (int s = 0; s < 256; s++) {
            const int size = s & 15;
            if (size > 10 || (size == 0 && s != 0 && s != 0xF0)) continue;
            if (!memchr(jm_ac_common[chroma], s, jm_ac_ncommon[chroma])) h->symbols[h->n++] = (uint8_t)s;
        }
    } else {
        for (h->n = 0; h->n < 12; h->n++) h->symbols[h->n] = (uint8_t)h->n;
    }
    if (kind == JM_EQUAL) {
        memset(h->counts, 0, 16);
        h->counts[ac ? 7 : 3] = (uint8_t)h->n;
    } else if (kind == JM_REVERSED) {
        for (int i = 0; i < h->n / 2; i++) {
            const uint8_t t = h->symbols[i];
            h->symbols[i] = h->symbols[h->n - 1 - i];
            h->symbols[h->n - 1 - i] = t;
        }
    }
    unsigned code = 0;
    for (int len = 1, k = 0; len <= 16; len++, code <<= 1)
        for (int i = 0; i < h->counts[len - 1]; i++, k++) {
            h->code[h->symbols[k]] = (uint16_t)code++;
            h->len[h->symbols[k]] = (uint8_t)len;
        }
}

typedef struct {
    uint8_t *buf;
    uint32_t len, cap;  // len keeps counting past cap, nothing is written there
    uint32_t acc;
    int nbits;
} jm_out_t;

static void jm_byte(jm_out_t *o, unsigned b) {
    if (o->len < o->cap) o->buf[o->len] = (uint8_t)b;
    o->len++;
}

static void jm_word(jm_out_t *o, unsigned w) {
    jm_byte(o, w >> 8);
    jm_byte(o, w);
}

static void jm_bits(jm_out_t *o, unsigned value, int n) {
    while (n--) {
        o->acc = o->acc << 1 | (value >> n & 1);
        if (++o->nbits == 8) {
            jm_byte(o, o->acc & 0xFF);
            if ((o->acc & 0xFF) == 0xFF) jm_byte(o, 0);
            o->nbits = 0;
        }
    }
}

static void jm_flush(jm_out_t *o) {
    while (o->nbits) jm_bits(o, 1, 1);
}

static void jm_symbol(jm_out_t *o, const jm_huff_t *h, int run, int value) {
    int size = 0;
    for (int a = value < 0 ? -value : value; a; a >>= 1) size++;
    jm_bits(o, h->code[run << 4 | size], h->len[run << 4 | size]);
    jm_bits(o, (unsigned)(value < 0 ? value - 1 : value) & ((1u << size) - 1), size);
}

static void jm_block(jm_out_t *o, const jm_huff_t *dc, const jm_huff_t *ac, const int16_t *level, int *pred) {
    jm_symbol(o, dc, 0, level[0] - *pred);
    *pred = level[0];
    int run = 0;
    for (int k = 1; k < 64; k++) {
        if (level[k] == 0) {
            run++;
            continue;
        }
        for (; run > 15; run -= 16) jm_bits(o, ac->code[0xF0], ac->len[0xF0]);
        jm_symbol(o, ac, run, level[k]);
        run = 0;
    }
    if (run) jm_bits(o, ac->code[0], ac->len[0]);
}

static void jm_levels(const jm_spec_t *s, uint32_t *rng, int chroma, unsigned index, int16_t *level) {
    memset(level, 0, 64 * sizeof *level);
    if (s->style == JM_EXTREME) {
        level[0] = (int16_t)jm_range(rng, -1023, 1023);
        for (int n = jm_range(rng, 0, 63); n > 0; n--)
            level[jm_range(rng, 1, 63)] = (int16_t)(jm_range(rng, -1023, 1023) >> jm_range(rng, 0, 9));
        return;
    }
    const jm_style_t style = s->style == JM_MIXED ? (jm_style_t)jm_range(rng, JM_FLAT, JM_DENSE) : s->style;
    level[0] = (int16_t)(jm_range(rng, -640, 640) / jm_quant(chroma, 0));  // average level 48..208
    if (style == JM_SPARSE) {
        for (int n = jm_range(rng, 1, 6); n > 0; n--) {
            const int k = jm_range(rng, 1, 14);
            level[k] = (int16_t)(jm_range(rng, -120, 120) / jm_quant(chroma, k));
        }
    } else if (style == JM_SINGLE) {
        const int k = 1 + (int)(index % 63);
        level[k] = (int16_t)((jm_rand(rng) & 1 ? 240 : -240) / jm_quant(chroma, k));
    } else if (style == JM_DENSE) {
        for (int k = 1; k < 64; k++) level[k] = jm_rand(rng) & 1 ? 1 : -1;
    }
}

// Returns the size of the JPEG; if it is larger than cap, buf is incomplete.
static uint32_t jm_make(const jm_spec_t *s, uint8_t *buf, uint32_t cap, jm_mcu_fn on_mcu, void *ctx) {
    static jm_huff_t huff[2][2];  // [AC][chroma]
    jm_out_t o = {buf, 0, cap, 0, 0};
    jm_word(&o, 0xFFD8);
    jm_word(&o, 0xFFFE);  // a comment of 0..3 bytes, so the picture data can start at any address
    jm_word(&o, 2 + s->seed % 4);
    for (uint32_t i = 0; i < s->seed % 4; i++) jm_byte(&o, 0xFF);
    for (int c = 0; c < 2; c++) {
        jm_word(&o, 0xFFDB);
        jm_word(&o, 67);
        jm_byte(&o, (unsigned)c);
        for (int k = 0; k < 64; k++) jm_byte(&o, (unsigned)jm_quant(c, k));
    }
    jm_word(&o, 0xFFC0);
    jm_word(&o, 17);
    jm_byte(&o, 8);
    jm_word(&o, (unsigned)s->height);
    jm_word(&o, (unsigned)s->width);
    jm_byte(&o, 3);
    for (int c = 0; c < 3; c++) {
        jm_byte(&o, (unsigned)c + 1);
        jm_byte(&o, c || s->mcu == 8 ? 0x11 : 0x22);
        jm_byte(&o, c ? 1 : 0);
    }
    for (int ac = 0; ac < 2; ac++)
        for (int c = 0; c < 2; c++) {
            jm_huff_t *h = &huff[ac][c];
            jm_huffman(h, ac, c, s->tables);
            jm_word(&o, 0xFFC4);
            jm_word(&o, 19 + (unsigned)h->n);
            jm_byte(&o, (unsigned)(ac << 4 | c));
            for (int i = 0; i < 16; i++) jm_byte(&o, h->counts[i]);
            for (int i = 0; i < h->n; i++) jm_byte(&o, h->symbols[i]);
        }
    if (s->restart) {
        jm_word(&o, 0xFFDD);
        jm_word(&o, 4);
        jm_word(&o, (unsigned)s->restart);
    }
    jm_word(&o, 0xFFDA);
    jm_word(&o, 12);
    jm_byte(&o, 3);
    for (int c = 0; c < 3; c++) {
        jm_byte(&o, (unsigned)c + 1);
        jm_byte(&o, c ? 0x11 : 0x00);
    }
    jm_byte(&o, 0);
    jm_byte(&o, 63);
    jm_byte(&o, 0);

    uint32_t rng = s->seed * 2654435761u | 1;
    int pred[3] = {0};
    unsigned index = 0, mcu = 0;
    const int size = s->mcu, luma = size == 8 ? 1 : 4;
    for (int my = 0; my < (s->height + size - 1) / size; my++)
        for (int mx = 0; mx < (s->width + size - 1) / size; mx++, mcu++) {
            if (s->restart && mcu && mcu % (unsigned)s->restart == 0) {
                jm_flush(&o);
                jm_word(&o, 0xFFD0 + (mcu / (unsigned)s->restart - 1) % 8);
                memset(pred, 0, sizeof pred);
            }
            int16_t level[6][64];
            for (int b = 0; b < luma + 2; b++) {
                const int chroma = b >= luma, comp = chroma ? b - luma + 1 : 0;
                jm_levels(s, &rng, chroma, index++, level[b]);
                jm_block(&o, &huff[0][chroma], &huff[1][chroma], level[b], &pred[comp]);
            }
            if (on_mcu) on_mcu(ctx, mx, my, (const int16_t(*)[64])level);
        }
    jm_flush(&o);
    jm_word(&o, 0xFFD9);
    return o.len;
}

// Damage a JPEG the way a broken transfer could. Returns the new length.
static uint32_t jm_damage(uint32_t *rng, uint8_t *d, uint32_t len) {
    switch (jm_rand(rng) % 5) {
    case 0:  // flipped bits
        for (int i = jm_range(rng, 1, 8); i > 0; i--) d[jm_rand(rng) % len] ^= (uint8_t)(1u << jm_rand(rng) % 8);
        return len;
    case 1:  // a wrong byte in the headers
        d[jm_rand(rng) % (len < 700 ? len : 700)] = (uint8_t)jm_rand(rng);
        return len;
    case 2:  // the end is missing
        return jm_rand(rng) % len;
    case 3:  // noise from some point on
        for (uint32_t i = jm_rand(rng) % len; i < len; i++) d[i] = (uint8_t)jm_rand(rng);
        return len;
    default: {  // a piece in the middle is missing
        const uint32_t at = jm_rand(rng) % len, n = jm_rand(rng) % (len - at);
        memmove(d + at, d + at + n, len - at - n);
        return len - n;
    }
    }
}
