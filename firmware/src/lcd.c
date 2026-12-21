#include "lcd.h"

#include "config.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/spi.h"
#include "hardware/sync.h"
#include "pico/platform.h"
#include "pico/stdlib.h"

// Both cores draw (each decodes part of the frame). State shared between
// core 0, core 1, and the DMA_IRQ_0 handler (which runs on core 0) is guarded
// by a hardware spinlock with interrupts disabled while held.
//
// At most one blit is active on the DMA channel and one more may sit in the
// pending queue, so a core whose previous blit has completed can enqueue its
// next block and return immediately even while the other core is transferring.
typedef struct {
    uint16_t x, y, w, h;
    const void *buf;
    uint8_t owner;
    bool is16;
} blit_req_t;

static spin_lock_t *lcd_lock;
static int dma_ch = -1;
static dma_channel_config dma_cfg8;
static dma_channel_config dma_cfg16;

static volatile bool active;
static volatile uint8_t active_owner;
static volatile bool active_is16;
static volatile bool has_pending;
static blit_req_t pending;
static volatile uint8_t core_inflight[2];

static bool spi_is16;
static int32_t last_y = -1;
static int32_t last_y1 = -1;

static uint32_t wait_us[2];  // per core

static inline void cs(bool level) { gpio_put(LCD_PIN_CS, level); }
static inline void dc(bool level) { gpio_put(LCD_PIN_DC, level); }

// Wait for the SPI shifter to go idle, discard RX bytes, clear overrun, and
// deassert CS. Caller holds lcd_lock (or runs before core 1 / DMA starts).
static void finish_spi_locked(void) {
    while (spi_is_busy(LCD_SPI)) tight_loop_contents();
    // We only transmit; throw away what the RX FIFO collected and clear overrun.
    while (spi_is_readable(LCD_SPI)) (void)spi_get_hw(LCD_SPI)->dr;
    spi_get_hw(LCD_SPI)->icr = SPI_SSPICR_RORIC_BITS;
    cs(1);
}

