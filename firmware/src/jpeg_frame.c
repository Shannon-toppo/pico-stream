#include "jpeg_frame.h"

#include "config.h"
#include "jpeg420.h"
#include "lcd.h"

typedef struct {
    int x, y;  // where the image goes on the panel
    jpeg420_format_t format;
    void (*on_block)(void);
} target_t;

static jpeg420_t decoder[JPEG_FRAME_DECODERS];
static jpeg420_format_t last_format[JPEG_FRAME_DECODERS];

// Visible columns of each panel row: span_lo[y]..span_hi[y] (empty if hi < lo).
static int16_t span_lo[LCD_H], span_hi[LCD_H];

void jpeg_frame_init(void) {
    jpeg420_init();
    for (int y = 0; y < LCD_H; y++) {
        span_lo[y] = LCD_W;
        span_hi[y] = -1;
        for (int x = 0; x < LCD_W; x++) {
#if LCD_ROUND
            // Pixel centre inside the inscribed circle (integer form of
            // (x - c)^2 + (y - c)^2 <= r^2 with c = (W-1)/2, r = W/2).
            const int dx = 2 * x - (LCD_W - 1), dy = 2 * y - (LCD_H - 1);
            if (dx * dx + dy * dy > LCD_W * LCD_W) continue;
#endif
            if (span_lo[y] > x) span_lo[y] = (int16_t)x;
            span_hi[y] = (int16_t)x;
        }
    }
}

// Widest visible span of the panel rows y .. y+h-1.
static void visible(int y, int h, int *lo, int *hi) {
    *lo = LCD_W;
    *hi = -1;
    for (int r = y < 0 ? 0 : y; r < y + h && r < LCD_H; r++) {
        if (span_lo[r] < *lo) *lo = span_lo[r];
        if (span_hi[r] > *hi) *hi = span_hi[r];
    }
}

static void block_span(void *ctx, int y, int h, int *lo, int *hi) {
    const target_t *t = ctx;
    visible(t->y + y, h, lo, hi);
    *lo -= t->x;
    *hi -= t->x;
    if (*lo < 0) *lo = 0;
}

// Send a run of decoded blocks, trimmed to the columns that are visible on the
// (round) panel. The decoder uses its buffers in turn, so it can go on while the
// last few are being sent.
static void draw_block(void *ctx, int x, int y, int pitch, int rows, void *px) {
    const target_t *t = ctx;
    x += t->x;
    y += t->y;
    const int h = y + rows > LCD_H ? LCD_H - y : rows;
    int lo, hi;
    visible(y, h, &lo, &hi);
    if (lo < x) lo = x;
    if (hi > x + pitch - 1) hi = x + pitch - 1;
    // Keep pixel pairs together, so the rows below can be moved word by word (or
    // in three halfwords for 3-byte pixels).
    lo -= (lo - x) & 1;
    const int w = (hi - lo + 2) & ~1;
    if (w > 0 && h > 0) {
        // Where the rows are wider than what is visible, close the gaps between
        // them. Every pixel moves towards the start of the buffer, so ascending
        // order is safe.
        if (t->format == JPEG420_RGB888) {
            if (w < pitch) {
                const uint16_t *src = (const uint16_t *)px + (lo - x) / 2 * 3;
                uint16_t *dst = px;
                for (int r = 0; r < h; r++, src += (pitch - w) / 2 * 3)
                    for (int i = 0; i < w / 2 * 3; i++) *dst++ = *src++;
            }
            lcd_blit_start888((uint16_t)lo, (uint16_t)y, (uint16_t)w, (uint16_t)h, px);
        } else {
            if (w < pitch) {
                const uint32_t *src = (const uint32_t *)px + (lo - x) / 2;
                uint32_t *dst = px;
                for (int r = 0; r < h; r++, src += (pitch - w) / 2)
                    for (int i = 0; i < w / 2; i++) *dst++ = *src++;
            }
            lcd_blit_start16((uint16_t)lo, (uint16_t)y, (uint16_t)w, (uint16_t)h, px);
        }
    } else {
        lcd_blit_finish();  // nothing to send, so the count below would be one short
    }
    if (t->on_block) t->on_block();
    lcd_blit_wait(JPEG420_BUFFERS(t->format) - 1);
}

int jpeg_frame_show(int dec, uint8_t *data, uint32_t len, int x, int y, bool deep_color, bool dither,
                    void (*on_block)(void)) {
    const jpeg420_format_t format = deep_color ? JPEG420_RGB888 : JPEG420_RGB565;
    if (format != last_format[dec]) {
        lcd_blit_finish();  // the decoder is about to divide up its buffers differently
        last_format[dec] = format;
    }
    target_t t = {x, y, format, on_block};
    const jpeg420_sink_t sink = {block_span, draw_block, &t};
    return jpeg420_decode(&decoder[dec], data, len, LCD_H - y, deep_color && dither ? JPEG420_RGB888_DITHERED : format,
                          &sink);
}
