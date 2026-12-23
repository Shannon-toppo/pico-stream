// Host-side test of the JPEG path: the real jpeg_frame.c and jpeg420.c, with a
// fake LCD that copies a queued blit only when the decoder has to wait for it.
// That is the latest moment real DMA could still be reading the buffer, so any
// premature buffer reuse by the decoder shows up as corrupted pixels.
//
// Every finished frame is compared with the same JPEGs decoded without any
// trimming: all pixels inside the round panel have to be there and be equal.
// (Whether the decoder itself is right is tested in test_jpeg420.c.)
//
// Payloads are decoded alternately with decoder 0 and 1 (as the two cores do);
// a frame is complete when the next payload starts at or above the last one.
//
// The first payloads are then shown again, all with one decoder and with the
// colour depth and the dither changing from payload to payload (4:4:4 has only one
// depth: it must be refused with 16 bits). With a third argument, that many randomly damaged copies of the payloads are
// decoded afterwards: the decoder may refuse them, but must stay in bounds.
//
// The frames are written as 240x240 RGB, 8 bits each (ffmpeg: rawvideo, rgb24).
// usage: test_jpeg <stream.bin from stream.py --save> <out.rgb24> [damaged]
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "jpeg420.h"
#include "jpeg_frame.h"
#include "lcd.h"

typedef struct {
    uint8_t px[LCD_H][LCD_W][3];
} image_t;
static image_t fb;  // what the panel shows

typedef struct {
    int owner;
    uint16_t x, y, w, h;
    jpeg420_format_t format;
    const void *buf;
} blit_t;
static blit_t queue[16];
static unsigned queued, inflight[JPEG_FRAME_DECODERS];
static int current;  // the decoder ("core") that is running
static unsigned blits, hooks;
static unsigned long long pixels_sent;

static void on_block(void) { hooks++; }

// Pixel i of a buffer, reduced to what reaches the panel's 18-bit memory.
static void get_pixel(uint8_t rgb[3], jpeg420_format_t format, const void *buf, int i) {
    if (format == JPEG420_RGB565) {
        const uint16_t p = ((const uint16_t *)buf)[i];
        rgb[0] = (uint8_t)(p >> 11 << 3), rgb[1] = (uint8_t)(p >> 5 << 2), rgb[2] = (uint8_t)(p << 3);
    } else {
        for (int c = 0; c < 3; c++) rgb[c] = ((const uint8_t *)buf)[i * 3 + c] & 0xFC;
    }
}

static void send_oldest(void) {
    const blit_t b = queue[0];
    memmove(queue, queue + 1, --queued * sizeof queue[0]);
    inflight[b.owner]--;
    for (int i = 0; i < b.w * b.h; i++) get_pixel(fb.px[b.y + i / b.w][b.x + i % b.w], b.format, b.buf, i);
}

static void send_all(void) {
    while (queued) send_oldest();
}

void lcd_blit_wait(unsigned max_inflight) {
    while (inflight[current] > max_inflight) send_oldest();
}

void lcd_blit_finish(void) { lcd_blit_wait(0); }

static void enqueue(uint16_t x, uint16_t y, uint16_t w, uint16_t h, jpeg420_format_t format, const void *buf) {
    if (w == 0 || h == 0 || x + w > LCD_W || y + h > LCD_H) {
        fprintf(stderr, "blit out of bounds: %u,%u %ux%u\n", x, y, w, h);
        exit(1);
    }
    if (queued == sizeof queue / sizeof queue[0]) send_oldest();
    queue[queued++] = (blit_t){current, x, y, w, h, format, buf};
    inflight[current]++;
    blits++;
    pixels_sent += (unsigned long long)w * h;
}

void lcd_blit_start16(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint16_t *buf) {
    enqueue(x, y, w, h, JPEG420_RGB565, buf);
}

void lcd_blit_start888(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t *buf) {
    enqueue(x, y, w, h, JPEG420_RGB888, buf);
}

// What the panel should show: the whole image, straight from the decoder.
static image_t plain;
static int plain_y;
static jpeg420_format_t plain_format;

static void plain_span(void *ctx, int y, int h, int *lo, int *hi) {
    (void)ctx, (void)y, (void)h;
    *lo = 0;
    *hi = LCD_W - 1;
}

static void plain_draw(void *ctx, int x, int y, int w, int h, void *px) {
    (void)ctx;
    for (int i = 0; i < w * h && plain_y + y + i / w < LCD_H; i++)
        get_pixel(plain.px[plain_y + y + i / w][x + i % w], plain_format, px, i);
}

static bool frame_is_right(unsigned frame) {
    for (int y = 0; y < LCD_H; y++)
        for (int x = 0; x < LCD_W; x++) {
            const int dx = 2 * x - (LCD_W - 1), dy = 2 * y - (LCD_H - 1);
            const uint8_t *a = fb.px[y][x], *b = plain.px[y][x];
            if (LCD_ROUND && dx * dx + dy * dy > LCD_W * LCD_W) continue;
            if (memcmp(a, b, 3) == 0) continue;
            fprintf(stderr, "frame %u: pixel %d,%d is %02X%02X%02X instead of %02X%02X%02X\n", frame, x, y, a[0],
                    a[1], a[2], b[0], b[1], b[2]);
            return false;
        }
    return true;
}

static uint32_t rng = 88172645u;
static uint32_t rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

// Flip bits, overwrite a header byte, cut the end off, or replace it by noise.
static uint32_t damage(uint8_t *d, uint32_t len) {
    switch (rnd() % 4) {
    case 0:
        for (int i = 0; i < 4; i++) d[rnd() % len] ^= (uint8_t)(1u << rnd() % 8);
        return len;
    case 1:
        d[rnd() % (len < 600 ? len : 600)] = (uint8_t)rnd();
        return len;
    case 2:
        return rnd() % len;
    default:
        for (uint32_t i = rnd() % len; i < len; i++) d[i] = (uint8_t)rnd();
        return len;
    }
}

