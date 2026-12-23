// Baseline JPEG decoder for small images, written for the Cortex-M0+.
//
// It handles exactly what stream.py sends: 8-bit baseline (SOF0), one
// interleaved scan, three components with 2x2,1x1,1x1 sampling (4:2:0) or, for
// RGB888 output only, 1x1,1x1,1x1 (4:4:4), optional restart markers. Anything
// else is refused with an error.
#pragma once
#include <stdint.h>

enum {
    JPEG420_OK = 0,
    JPEG420_ERR_FORMAT = 1,       // not a JPEG, or a damaged header
    JPEG420_ERR_UNSUPPORTED = 2,  // a valid JPEG of a kind this decoder does not do
    JPEG420_ERR_DATA = 3,         // damaged or truncated picture data
};

typedef enum {
    JPEG420_RGB565,  // uint16_t per pixel, native byte order
    JPEG420_RGB888,  // 3 bytes per pixel: red, green, blue; each rounded to its upper 6 bits
    JPEG420_RGB888_DITHERED,  // the same, but each 2x2 pixels average closer to the exact colour
} jpeg420_format_t;

// Pixels are produced in runs of up to JPEG420_RUN_MCUS(format) 16x16 blocks
// (MCUs), into JPEG420_BUFFERS(format) buffers in turn. All formats share the
// same 10 KB, so larger pixels get fewer and shorter buffers. The MCUs of 4:4:4
// are 8x8 pixels; four times as many make a run, twice as wide and half as high.
#define JPEG420_BYTES_PER_PIXEL(format) ((format) == JPEG420_RGB565 ? 2 : 3)
#define JPEG420_RUN_MCUS(format) ((format) == JPEG420_RGB565 ? 5 : 4)
#define JPEG420_BUFFERS(format) ((format) == JPEG420_RGB565 ? 4 : 3)
#define JPEG420_PIXEL_BYTES (4 * 5 * 16 * 16 * 2)

// One Huffman table. Entry layout of fast[] (indexed by the next 9 bits):
//   bits 31..16  coefficient value, when code and value bits fit in 9 bits
//   bits 15..8   zero run * 8 (value != 0), or the run/size symbol (value == 0)
//   bits 7..0    number of bits to consume (0 = code longer than 9 bits)
typedef struct {
    uint32_t fast[512];
    uint32_t limit[8];   // for code lengths 10..16: end of the codes, left-aligned to 16 bits
    int32_t offset[8];   // for code lengths 10..16: index into symbols[] minus the first code
    uint8_t symbols[256];
} jpeg420_huff_t;

// Dequantisation in zigzag order. `where` holds the byte offset into the
// coefficient block (bits 7..0, column-major) and flags that are OR-ed together
// while a block is decoded, telling the IDCT which parts are empty:
//   bits 8..15   column has a coefficient in rows 1..7
//   bits 16..23  column has a coefficient in rows 4..7
//   bits 24..30  columns 1..7 have a coefficient in row 0
//   bit 31       last coefficient reached
typedef struct {
    int32_t quant;
    uint32_t where;
} jpeg420_dq_t;

typedef struct {
    const jpeg420_dq_t *dq;
    const jpeg420_huff_t *dc, *ac;
    int32_t pred;  // previous DC value
} jpeg420_comp_t;

typedef struct {
    uint32_t bits;        // next bits, left-aligned
    int32_t left;         // number of valid bits - 16 (>= 0 between symbols)
    const uint16_t *src;  // next 16 bits, big-endian
} jpeg420_bits_t;

typedef struct {
    // --- used by jpeg420_m0.S -------------------------------------------------
    jpeg420_bits_t in;
    // --- C only ---------------------------------------------------------------
    const uint16_t *end;
    jpeg420_comp_t comp[3];
    int width, height, restart;
    int mcu;  // width and height of an MCU: 16 for 4:2:0, 8 for 4:4:4
    jpeg420_format_t format;  // dithered or not, it is JPEG420_RGB888 here
    int32_t flip;             // DITHER_FLIP (see jpeg420.c), or 0 without dither
    int buf;  // which buffer in pixels[] is next
    int32_t coef[6][64];      // dequantised, column-major, all zero between MCUs
    int32_t work[64];         // between the two IDCT passes
    uint16_t cbcr[64][2];     // chroma samples * 8
    const uint8_t *rgb[64][3];   // per chroma sample: where Y starts in the R, G, B tables
    jpeg420_dq_t dq[3][64 + 16];  // 16 spare entries catch runs past the end
    jpeg420_huff_t huff[2][2];    // [DC, AC][table]
    uint8_t pixels[JPEG420_PIXEL_BYTES] __attribute__((aligned(4)));
} jpeg420_t;

typedef struct {
    // Visible columns [*lo, *hi] of the image rows y .. y+h-1; empty if *hi < *lo.
    // Blocks outside are parsed but not decoded into pixels.
    void (*span)(void *ctx, int y, int h, int *lo, int *hi);
    // `w` x `h` pixels at image position (x, y). The callback may modify them. It
    // must not return before the buffer after this one (of the JPEG420_BUFFERS,
    // also across images) is free to be written.
    void (*draw)(void *ctx, int x, int y, int w, int h, void *px);
    void *ctx;
} jpeg420_sink_t;

// Fill the shared colour tables. Call once before decoding.
void jpeg420_init(void);

// Decode a JPEG held in RAM. The data is modified in the process, and with
// damaged data up to 1.5 KB after its end may be read (but not written).
// Rows from max_h on are not decoded. When the last image had another number of
// bytes per pixel, all buffers must be free: they are divided up differently.
int jpeg420_decode(jpeg420_t *j, uint8_t *data, uint32_t len, int max_h, jpeg420_format_t format,
                   const jpeg420_sink_t *sink);
