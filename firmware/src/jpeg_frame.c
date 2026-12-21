#include "jpeg_frame.h"

#include <string.h>

#include "JPEGDEC.h"
#include "config.h"
#include "lcd.h"

void JPEG_fast420_init(void);
int JPEG_decode_fast420(JPEGIMAGE *pJPEG, int x_off, int y_off, int iOptions,
                        const int16_t *span_lo, const int16_t *span_hi, int panel_h);

typedef void (*block_hook_t)(void);

// Largest block JPEGDEC hands us with JPEG_USES_DMA: half of its
// MAX_BUFFERED_PIXELS buffer (e.g. 64x16 for 4:2:0, 128x8 for 4:4:4).
#define MAX_BLOCK_PIXELS (MAX_BUFFERED_PIXELS / 2)

typedef struct {
    block_hook_t hook;
    int next_pack;
    // Two buffers so one can be DMA'd while the next block is packed (same
    // ping-pong rule as the decoder's own buffer, see draw_block).
    uint16_t pack[2][MAX_BLOCK_PIXELS] __attribute__((aligned(4)));
} decoder_ctx_t;

static JPEGIMAGE jpg[JPEG_FRAME_DECODERS];  // ~18 KB of decoder state each
static decoder_ctx_t ctx[JPEG_FRAME_DECODERS];

// Visible columns of each panel row: span_lo[y]..span_hi[y] (empty if hi < lo).
static int16_t span_lo[LCD_H], span_hi[LCD_H];

void jpeg_frame_init(void) {
    JPEG_fast420_init();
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

// Called by JPEGDEC for each block of decoded pixels (a few MCUs wide, one MCU
// row tall). With JPEG_USES_DMA the decoder alternates between two halves of
// its pixel buffer, so we can DMA this block while it decodes the next one.
//
// Every path must keep that ping-pong safe: the decoder overwrites the half we
// sent two calls ago as soon as we return, and only lcd_blit_start() (or
// lcd_blit_finish()) waits for that earlier DMA to be done.
//
// Only the columns that are visible on the (round) panel are sent: the block
// is trimmed to the widest visible span of its rows. A trimmed block is no
// longer contiguous in memory, so its rows are packed into a small buffer
// first; copying 2 KB costs far less than clocking it out over SPI.
static int draw_block(JPEGDRAW *d) {
    decoder_ctx_t *c = (decoder_ctx_t *)d->pUser;
    const int x = d->x, y = d->y, pitch = d->iWidth;
    if (y >= LCD_H) {
        // Blocks arrive top to bottom, so the rest of the image is below the
        // panel (e.g. the padding under the bottom half): stop decoding.
        lcd_blit_finish();
        return 0;
    }

    int w = d->iWidthUsed < pitch ? d->iWidthUsed : pitch;
    int h = d->iHeight;
    if (y + h > LCD_H) h = LCD_H - y;

    int lo = LCD_W, hi = -1;  // visible columns of this block, panel coordinates
    for (int r = 0; r < h; r++) {
        if (span_lo[y + r] < lo) lo = span_lo[y + r];
        if (span_hi[y + r] > hi) hi = span_hi[y + r];
    }
    if (lo < x) lo = x;
    if (hi > x + w - 1) hi = x + w - 1;

    const uint16_t *px = (const uint16_t *)d->pPixels;
    const int cw = hi - lo + 1;
    if (cw <= 0 || h <= 0) {
        lcd_blit_finish();  // nothing visible, but the buffer is about to be reused
    } else if (cw == pitch) {
        lcd_blit_start16((uint16_t)x, (uint16_t)y, (uint16_t)cw, (uint16_t)h, px);
    } else if (cw * h <= MAX_BLOCK_PIXELS) {
        uint16_t *dst = c->pack[c->next_pack];
        c->next_pack ^= 1;
        const uint16_t *src = px + (lo - x);
        for (int r = 0; r < h; r++)
            memcpy(dst + r * cw, src + r * pitch, (size_t)cw * sizeof(uint16_t));
        lcd_blit_start16((uint16_t)lo, (uint16_t)y, (uint16_t)cw, (uint16_t)h, dst);
    } else {
        // Larger than expected (should not happen): send row by row.
        for (int r = 0; r < h; r++)
            lcd_blit_start16((uint16_t)lo, (uint16_t)(y + r), (uint16_t)cw, 1,
                             px + r * pitch + (lo - x));
    }

    if (c->hook) c->hook();
    return 1;
}

int jpeg_frame_show(int dec, uint8_t *data, uint32_t len, int x, int y, void (*on_block)(void)) {
    JPEGIMAGE *j = &jpg[dec];
    if (!JPEG_openRAM(j, data, (int)len, draw_block)) {
        int e = JPEG_getLastError(j);
        return e ? e : -1;
    }
    ctx[dec].hook = on_block;
    j->pUser = &ctx[dec];                      // handed to draw_block via JPEGDRAW.pUser
    JPEG_setPixelType(j, RGB565_LITTLE_ENDIAN);
    // Stop before MCU rows that lie wholly below the panel (e.g. bottom-half
    // padding). Guard against JPEG_setCropArea's clamping quirk when rounded
    // dimensions exceed iWidth/iHeight.
    const int img_w = JPEG_getWidth(j);
    const int img_h = JPEG_getHeight(j);
    const int vis_h = LCD_H - y;
    if (vis_h > 0 && ((vis_h + 15) & ~15) < img_h && (img_w & 15) == 0) {
        JPEG_setCropArea(j, 0, 0, img_w, vis_h);
    }
    int ok = JPEG_decode_fast420(j, x, y, JPEG_USES_DMA, span_lo, span_hi, LCD_H);
    lcd_blit_finish();  // our last block must be out before the buffer is reused
    int err = 0;
    if (!ok) {
        err = JPEG_getLastError(j);
        if (!err) err = -1;
    }
    JPEG_close(j);
    return err;
}