static bool is_444(const uint8_t *d, uint32_t len) {
    for (uint32_t i = 2; i + 12 < len; i += 2 + (uint32_t)(d[i + 2] << 8 | d[i + 3]))
        if (d[i + 1] == 0xC0) return d[i + 11] == 0x11;
    return false;
}

#define PAYLOAD_MAX (1 << 20)
static unsigned frames, payloads, errors;
static int last_y = -1;
static FILE *out;
static bool one_decoder;

static void end_frame(void) {
    send_all();
    if (!frame_is_right(frames)) exit(1);
    if (out) fwrite(&fb, sizeof fb, 1, out);
    memset(&fb, 0, sizeof fb);
    frames++;
    last_y = -1;
}

// Show one payload as the firmware does, and note what should come out.
static void show(uint8_t *payload, uint32_t len, int x, int y, jpeg420_format_t format) {
    static uint8_t copy[PAYLOAD_MAX];
    static jpeg420_t plain_decoder;
    static const jpeg420_sink_t plain_sink = {plain_span, plain_draw, NULL};
    if (y <= last_y) end_frame();
    last_y = y;
    memcpy(copy, payload, len);
    plain_y = y;
    plain_format = format;
    jpeg420_decode(&plain_decoder, copy, len, LCD_H - y, plain_format, &plain_sink);

    const unsigned before = blits, hooks_before = hooks;
    current = one_decoder ? 0 : (int)(payloads & 1);
    if (jpeg_frame_show(current, payload, len, x, y, format != JPEG420_RGB565, format == JPEG420_RGB888_DITHERED,
                        on_block))
        errors++;
    if (inflight[current] >= (unsigned)JPEG420_BUFFERS(plain_format)) {
        fprintf(stderr, "payload %u: every pixel buffer still in use\n", payloads);
        exit(1);
    }
    if (hooks - hooks_before < blits - before) {  // hook runs after every block
        fprintf(stderr, "payload %u: %u blits but %u hook calls\n", payloads, blits - before, hooks - hooks_before);
        exit(1);
    }
    if (payloads < 2) printf("payload %u at y=%d: %u blits\n", payloads, y, blits - before);
    payloads++;
}

int main(int argc, char **argv) {
    if (argc != 3 && argc != 4) {
        fprintf(stderr, "usage: %s stream.bin out.rgb24 [damaged]\n", argv[0]);
        return 2;
    }
    FILE *in = fopen(argv[1], "rb");
    out = fopen(argv[2], "wb");
    if (!in || !out) return 2;
    static uint8_t payload[PAYLOAD_MAX], sample[64][24 * 1024];
    uint32_t sample_len[64];
    int sample_y[64];
    unsigned samples = 0;
    jpeg_frame_init();
    uint8_t hdr[12];
    while (fread(hdr, 1, 12, in) == 12) {
        if (memcmp(hdr, "PSJ", 3) != 0 || hdr[3] < '1' || hdr[3] > '3') {
            fprintf(stderr, "not a JPEG stream\n");
            return 1;
        }
        const int x = hdr[4] | hdr[5] << 8, y = hdr[6] | hdr[7] << 8;
        const uint32_t len = hdr[8] | hdr[9] << 8 | hdr[10] << 16 | (uint32_t)hdr[11] << 24;
        if (len > sizeof payload || fread(payload, 1, len, in) != len) return 1;
        if (samples < 64 && len <= sizeof sample[0]) {
            memcpy(sample[samples], payload, len);
            sample_y[samples] = y;
            sample_len[samples++] = len;
        }
        static const jpeg420_format_t formats[] = {JPEG420_RGB565, JPEG420_RGB888, JPEG420_RGB888_DITHERED};
        show(payload, len, x, y, formats[hdr[3] - '1']);
    }
    if (payloads) end_frame();
    printf("decoded %u payloads into %u frames, %u errors, %.1f%% of panel pixels sent\n", payloads, frames, errors,
           frames ? 100.0 * pixels_sent / ((double)frames * LCD_W * LCD_H) : 0.0);
    fclose(out);
    out = NULL;

    one_decoder = true;  // so blits of the other depth are still on their way
    for (unsigned i = 0; i < samples; i++) {
        memcpy(payload, sample[i], sample_len[i]);
        const bool only_deep = is_444(payload, sample_len[i]);
        if (only_deep && !jpeg_frame_show(0, payload, sample_len[i], 0, sample_y[i], false, false, NULL)) {
            fprintf(stderr, "4:4:4 with 16 bits per pixel was not refused\n");
            return 1;
        }
        memcpy(payload, sample[i], sample_len[i]);
        show(payload, sample_len[i], 0, sample_y[i],
             i % 3 == 0 && !only_deep ? JPEG420_RGB565 : i % 3 == 1 ? JPEG420_RGB888 : JPEG420_RGB888_DITHERED);
    }
    if (samples) end_frame();
    printf("changing colour depth: OK\n");

    const int damaged = argc == 4 && samples ? atoi(argv[3]) : 0;
    int refused = 0;
    for (int i = 0; i < damaged; i++) {
        const unsigned k = rnd() % samples;
        memcpy(payload, sample[k], sample_len[k]);
        current = i & 1;
        const uint32_t len = damage(payload, sample_len[k]);
        if (jpeg_frame_show(current, payload, len, 0, i & 2 ? 128 : 0, rnd() % 4 == 0, rnd() % 2 == 0, NULL)) refused++;
    }
    if (damaged) printf("survived %d damaged payloads, %d of them refused\n", damaged, refused);
    return errors ? 1 : 0;
}
