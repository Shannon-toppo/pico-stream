// Host-side test of the JPEG path: the real jpeg_frame.c and jpeg420.c, with a
// fake LCD that copies a queued blit only when the decoder has to wait for it.
// That is the latest moment real DMA could still be reading the buffer, so any
// premature buffer reuse by the decoder shows up as corrupted pixels.
//
// Payloads are decoded alternately with decoder 0 and 1 (as the two cores do);
// a frame is complete when the next payload starts at or above the last one.
//
// With a third argument, that many randomly damaged copies of the payloads are
// decoded afterwards: the decoder may refuse them, but must stay in bounds.
//
// usage: test_jpeg <stream.bin from stream.py --save> <out.rgb565be> [damaged]
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "jpeg420.h"
#include "jpeg_frame.h"
#include "lcd.h"

static uint8_t fb[LCD_W * LCD_H * 2];
typedef struct {
    int owner;
    uint16_t x, y, w, h;
    const uint16_t *buf;
} blit_t;
static blit_t queue[16];
static unsigned queued, inflight[JPEG_FRAME_DECODERS];
static int current;  // the decoder ("core") that is running
static unsigned blits, hooks;
static unsigned long long pixels_sent;

static void on_block(void) { hooks++; }

static void send_oldest(void) {
    const blit_t b = queue[0];
    memmove(queue, queue + 1, --queued * sizeof queue[0]);
    inflight[b.owner]--;
    for (int r = 0; r < b.h; r++) {
        uint8_t *dst = fb + ((b.y + r) * LCD_W + b.x) * 2;
        const uint16_t *src = b.buf + r * b.w;
        for (int c = 0; c < b.w; c++) {
            dst[c * 2] = (uint8_t)(src[c] >> 8);
            dst[c * 2 + 1] = (uint8_t)(src[c] & 0xFF);
        }
    }
}

static void send_all(void) {
    while (queued) send_oldest();
}

void lcd_blit_wait(unsigned max_inflight) {
    while (inflight[current] > max_inflight) send_oldest();
}

void lcd_blit_finish(void) { lcd_blit_wait(0); }

void lcd_blit_start16(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint16_t *buf) {
    if (w == 0 || h == 0 || x + w > LCD_W || y + h > LCD_H) {
        fprintf(stderr, "blit out of bounds: %u,%u %ux%u\n", x, y, w, h);
        exit(1);
    }
    if (queued == sizeof queue / sizeof queue[0]) send_oldest();
    queue[queued++] = (blit_t){current, x, y, w, h, buf};
    inflight[current]++;
    blits++;
    pixels_sent += (unsigned long long)w * h;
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

int main(int argc, char **argv) {
    if (argc != 3 && argc != 4) {
        fprintf(stderr, "usage: %s stream.bin out.rgb565be [damaged]\n", argv[0]);
        return 2;
    }
    FILE *in = fopen(argv[1], "rb"), *out = fopen(argv[2], "wb");
    if (!in || !out) return 2;
    static uint8_t payload[1 << 20], sample[64][24 * 1024];
    uint32_t sample_len[64];
    unsigned samples = 0;
    jpeg_frame_init();
    unsigned frames = 0, payloads = 0, errors = 0;
    int last_y = -1;
    uint8_t hdr[12];
    memset(fb, 0, sizeof fb);
    while (fread(hdr, 1, 12, in) == 12) {
        if (memcmp(hdr, "PSJ1", 4) != 0) {
            fprintf(stderr, "not a JPEG stream\n");
            return 1;
        }
        int x = hdr[4] | hdr[5] << 8, y = hdr[6] | hdr[7] << 8;
        uint32_t len = hdr[8] | hdr[9] << 8 | hdr[10] << 16 | (uint32_t)hdr[11] << 24;
        if (len > sizeof payload || fread(payload, 1, len, in) != len) return 1;
        if (samples < 64 && len <= sizeof sample[0]) {
            memcpy(sample[samples], payload, len);
            sample_len[samples++] = len;
        }
        if (y <= last_y) {  // a new frame starts
            send_all();
            fwrite(fb, 1, sizeof fb, out);
            memset(fb, 0, sizeof fb);
            frames++;
        }
        last_y = y;
        unsigned before = blits, hooks_before = hooks;
        current = (int)(payloads & 1);
        int err = jpeg_frame_show(current, payload, len, x, y, on_block);
        if (inflight[current] >= JPEG420_BUFFERS) {
            fprintf(stderr, "payload %u: every pixel buffer still in use\n", payloads);
            return 1;
        }
        if (hooks - hooks_before < blits - before) {  // hook runs after every block
            fprintf(stderr, "payload %u: %u blits but %u hook calls\n", payloads, blits - before,
                    hooks - hooks_before);
            return 1;
        }
        if (err) errors++;
        if (payloads < 2) printf("payload %u at y=%d: %u blits\n", payloads, y, blits - before);
        payloads++;
    }
    if (payloads) {
        send_all();
        fwrite(fb, 1, sizeof fb, out);
        frames++;
    }
    printf("decoded %u payloads into %u frames, %u errors, %.1f%% of panel pixels sent\n",
           payloads, frames, errors, frames ? 100.0 * pixels_sent / ((double)frames * LCD_W * LCD_H) : 0.0);
    fclose(out);

    const int damaged = argc == 4 && samples ? atoi(argv[3]) : 0;
    int refused = 0;
    for (int i = 0; i < damaged; i++) {
        const unsigned k = rnd() % samples;
        memcpy(payload, sample[k], sample_len[k]);
        current = i & 1;
        if (jpeg_frame_show(current, payload, damage(payload, sample_len[k]), 0, i & 2 ? 128 : 0, NULL)) refused++;
    }
    if (damaged) printf("survived %d damaged payloads, %d of them refused\n", damaged, refused);
    return errors ? 1 : 0;
}
