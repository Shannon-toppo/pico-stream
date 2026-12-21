#include "lcd.h"

#include "config.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/spi.h"
#include "pico/mutex.h"
#include "pico/platform.h"
#include "pico/stdlib.h"

// Both cores draw (each decodes part of the frame), so everything that touches
// the SPI bus or the DMA channel runs under this mutex. A blit's DMA keeps
// running after the mutex is released; the next blit (from either core) first
// waits for it. Because there is only one DMA channel, a core's earlier blit
// is always finished by the time its next lcd_blit_start() returns.
static mutex_t lcd_mutex;
static int dma_ch = -1;
static volatile bool blit_active;
static uint32_t wait_us[2];  // per core

static inline void cs(bool level) { gpio_put(LCD_PIN_CS, level); }
static inline void dc(bool level) { gpio_put(LCD_PIN_DC, level); }

static void finish_locked(void);

// Caller holds lcd_mutex (or runs before the second core starts).
static void cmd(uint8_t c, const uint8_t *data, size_t len) {
    finish_locked();
    cs(0);
    dc(0);
    spi_write_blocking(LCD_SPI, &c, 1);
    if (len) {
        dc(1);
        spi_write_blocking(LCD_SPI, data, len);
    }
    cs(1);
}

#define CMD0(c) cmd((c), NULL, 0)
#define CMD(c, ...)                                  \
    do {                                             \
        static const uint8_t d_[] = {__VA_ARGS__};   \
        cmd((c), d_, sizeof d_);                     \
    } while (0)

static void panel_init_sequence(void) {
    // Vendor init sequence used by most GC9A01 modules (Waveshare/Adafruit).
    CMD0(0xEF);
    CMD(0xEB, 0x14);
    CMD0(0xFE);
    CMD0(0xEF);
    CMD(0xEB, 0x14);
    CMD(0x84, 0x40);
    CMD(0x85, 0xFF);
    CMD(0x86, 0xFF);
    CMD(0x87, 0xFF);
    CMD(0x88, 0x0A);
    CMD(0x89, 0x21);
    CMD(0x8A, 0x00);
    CMD(0x8B, 0x80);
    CMD(0x8C, 0x01);
    CMD(0x8D, 0x01);
    CMD(0x8E, 0xFF);
    CMD(0x8F, 0xFF);
    CMD(0xB6, 0x00, 0x00);
    CMD(0x36, LCD_MADCTL);
    CMD(0x3A, 0x05);  // 16 bit/pixel
    CMD(0x90, 0x08, 0x08, 0x08, 0x08);
    CMD(0xBD, 0x06);
    CMD(0xBC, 0x00);
    CMD(0xFF, 0x60, 0x01, 0x04);
    CMD(0xC3, 0x13);
    CMD(0xC4, 0x13);
    CMD(0xC9, 0x22);
    CMD(0xBE, 0x11);
    CMD(0xE1, 0x10, 0x0E);
    CMD(0xDF, 0x21, 0x0C, 0x02);
    CMD(0xF0, 0x45, 0x09, 0x08, 0x08, 0x26, 0x2A);
    CMD(0xF1, 0x43, 0x70, 0x72, 0x36, 0x37, 0x6F);
    CMD(0xF2, 0x45, 0x09, 0x08, 0x08, 0x26, 0x2A);
    CMD(0xF3, 0x43, 0x70, 0x72, 0x36, 0x37, 0x6F);
    CMD(0xED, 0x1B, 0x0B);
    CMD(0xAE, 0x77);
    CMD(0xCD, 0x63);
    CMD(0x70, 0x07, 0x07, 0x04, 0x0E, 0x0F, 0x09, 0x07, 0x08, 0x03);
    CMD(0xE8, 0x34);
    CMD(0x62, 0x18, 0x0D, 0x71, 0xED, 0x70, 0x70, 0x18, 0x0F, 0x71, 0xEF, 0x70, 0x70);
    CMD(0x63, 0x18, 0x11, 0x71, 0xF1, 0x70, 0x70, 0x18, 0x13, 0x71, 0xF3, 0x70, 0x70);
    CMD(0x64, 0x28, 0x29, 0xF1, 0x01, 0xF1, 0x00, 0x07);
    CMD(0x66, 0x3C, 0x00, 0xCD, 0x67, 0x45, 0x45, 0x10, 0x00, 0x00, 0x00);
    CMD(0x67, 0x00, 0x3C, 0x00, 0x00, 0x00, 0x01, 0x54, 0x10, 0x32, 0x98);
    CMD(0x74, 0x10, 0x85, 0x80, 0x00, 0x00, 0x4E, 0x00);
    CMD(0x98, 0x3E, 0x07);
    CMD0(0x35);  // tearing effect line on
    CMD0(0x21);  // display inversion on (required by these panels)
    CMD0(0x11);  // sleep out
    sleep_ms(120);
    CMD0(0x29);  // display on
    sleep_ms(20);
}