// Caller must guarantee the SPI peripheral is idle before changing DSS.
static inline void spi_set_bits_locked(bool is16) {
    if (spi_is16 == is16) return;
    spi_set_format(LCD_SPI, is16 ? 16 : 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    spi_is16 = is16;
}

// Caller holds lcd_lock (or runs before core 1 / DMA starts), and SPI is idle.
static __attribute__((noinline)) void cmd_locked(uint8_t c, const uint8_t *data, size_t len) {
    while (spi_is_busy(LCD_SPI)) tight_loop_contents();
    spi_set_bits_locked(false);
    cs(0);
    dc(0);
    spi_write_blocking(LCD_SPI, &c, 1);
    if (len) {
        dc(1);
        spi_write_blocking(LCD_SPI, data, len);
    }
    cs(1);
}

#define CMD0(c) cmd_locked((c), NULL, 0)
#define CMD(c, ...)                                  \
    do {                                             \
        static const uint8_t d_[] = {__VA_ARGS__};   \
        cmd_locked((c), d_, sizeof d_);              \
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
    last_y = -1;
    last_y1 = -1;
}

// Start a blit immediately. Caller holds lcd_lock and guarantees SPI is idle
// with CS high.
static void start_blit_locked(const blit_req_t *req) {
    const uint16_t x1 = (uint16_t)(req->x + req->w - 1);
    const uint16_t y1 = (uint16_t)(req->y + req->h - 1);
    const uint8_t caset[4] = {
        (uint8_t)(req->x >> 8),
        (uint8_t)(req->x & 0xFF),
        (uint8_t)(x1 >> 8),
        (uint8_t)(x1 & 0xFF),
    };

    active = true;
    active_owner = req->owner;
    active_is16 = req->is16;

    cmd_locked(0x2A, caset, 4);
    if ((int32_t)req->y != last_y || (int32_t)y1 != last_y1) {
        const uint8_t raset[4] = {
            (uint8_t)(req->y >> 8),
            (uint8_t)(req->y & 0xFF),
            (uint8_t)(y1 >> 8),
            (uint8_t)(y1 & 0xFF),
        };
        cmd_locked(0x2B, raset, 4);
        last_y = (int32_t)req->y;
        last_y1 = (int32_t)y1;
    }

    const uint8_t ramwr = 0x2C;
    cs(0);
    dc(0);
    // spi_write_blocking drains RX and waits until SPI is idle before returning.
    spi_write_blocking(LCD_SPI, &ramwr, 1);
    dc(1);
    spi_set_bits_locked(active_is16);

    const uint32_t count = active_is16
                               ? (uint32_t)req->w * req->h
                               : (uint32_t)req->w * req->h * 2;
    dma_channel_configure((uint)dma_ch,
                          active_is16 ? &dma_cfg16 : &dma_cfg8,
                          &spi_get_hw(LCD_SPI)->dr,
                          req->buf,
                          dma_encode_transfer_count(count),
                          true);
    // CS stays low until the DMA completion IRQ drains the SPI FIFO.
}

static void lcd_dma_irq_handler(void) {
    dma_hw->ints0 = 1u << (uint)dma_ch;
    uint32_t saved = spin_lock_blocking(lcd_lock);
    if (active) {
        finish_spi_locked();
        if (core_inflight[active_owner] > 0) {
            core_inflight[active_owner]--;
        }
        if (has_pending) {
            blit_req_t req = pending;
            has_pending = false;
            start_blit_locked(&req);
        } else {
            active = false;
        }
    }
    spin_unlock(lcd_lock, saved);
}

void lcd_init(void) {
    int lock_num = spin_lock_claim_unused(true);
    lcd_lock = spin_lock_init((uint)lock_num);

    spi_init(LCD_SPI, LCD_SPI_HZ);
    spi_set_format(LCD_SPI, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    spi_is16 = false;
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
    const uint dreq = spi_get_dreq(LCD_SPI, true);

    dma_cfg8 = dma_channel_get_default_config((uint)dma_ch);
    channel_config_set_transfer_data_size(&dma_cfg8, DMA_SIZE_8);
    channel_config_set_dreq(&dma_cfg8, dreq);
    channel_config_set_read_increment(&dma_cfg8, true);
    channel_config_set_write_increment(&dma_cfg8, false);

    dma_cfg16 = dma_channel_get_default_config((uint)dma_ch);
    channel_config_set_transfer_data_size(&dma_cfg16, DMA_SIZE_16);
    channel_config_set_dreq(&dma_cfg16, dreq);
    channel_config_set_read_increment(&dma_cfg16, true);
    channel_config_set_write_increment(&dma_cfg16, false);

    dma_channel_configure((uint)dma_ch, &dma_cfg8, &spi_get_hw(LCD_SPI)->dr, NULL, 0, false);

    dma_channel_acknowledge_irq0((uint)dma_ch);
    dma_channel_set_irq0_enabled((uint)dma_ch, true);
    irq_set_exclusive_handler(DMA_IRQ_0, lcd_dma_irq_handler);
    irq_set_enabled(DMA_IRQ_0, true);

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
    return active || has_pending;
}

void lcd_blit_finish(void) {
    const uint8_t core = (uint8_t)get_core_num();
    if (core_inflight[core] == 0) return;  // racy peek is fine: only waits on own blit
    uint32_t t0 = time_us_32();
    for (;;) {
        while (core_inflight[core] != 0) tight_loop_contents();
        uint32_t saved = spin_lock_blocking(lcd_lock);
        if (core_inflight[core] == 0) {
            wait_us[core] += time_us_32() - t0;
            spin_unlock(lcd_lock, saved);
            return;
        }
        spin_unlock(lcd_lock, saved);
    }
}

uint32_t lcd_take_wait_us(void) {
    uint32_t *w = &wait_us[get_core_num()];
    uint32_t v = *w;
    *w = 0;
    return v;
}

static void enqueue_blit(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                         const void *buf, bool is16) {
    if (w == 0 || h == 0) return;

    const uint8_t core = (uint8_t)get_core_num();
    const blit_req_t req = {
        .x = x,
        .y = y,
        .w = w,
        .h = h,
        .buf = buf,
        .owner = core,
        .is16 = is16,
    };

    uint32_t t0 = time_us_32();
    for (;;) {
        while (core_inflight[core] != 0 || has_pending) tight_loop_contents();
        uint32_t saved = spin_lock_blocking(lcd_lock);
        if (core_inflight[core] == 0 && !has_pending) {
            wait_us[core] += time_us_32() - t0;
            core_inflight[core] = 1;
            if (!active) {
                start_blit_locked(&req);
            } else {
                pending = req;
                has_pending = true;
            }
            spin_unlock(lcd_lock, saved);
            return;
        }
        spin_unlock(lcd_lock, saved);
    }
}

void lcd_blit_start(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t *buf) {
    enqueue_blit(x, y, w, h, buf, false);
}

void lcd_blit_start16(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint16_t *buf) {
    enqueue_blit(x, y, w, h, buf, true);
}
