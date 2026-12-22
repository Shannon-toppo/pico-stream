// Wiring and panel settings. Change these to match your board.
#pragma once

// --- SPI wiring (Pico pin = GPxx number) ------------------------------------
// Module pin    Pico pin
//   VCC     ->  3V3(OUT) (pin 36)
//   GND     ->  GND
//   DIN/SDA ->  GP19 (SPI0 TX)
//   CLK/SCL ->  GP18 (SPI0 SCK)
//   CS      ->  GP17
//   DC      ->  GP16
//   RST     ->  GP20
//   BL      ->  GP21
#define LCD_SPI spi0
#define LCD_PIN_SCK 18
#define LCD_PIN_MOSI 19
#define LCD_PIN_CS 17
#define LCD_PIN_DC 16
#define LCD_PIN_RST 20
#define LCD_PIN_BL 21

// How the SPI signal is made:
//   1 = PIO state machine: system clock / 2, / 3, / 4, ...
//   0 = hardware SPI (PL022): system clock / 2, / 4, / 6, ...
#ifndef LCD_USE_PIO
#define LCD_USE_PIO 1
#endif

// SPI clock (upper limit; the nearest rate at or below it is used):
//                      PIO          hardware SPI
//   RP2040 125 MHz ->  62.5 MHz     62.5 MHz
//   RP2040 200 MHz ->  66.7 MHz     50 MHz
//   RP2350 150 MHz ->  50 MHz       37.5 MHz
// The GC9A01 datasheet allows writes up to 100 MHz (10 ns clock cycle), but the
// module this was tested on rejects every write at 100 MHz and corrupts long
// transfers at 80 MHz; 66.7 MHz is error-free (docs/performance-history.md).
// The PC prints the actual rate ("spi=") when it connects.
// If the picture is garbled, try 50 MHz, then 40 MHz, with short wires.
#ifndef LCD_SPI_HZ
#define LCD_SPI_HZ 66700000
#endif

// The system clock is chosen at build time, not here:
//   .\build.ps1             RP2040 125 MHz / RP2350 150 MHz (SDK default)
//   .\build.ps1 -FastClock  fastest officially supported clock
//                           (RP2040 200 MHz with the SDK raising the core
//                           voltage to 1.15 V; RP2350 stays at 150 MHz)

// Memory access control (0x36). Changes mirroring/rotation and colour order.
//   0x08 = BGR, 0x48 = BGR + mirror X, 0x88 = BGR + mirror Y, 0xC8 = both.
// If red and blue are swapped, toggle bit 0x08.
#ifndef LCD_MADCTL
#define LCD_MADCTL 0x48
#endif

#define LCD_W 240
#define LCD_H 240

// Round panel: JPEG blocks are trimmed to the inscribed circle before they
// are sent over SPI (about 16% fewer bytes). Set 0 for a square panel.
#ifndef LCD_ROUND
#define LCD_ROUND 1
#endif