void lcd_init(void) {
    mutex_init(&lcd_mutex);
    spi_init(LCD_SPI, LCD_SPI_HZ);
    spi_set_format(LCD_SPI, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    gpio_set_function(LCD_PIN_SCK, GPIO_FUNC_SPI);
    gpio_set_function(LCD_PIN_MOSI, GPIO_FUNC_SPI);

    const uint out_pins[] = {LCD_PIN_CS, LCD_PIN_DC, LCD_PIN_RST, LCD_PIN_BL};
    for (unsigned i = 0; i < sizeof out_pins / sizeof out_pins[0]; i++) {
        gpio_init(out_pins[i]);
        gpio_set_dir(out_pins[i], GPIO_OUT);
        gpio_put(out_pins[i], 1);
    }
    gpio_put(LCD_PIN_BL, 0);

    dma_ch = dma_claim_unused_channel(true);
    dma_channel_config c = dma_channel_get_default_config(dma_ch);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
    channel_config_set_dreq(&c, spi_get_dreq(LCD_SPI, true));
    channel_config_set_read_increment(&c, true);
    channel_config_set_write_increment(&c, false);
    dma_channel_configure(dma_ch, &c, &spi_get_hw(LCD_SPI)->dr, NULL, 0, false);

    // Hardware reset.
    gpio_put(LCD_PIN_RST, 1);
    sleep_ms(10);
    gpio_put(LCD_PIN_RST, 0);
    sleep_ms(10);
    gpio_put(LCD_PIN_RST, 1);
    sleep_ms(120);

    panel_init_sequence();
    gpio_put(LCD_PIN_BL, 1);
}

bool lcd_busy(void) {
    return blit_active && (dma_channel_is_busy(dma_ch) || spi_is_busy(LCD_SPI));
}

static void finish_locked(void) {
    if (!blit_active) return;
    dma_channel_wait_for_finish_blocking(dma_ch);
    while (spi_is_busy(LCD_SPI)) tight_loop_contents();
    // We only transmit; throw away what the RX FIFO collected and clear overrun.
    while (spi_is_readable(LCD_SPI)) (void)spi_get_hw(LCD_SPI)->dr;
    spi_get_hw(LCD_SPI)->icr = SPI_SSPICR_RORIC_BITS;
    cs(1);
    blit_active = false;
}

// Take the bus, waiting for whatever blit is still running. The time spent
// here (DMA of either core plus the other core holding the mutex) is
// counted as "waiting for SPI" for the calling core.
static void lock_and_drain(void) {
    uint32_t t0 = time_us_32();
    mutex_enter_blocking(&lcd_mutex);
    finish_locked();
    wait_us[get_core_num()] += time_us_32() - t0;
}

void lcd_blit_finish(void) {
    if (!blit_active) return;  // racy peek is fine: worst case we take the lock for nothing
    lock_and_drain();
    mutex_exit(&lcd_mutex);
}

uint32_t lcd_take_wait_us(void) {
    uint32_t *w = &wait_us[get_core_num()];
    uint32_t v = *w;
    *w = 0;
    return v;
}

void lcd_blit_start(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t *buf) {
    const uint16_t x1 = x + w - 1, y1 = y + h - 1;
    const uint8_t caset[4] = {x >> 8, x & 0xFF, x1 >> 8, x1 & 0xFF};
    const uint8_t raset[4] = {y >> 8, y & 0xFF, y1 >> 8, y1 & 0xFF};
    lock_and_drain();
    cmd(0x2A, caset, 4);
    cmd(0x2B, raset, 4);

    const uint8_t ramwr = 0x2C;
    cs(0);
    dc(0);
    spi_write_blocking(LCD_SPI, &ramwr, 1);
    dc(1);
    blit_active = true;
    dma_channel_transfer_from_buffer_now(dma_ch, buf, (uint32_t)w * h * 2);
    // CS stays low until the next blit or lcd_blit_finish() drains this one.
    mutex_exit(&lcd_mutex);
}
