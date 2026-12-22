// GC9A01 240x240 SPI driver with DMA blits.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void lcd_init(void);

// Actual SPI clock in Hz (valid after lcd_init).
uint32_t lcd_bus_hz(void);

// Queue w*h RGB565 (big-endian) pixels from buf for the given window (8-bit
// SPI / DMA_SIZE_8). Returns at once; blits are sent in the order they were
// queued. buf must stay untouched until the blit is out, see lcd_blit_wait().
void lcd_blit_start(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t *buf);

// The same for native little-endian uint16_t pixels (16-bit SPI / DMA_SIZE_16).
void lcd_blit_start16(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint16_t *buf);

// The same for 3 bytes per pixel, red first (8-bit SPI). The panel shows the
// upper 6 bits of each: finer colours, but 1.5 times as long on the bus.
void lcd_blit_start888(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t *buf);

// Block until at most max_inflight of the calling core's blits are still queued
// or being sent. Does not wait for the other core's blits. A core that uses N
// buffers in turn calls lcd_blit_wait(N - 1) before it fills the next one.
void lcd_blit_wait(unsigned max_inflight);

// Block until all of the calling core's blits are out.
void lcd_blit_finish(void);

// Safe to call from both cores: access to the SPI bus, DMA channel, and
// queue is serialised with a hardware spinlock and DMA_IRQ_0.

// Microseconds the calling core spent waiting for its blits since its last call
// (and reset). Shows how much drawing time the
// decoder could not hide.
uint32_t lcd_take_wait_us(void);
