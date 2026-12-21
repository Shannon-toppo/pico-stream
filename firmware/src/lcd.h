// GC9A01 240x240 SPI driver with DMA blits.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void lcd_init(void);

// Start sending w*h RGB565 (big-endian) pixels from buf to the given window.
// Uses 8-bit SPI / DMA_SIZE_8. Returns immediately after starting or queuing
// the blit; buf must stay untouched until this core's next lcd_blit_start*()
// or lcd_blit_finish() returns.
void lcd_blit_start(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t *buf);

// Start sending w*h RGB565 pixels (native little-endian uint16_t words,
// shifted MSB-first over 16-bit SPI / DMA_SIZE_16) from buf to the given
// window. Returns immediately after starting or queuing the blit; buf must stay
// untouched until this core's next lcd_blit_start*() or lcd_blit_finish()
// returns.
void lcd_blit_start16(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint16_t *buf);

// True while a blit is active or queued (from either core).
bool lcd_busy(void);

// Block until the calling core's own active or queued blit (if any) has
// finished. Does not wait for the other core's blit.
void lcd_blit_finish(void);

// Safe to call from both cores: access to the SPI bus, DMA channel, and
// 1-slot pending queue is serialised with a hardware spinlock and DMA_IRQ_0.

// Microseconds the calling core spent waiting for its previous blit or the
// queue slot since its last call (and reset). Shows how much drawing time the
// decoder could not hide.
uint32_t lcd_take_wait_us(void);
