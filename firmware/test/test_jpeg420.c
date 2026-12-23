// Host-side test of the JPEG decoder (portable C version of its inner loops):
//   gcc -O2 -fwrapv -I../src test_jpeg420.c ../src/jpeg420.c -lm -o test_jpeg420
//
// JPEGs come from jpeg_maker.h. The expected pixels are computed from the same
// coefficients with a double-precision IDCT and compared with the decoder's.
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "jpeg420.h"
#include "jpeg_maker.h"

#define CHECK(cond, ...)                                         \
    do {                                                         \
        if (!(cond)) {                                           \
            printf("FAILED %s:%d: ", __func__, __LINE__);        \
            printf(__VA_ARGS__);                                 \
            printf("\n");                                        \
            exit(1);                                             \
        }                                                        \
    } while (0)

#define MAX 256
// Damaged data may be read a little past its end (see jpeg420_decode()).
static uint8_t jpg[1024 * 1024 + 2048] __attribute__((aligned(4)));
static jpeg420_t dec;

// ------------------------------------------------------------ expected pixels

static double basis[64][64];  // [zigzag index][pixel]
static double want[MAX][MAX][3];

static void init_basis(void) {
    static const uint8_t zz[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
                                   12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
                                   35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
                                   58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
    const double pi = acos(-1);
    for (int k = 0; k < 64; k++)
        for (int p = 0; p < 64; p++) {
            const int v = zz[k] / 8, u = zz[k] % 8;
            basis[k][p] = (u ? 1 : sqrt(0.5)) * (v ? 1 : sqrt(0.5)) / 4 * cos((2 * (p % 8) + 1) * u * pi / 16) *
                          cos((2 * (p / 8) + 1) * v * pi / 16);
        }
}

static int mcu;  // MCU size of the images under test: 16 for 4:2:0, 8 for 4:4:4

static jpeg420_format_t format;  // the one under test

static double clamp(double v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

// What the dither adds to the brightness of a pixel: thresholds an equal quarter
// of a panel level (4 of 255) apart, neighbours on opposite sides of the middle.
static double dither(int x, int y) {
    static const double add[2][2] = {{-1.5, 1.5}, {0.5, -0.5}};
    return format == JPEG420_RGB888_DITHERED ? add[y & 1][x & 1] : 0;
}

static void expect_mcu(void *ctx, int mx, int my, const int16_t level[6][64]) {
    (void)ctx;
    const int luma = mcu == 8 ? 1 : 4, share = mcu / 8;
    double s[6][64];
    for (int b = 0; b < luma + 2; b++)
        for (int p = 0; p < 64; p++) {
            double v = 128;
            for (int k = 0; k < 64; k++)
                if (level[b][k]) v += level[b][k] * jm_quant(b >= luma, k) * basis[k][p];
            s[b][p] = clamp(b < luma ? v + dither(p % 8, p / 8) : v);
        }
    for (int y = 0; y < mcu; y++)
        for (int x = 0; x < mcu; x++) {
            const int c = y / share * 8 + x / share;
            const double Y = s[y / 8 * 2 + x / 8][y % 8 * 8 + x % 8];
            const double cb = s[luma][c] - 128, cr = s[luma + 1][c] - 128;
            double *o = want[my * mcu + y][mx * mcu + x];
            o[0] = clamp(Y + 1.402 * cr);
            o[1] = clamp(Y - 0.344136 * cb - 0.714136 * cr);
            o[2] = clamp(Y + 1.772 * cb);
        }
}

// ------------------------------------------------------------ decoder's side

static uint32_t got[MAX][MAX];   // RGB565 or 0xRRGGBB
static uint8_t drawn[MAX][MAX];
static int span_lo, span_hi, draws;
static const uint8_t *recent[8];

static void span(void *ctx, int y, int h, int *lo, int *hi) {
    CHECK(ctx == got && h == mcu && y % h == 0, "span(%d, %d)", y, h);
    *lo = span_lo;
    *hi = span_hi;
}

static void draw(void *ctx, int x, int y, int w, int h, void *px) {
    const uint8_t *const p8 = px;
    const uint16_t *const p16 = px;
    const int size = w * h * JPEG420_BYTES_PER_PIXEL(format), others = JPEG420_BUFFERS(format) - 1;
    CHECK(ctx == got, "context");
    CHECK(h == mcu && x % h == 0 && y % h == 0 && w > 0 && w % h == 0 && w * h <= JPEG420_RUN_MCUS(format) * 256,
          "run %d,%d %dx%d", x, y, w, h);
    CHECK(x >= 0 && x + w <= MAX && y >= 0 && y + h <= MAX, "run %d,%d %dx%d is outside", x, y, w, h);
    CHECK(p8 >= dec.pixels && p8 + size <= dec.pixels + sizeof dec.pixels, "pixels outside the buffers");
    for (int i = 0; i < others && i < draws; i++) {
        const uint8_t *q = recent[(draws - 1 - i) % 8];
        CHECK(p8 + size <= q || q + size <= p8, "buffer overlaps the one used %d runs ago", i + 1);
    }
    recent[draws++ % 8] = p8;
    for (int i = 0; i < w * h; i++) {
        got[y + i / w][x + i % w] =
            format == JPEG420_RGB565 ? p16[i] : (uint32_t)(p8[i * 3] << 16 | p8[i * 3 + 1] << 8 | p8[i * 3 + 2]);
        drawn[y + i / w][x + i % w]++;
    }
    memset(px, 0x55, (size_t)size);  // the callback may do that
}

static int decode_at(uint8_t *data, uint32_t len, int max_h) {
    const jpeg420_sink_t sink = {span, draw, got};
    memset(got, 0, sizeof got);
    memset(drawn, 0, sizeof drawn);
    static int bytes;
    if (bytes != JPEG420_BYTES_PER_PIXEL(format)) draws = 0;  // buffers of another size
    bytes = JPEG420_BYTES_PER_PIXEL(format);
    return jpeg420_decode(&dec, data, len, max_h, format, &sink);
}

static int decode(uint32_t len, int max_h) { return decode_at(jpg, len, max_h); }

static uint32_t make(const jm_spec_t *s, jm_mcu_fn fn) {
    const uint32_t len = jm_make(s, jpg, sizeof jpg - 2048, fn, NULL);
    CHECK(len <= sizeof jpg - 2048, "test image too large");
    return len;
}

// ------------------------------------------------------------ tests

// Distance of a pixel from the exact colour, beyond the rounding to its number of bits.
static double pixel_error(uint32_t p, const double *w) {
    const double lo5[3] = {(p >> 11) * 8, (p >> 5 & 63) * 4, (p & 31) * 8}, step5[3] = {8, 4, 8};
    // RGB888 is rounded to the nearest of the panel's 64 levels.
    const double level = 255.0 / 63, half = level / 2;
    const double lo6[3] = {(p >> 18) * level - half, (p >> 10 & 63) * level - half, (p >> 2 & 63) * level - half};
    const double step6[3] = {level, level, level};
    const double *lo = format == JPEG420_RGB565 ? lo5 : lo6, *step = format == JPEG420_RGB565 ? step5 : step6;
    double e = 0;
    for (int c = 0; c < 3; c++) {
        e = fmax(e, lo[c] - w[c]);
        e = fmax(e, w[c] - (lo[c] + step[c]));
    }
    return e;
}

static void test_pixels(void) {
    static const struct {
        int w, h;
    } sizes[] = {{240, 128}, {240, 112}, {16, 16}, {1, 1}, {200, 100}, {17, 33}, {240, 240}};
    static const int restarts[] = {0, 1, 4, 15, 100};
    static const char *const names[] = {"flat", "sparse", "single", "dense", "mixed"};
    int images = 0;
    double bias[3] = {0}, pixels = 0;
    span_lo = 0, span_hi = MAX - 1;
    for (int style = 0; style < JM_EXTREME; style++) {
        double worst = 0, sum = 0, n = 0;
        for (unsigned z = 0; z < sizeof sizes / sizeof sizes[0]; z++)
            for (int t = 0; t < JM_TABLES; t++)
                for (unsigned r = 0; r < sizeof restarts / sizeof restarts[0]; r++) {
                    const jm_spec_t s = {sizes[z].w, sizes[z].h, restarts[r], (jm_style_t)style, (jm_tables_t)t,
                                         (uint32_t)(++images), mcu};
                    const int err = decode(make(&s, expect_mcu), MAX);
                    CHECK(err == JPEG420_OK, "%dx%d %s tables %d restart %d: error %d", s.width, s.height,
                          names[style], t, s.restart, err);
                    for (int y = 0; y < MAX; y++)
                        for (int x = 0; x < MAX; x++) {
                            const bool inside = x < (s.width + mcu - 1) / mcu * mcu && y < (s.height + mcu - 1) / mcu * mcu;
                            CHECK(drawn[y][x] == inside, "%dx%d: pixel %d,%d drawn %d times", s.width, s.height, x,
                                  y, drawn[y][x]);
                            if (!inside) continue;
                            const double e = pixel_error(got[y][x], want[y][x]);
                            worst = fmax(worst, e);
                            sum += e;
                            n++;
                            for (int c = 0; c < 3 && format != JPEG420_RGB565; c++)
                                bias[c] += (got[y][x] >> (18 - 8 * c) & 63) * 255.0 / 63 - want[y][x][c];
                        }
                }
        printf("  %-6s blocks: error %.2f average, %.1f worst (of 255)\n", names[style], sum / n, worst);
        // The IDCT's multipliers have 8 fraction bits. For RGB565, Y and the chroma
        // offsets are rounded to whole numbers as well, for RGB888 only to quarters.
        const bool fine = format != JPEG420_RGB565;
        CHECK(worst <= (fine ? 2 : 4) && sum / n <= (fine ? 0.11 : 0.3), "%s blocks are not accurate enough",
              names[style]);
        pixels += n;
    }
    if (format != JPEG420_RGB565) {  // RGB565 is cut off, not rounded
        printf("  average colour is off by %.2f %.2f %.2f\n", bias[0] / pixels, bias[1] / pixels, bias[2] / pixels);
        for (int c = 0; c < 3; c++) CHECK(fabs(bias[c] / pixels) <= 0.2, "channel %d is too bright or too dark", c);
    }
    printf("pixels: %d images OK\n", images);
}

// Only blocks that touch the visible columns are drawn, and they come out the same.
static void test_visible_columns(void) {
    static uint32_t full[MAX][MAX];
    const jm_spec_t s = {240, 128, 0, JM_MIXED, JM_STANDARD, 77, mcu};
    span_lo = 0, span_hi = MAX - 1;
    CHECK(decode(make(&s, NULL), MAX) == JPEG420_OK, "full image");
    memcpy(full, got, sizeof full);
    uint32_t rng = 5;
    for (int i = 0; i < 300; i++) {
        span_lo = jm_range(&rng, 0, 239);
        span_hi = i % 10 ? jm_range(&rng, 0, 239) : -1;  // sometimes nothing at all
        const uint32_t len = make(&s, NULL);
        CHECK(decode(len, MAX) == JPEG420_OK, "columns %d..%d", span_lo, span_hi);
        for (int y = 0; y < 128; y++)
            for (int x = 0; x < 240; x++) {
                const bool visible = span_lo <= span_hi && x / mcu >= span_lo / mcu && x / mcu <= span_hi / mcu;
                CHECK(drawn[y][x] == visible, "columns %d..%d: pixel %d,%d", span_lo, span_hi, x, y);
                if (visible) CHECK(got[y][x] == full[y][x], "columns %d..%d: pixel %d,%d differs", span_lo, span_hi, x, y);
            }
    }
    printf("visible columns: OK\n");
}

// Rows from max_h on are not decoded, not even if their data is missing.
static void test_max_height(void) {
    const jm_spec_t s = {240, 128, 0, JM_SPARSE, JM_STANDARD, 9, mcu};
    span_lo = 0, span_hi = MAX - 1;
    for (int h = 1; h <= 144; h += 13) {
        CHECK(decode(make(&s, NULL), h) == JPEG420_OK, "height %d", h);
        for (int y = 0; y < MAX; y++) CHECK(drawn[y][0] == (y < 128 && y / mcu * mcu < h), "height %d, row %d", h, y);
    }
    printf("height limit: OK\n");
}

// The payload can start anywhere in memory, and so can the picture data in it.
// The decoder has to move the data to an even address: the Cortex-M0+ faults on
// others, a PC does not, so look at the address itself.
static void test_alignment(void) {
    static uint32_t first[MAX][MAX];
    const jm_spec_t s = {240, 64, 7, JM_MIXED, JM_STANDARD, 21, mcu};
    span_lo = 0, span_hi = MAX - 1;
    for (int shift = 0; shift < 4; shift++) {
        const uint32_t len = make(&s, NULL);
        memmove(jpg + shift, jpg, len);
        CHECK(decode_at(jpg + shift, len, MAX) == JPEG420_OK, "offset %d", shift);
        CHECK((uintptr_t)dec.in.src % 2 == 0, "offset %d: data is read from an odd address", shift);
        if (shift == 0) memcpy(first, got, sizeof first);
        CHECK(memcmp(first, got, sizeof first) == 0, "offset %d gives another picture", shift);
    }
    printf("alignment: OK\n");
}

static uint32_t find_marker(uint32_t len, uint8_t marker) {
    for (uint32_t i = 2; i + 4 <= len; i += 2 + (uint32_t)(jpg[i + 2] << 8 | jpg[i + 3]))
        if (jpg[i + 1] == marker) return i;
    CHECK(false, "no marker %02X", marker);
    return 0;
}

static void test_refused(void) {
    const jm_spec_t s = {64, 32, 0, JM_SPARSE, JM_STANDARD, 3, mcu};
    span_lo = 0, span_hi = MAX - 1;
#define REFUSED(want_err, what, ...)                                            \
    do {                                                                        \
        const uint32_t len = make(&s, NULL), sof = find_marker(len, 0xC0);      \
        (void)sof;                                                              \
        __VA_ARGS__;                                                            \
        const int err = decode(len, MAX);                                       \
        CHECK(err == want_err, "%s: error %d instead of %d", what, err, want_err); \
        CHECK(!drawn[0][0], "%s: something was drawn", what);                   \
    } while (0)
    REFUSED(JPEG420_ERR_UNSUPPORTED, "progressive", jpg[sof + 1] = 0xC2);
    if (format == JPEG420_RGB565) REFUSED(JPEG420_ERR_UNSUPPORTED, "4:4:4", jpg[sof + 11] = 0x11);
    REFUSED(JPEG420_ERR_UNSUPPORTED, "4:2:2", jpg[sof + 11] = 0x21);
    REFUSED(JPEG420_ERR_UNSUPPORTED, "large chroma", jpg[sof + 14] = 0x22);
    REFUSED(JPEG420_ERR_UNSUPPORTED, "grayscale", jpg[sof + 9] = 1);
    REFUSED(JPEG420_ERR_UNSUPPORTED, "12-bit samples", jpg[sof + 4] = 12);
    REFUSED(JPEG420_ERR_UNSUPPORTED, "16-bit quantisers", jpg[find_marker(len, 0xDB) + 4] = 0x10);
    REFUSED(JPEG420_ERR_FORMAT, "no width", jpg[sof + 7] = jpg[sof + 8] = 0);
    REFUSED(JPEG420_ERR_FORMAT, "no Huffman table", jpg[find_marker(len, 0xC4) + 1] = 0xFE);
    REFUSED(JPEG420_ERR_FORMAT, "too many short codes", jpg[find_marker(len, 0xC4) + 5] = 3);
    REFUSED(JPEG420_ERR_FORMAT, "not a JPEG", jpg[0] = 'X');

    // Cut off anywhere in the headers.
    const uint32_t headers = find_marker(make(&s, NULL), 0xDA) + 14;
    for (uint32_t n = 0; n < headers; n++) {
        make(&s, NULL);
        CHECK(decode(n, MAX) != JPEG420_OK && !drawn[0][0], "headers cut after %u bytes", (unsigned)n);
    }
    // Most of the picture is missing.
    const jm_spec_t big = {240, 128, 0, JM_DENSE, JM_STANDARD, 4, mcu};
    const uint32_t len = make(&big, NULL);
    memset(jpg + len / 4, 0, sizeof jpg - len / 4);
    CHECK(decode(len / 4, MAX) == JPEG420_ERR_DATA, "truncated picture was accepted");
    printf("refused input: OK\n");
}

// Whatever arrives, the decoder has to come back and to keep its promises to
// the sink (checked in draw()). Afterwards it must still decode a good image.
static void test_damaged(int runs) {
    static uint32_t good[MAX][MAX];
    const jm_spec_t check = {240, 128, 15, JM_MIXED, JM_STANDARD, 123, mcu};
    uint32_t rng = 4242;
    int refused = 0;
    span_lo = 0, span_hi = MAX - 1;
    CHECK(decode(make(&check, NULL), MAX) == JPEG420_OK, "reference");
    memcpy(good, got, sizeof good);
    for (int i = 0; i < runs; i++) {
        const jm_spec_t s = {16 * jm_range(&rng, 1, 15), 16 * jm_range(&rng, 1, 8), jm_range(&rng, 0, 20),
                             (jm_style_t)jm_range(&rng, 0, JM_STYLES - 1), (jm_tables_t)jm_range(&rng, 0, JM_TABLES - 1),
                             jm_rand(&rng), mcu};
        uint32_t len = make(&s, NULL);
        len = jm_damage(&rng, jpg, len);
        for (int k = 0; k < 2048; k++) jpg[len + (uint32_t)k] = (uint8_t)jm_rand(&rng);
        if (decode(len, 240) != JPEG420_OK) refused++;
        if (i % 50 == 0) {
            CHECK(decode(make(&check, NULL), MAX) == JPEG420_OK, "good image after damaged ones");
            CHECK(memcmp(good, got, sizeof good) == 0, "good image looks different after damaged ones");
        }
    }
    printf("damaged input: %d images, %d refused, OK\n", runs, refused);
}

int main(int argc, char **argv) {
    init_basis();
    jpeg420_init();
    static const struct {
        const char *name;
        int mcu;
        jpeg420_format_t format;
    } kinds[] = {
        {"4:2:0 to RGB565", 16, JPEG420_RGB565},
        {"4:2:0 to RGB888, dithered", 16, JPEG420_RGB888_DITHERED},
        {"4:2:0 to RGB888", 16, JPEG420_RGB888},  // the dither has to be off again
        {"4:4:4 to RGB888, dithered", 8, JPEG420_RGB888_DITHERED},
        {"4:4:4 to RGB888", 8, JPEG420_RGB888},
    };
    for (unsigned k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
        format = kinds[k].format;
        mcu = kinds[k].mcu;
        printf("--- %s\n", kinds[k].name);
        test_pixels();
        test_visible_columns();
        test_max_height();
        test_alignment();
        test_refused();
        test_damaged(argc > 1 ? atoi(argv[1]) : 3000);
    }
    printf("jpeg420 tests: OK\n");
    return 0;
}
