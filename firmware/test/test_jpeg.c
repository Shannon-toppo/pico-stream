// Host-side test of the JPEG path: the real jpeg_frame.c + JPEGDEC, with a fake
// LCD that copies a blit only when the *next* blit starts (or on finish).
// That is the latest moment real DMA could still be reading the buffer, so any
// premature buffer reuse by the decoder shows up as corrupted pixels.
//
// Payloads are decoded alternately with decoder 0 and 1 (as the two cores do);
// a frame is complete when the next payload starts at or above the last one.
//
// usage: test_jpeg <stream.bin from stream.py --save> <out.rgb565be>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "jpeg_frame.h"
#include "lcd.h"

static uint8_t fb[LCD_W * LCD_H * 2];
static struct {
    bool active;
    bool is16;
    uint16_t x, y, w, h;
    const uint8_t *buf;
    const uint16_t *buf16;
} pending;
static unsigned blits, hooks;
static unsigned long long pixels_sent;

static void on_block(void) { hooks++; }

void lcd_init(void) {}
bool lcd_busy(void) { return pending.active; }

void lcd_blit_finish(void) {
    if (!pending.active) return;
    if (pending.is16) {
        for (int r = 0; r < pending.h; r++) {
            uint8_t *dst = fb + ((pending.y + r) * LCD_W + pending.x) * 2;
            const uint16_t *src = pending.buf16 + r * pending.w;
            for (int c = 0; c < pending.w; c++) {
                uint16_t v = src[c];
                dst[c * 2] = (uint8_t)(v >> 8);
                dst[c * 2 + 1] = (uint8_t)(v & 0xFF);
            }
        }
    } else {
        for (int r = 0; r < pending.h; r++)
            memcpy(fb + ((pending.y + r) * LCD_W + pending.x) * 2, pending.buf + r * pending.w * 2,
                   pending.w * 2);
    }
    pending.active = false;
}

void lcd_blit_start(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t *buf) {
    lcd_blit_finish();
    if (x + w > LCD_W || y + h > LCD_H) {
        fprintf(stderr, "blit out of bounds: %u,%u %ux%u\n", x, y, w, h);
        exit(1);
    }
    pending.active = true;
    pending.is16 = false;
    pending.x = x, pending.y = y, pending.w = w, pending.h = h, pending.buf = buf;
    blits++;
    pixels_sent += (unsigned long long)w * h;
}

void lcd_blit_start16(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint16_t *buf) {
    lcd_blit_finish();
    if (x + w > LCD_W || y + h > LCD_H) {
        fprintf(stderr, "blit out of bounds: %u,%u %ux%u\n", x, y, w, h);
        exit(1);
    }
    pending.active = true;
    pending.is16 = true;
    pending.x = x, pending.y = y, pending.w = w, pending.h = h, pending.buf16 = buf;
    blits++;
    pixels_sent += (unsigned long long)w * h;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s stream.bin out.rgb565be\n", argv[0]);
        return 2;
    }
    FILE *in = fopen(argv[1], "rb"), *out = fopen(argv[2], "wb");
    if (!in || !out) return 2;
    static uint8_t payload[1 << 20];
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
        if (y <= last_y) {  // a new frame starts
            fwrite(fb, 1, sizeof fb, out);
            memset(fb, 0, sizeof fb);
            frames++;
        }
        last_y = y;
        unsigned before = blits, hooks_before = hooks;
        int err = jpeg_frame_show((int)(payloads & 1), payload, len, x, y, on_block);
        if (pending.active) {
            fprintf(stderr, "payload %u: blit still pending after jpeg_frame_show\n", payloads);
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
        fwrite(fb, 1, sizeof fb, out);
        frames++;
    }
    printf("decoded %u payloads into %u frames, %u errors, %.1f%% of panel pixels sent\n",
           payloads, frames, errors, frames ? 100.0 * pixels_sent / ((double)frames * LCD_W * LCD_H) : 0.0);
    fclose(out);
    return errors ? 1 : 0;
}
