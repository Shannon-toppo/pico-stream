// Decode one baseline JPEG straight to the LCD (no frame buffer).
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Number of independent decoders (one per core).
#define JPEG_FRAME_DECODERS 2

// Call once before the first jpeg_frame_show() (builds the table of visible
// columns per row; with LCD_ROUND only the inscribed circle is sent).
void jpeg_frame_init(void);

// Decodes data[0..len) with decoder `dec` (0..JPEG_FRAME_DECODERS-1) and draws
// it with its top-left corner at (x, y); rows past the bottom of the LCD and
// columns outside the visible area are not sent. Each decoder may be used by
// one core at a time.
// deep_color shows 18 instead of 16 bits per pixel, which takes 1.5 times as
// long on the SPI bus. 4:4:4 images are refused without it. With `dither` as
// well, colours between two of the panel's levels become a 2x2 pattern of both.
// on_block (may be NULL) is called after each block of pixels has been handed
// to the LCD, so a core can do other work (e.g. service USB) while decoding.
// Returns 0 on success, otherwise a JPEG420_ERR_* code (see jpeg420.h).
// The last pixels may still be on their way to the panel when it returns; they
// go out before anything that is drawn later, by either core.
int jpeg_frame_show(int dec, uint8_t *data, uint32_t len, int x, int y, bool deep_color, bool dither,
                    void (*on_block)(void));
