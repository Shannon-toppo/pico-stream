// GC9A01 240x240 SPI driver with DMA blits.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void lcd_init(void);

// Start sending w*h RGB565 (big-endian) pixels from buf to the given window.
// Returns at once; buf must stay untouched until lcd_busy() is false.
// Waits for any previous blit to finish first.
void lcd_blit_start(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t *buf);

// True while a blit is still being clocked out.
bool lcd_busy(void);

// Block until the current blit (if any, from either core) has finished and
// release CS.
void lcd_blit_finish(void);

// Safe to call from both cores: blits are serialised by a mutex.

// Microseconds the calling core spent waiting for the SPI bus since its last
// call (and reset). Shows how much drawing time the decoder could not hide.
uint32_t lcd_take_wait_us(void);
