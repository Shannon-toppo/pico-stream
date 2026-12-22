#include "lcd.h"

#include "config.h"
#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#if LCD_USE_PIO
#include "hardware/pio.h"
#include "hardware/pio_instructions.h"
#else
#include "hardware/spi.h"
#endif
#include "hardware/sync.h"
#include "pico/platform.h"
#include "pico/stdlib.h"

// Both cores draw (each decodes part of the frame). State shared between
// core 0, core 1, and the DMA_IRQ_0 handler (which runs on core 0) is guarded
// by a hardware spinlock with interrupts disabled while held.
//
// Blits from both cores go through one queue and are sent in the order they
// were queued. queue[q_head] is on the DMA channel whenever q_count > 0; the DMA
// interrupt starts the next one, so the bus stays busy while the cores decode.
typedef enum {
    PIXELS_565_BE,  // bytes, as the panel wants them
    PIXELS_565,     // native uint16_t, sent as 16-bit words
    PIXELS_888,     // bytes R, G, B; the panel uses the upper 6 bits of each
} pixels_t;

typedef struct {
    uint16_t x, y, w, h;
    const void *buf;
    uint8_t owner;
    pixels_t pixels;
} blit_req_t;

static spin_lock_t *lcd_lock;
static int dma_ch = -1;
static dma_channel_config dma_cfg8;
static dma_channel_config dma_cfg16;

#define QUEUE_LEN 16  // more than both cores ever have in flight
static blit_req_t queue[QUEUE_LEN];
static volatile unsigned q_head, q_count;
static volatile uint8_t core_inflight[2];  // queued or active, per core

static bool bus_is16;
static int32_t last_y = -1;
static int32_t last_y1 = -1;

// Parameter of 3Ah: how pixels are sent. The panel's memory always has 18 bits
// per pixel, so blits of both kinds can be mixed on one screen.
#define COLMOD_16BIT 0x05
#define COLMOD_18BIT 0x06
static uint8_t colmod;

static uint32_t wait_us[2];  // per core

static inline void cs(bool level) { gpio_put(LCD_PIN_CS, level); }
static inline void dc(bool level) { gpio_put(LCD_PIN_DC, level); }

// --- Serial bus: transmit-only, MSB first, the panel samples on rising SCK ---
//
// Two interchangeable back ends (LCD_USE_PIO in config.h). Both take 8- or
// 16-bit words; bus_set_bits() switches the width and needs an idle bus with
// CS high.
#if LCD_USE_PIO

// A PIO state machine shifts bits out back to back, at any whole number of
// system clocks per bit from 2 up. Two instructions, one loop pass per bit:
//     out pins, 1   side 0 [low - 1]
//     nop           side 1 [high - 1]
// It stalls at the OUT with SCK low when the FIFO runs dry.
#define BUS_PIO pio0
static uint bus_sm;
static uint bus_cycles;  // system clocks per bit

static void bus_init(void) {
    const uint32_t sys = clock_get_hz(clk_sys);
    bus_cycles = (sys + LCD_SPI_HZ - 1) / LCD_SPI_HZ;
    if (bus_cycles < 2) bus_cycles = 2;
    if (bus_cycles > 32) bus_cycles = 32;
    const uint high = bus_cycles / 2, low = bus_cycles - high;

    // Loaded into instruction memory once, so it can live on the stack.
    const uint16_t code[2] = {
        (uint16_t)(pio_encode_out(pio_pins, 1) | pio_encode_sideset(1, 0) | pio_encode_delay(low - 1)),
        (uint16_t)(pio_encode_nop() | pio_encode_sideset(1, 1) | pio_encode_delay(high - 1)),
    };
    const pio_program_t prog = {.instructions = code, .length = 2, .origin = -1};
    const uint offset = (uint)pio_add_program(BUS_PIO, &prog);
    bus_sm = (uint)pio_claim_unused_sm(BUS_PIO, true);

    pio_sm_config c = pio_get_default_sm_config();
    sm_config_set_wrap(&c, offset, offset + 1);
    sm_config_set_sideset(&c, 1, false, false);
    sm_config_set_sideset_pins(&c, LCD_PIN_SCK);
    sm_config_set_out_pins(&c, LCD_PIN_MOSI, 1);
    sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_TX);
    sm_config_set_out_shift(&c, false, true, 8);  // MSB first, autopull

    const uint pins[] = {LCD_PIN_SCK, LCD_PIN_MOSI};
    for (unsigned i = 0; i < 2; i++) {
        pio_sm_set_pins_with_mask(BUS_PIO, bus_sm, 0, 1u << pins[i]);
        pio_sm_set_consecutive_pindirs(BUS_PIO, bus_sm, pins[i], 1, true);
        pio_gpio_init(BUS_PIO, pins[i]);
        // High and low times are down to 5 ns: use the strongest, fastest edges.
        gpio_set_drive_strength(pins[i], GPIO_DRIVE_STRENGTH_12MA);
        gpio_set_slew_rate(pins[i], GPIO_SLEW_RATE_FAST);
    }
    pio_sm_init(BUS_PIO, bus_sm, offset, &c);
    pio_sm_set_enabled(BUS_PIO, bus_sm, true);
}

static inline volatile void *bus_tx_reg(void) { return &BUS_PIO->txf[bus_sm]; }
static inline uint bus_tx_dreq(void) { return pio_get_dreq(BUS_PIO, bus_sm, true); }
uint32_t lcd_bus_hz(void) { return clock_get_hz(clk_sys) / bus_cycles; }

// Wait until the last bit has been clocked out: first for the FIFO to drain
// into the shift register, then for the state machine to stall on it.
static void bus_wait_idle(void) {
    const uint32_t stall = 1u << (PIO_FDEBUG_TXSTALL_LSB + bus_sm);
    while (!pio_sm_is_tx_fifo_empty(BUS_PIO, bus_sm)) tight_loop_contents();
    BUS_PIO->fdebug = stall;
    while (!(BUS_PIO->fdebug & stall)) tight_loop_contents();
}

static void bus_set_bits(bool is16) {
    if (bus_is16 == is16) return;
    // The restart marks the shift register empty; without it, raising the
    // autopull threshold would clock out leftover bits of the last word.
    pio_sm_set_enabled(BUS_PIO, bus_sm, false);
    hw_write_masked(&BUS_PIO->sm[bus_sm].shiftctrl,
                    (is16 ? 16u : 8u) << PIO_SM0_SHIFTCTRL_PULL_THRESH_LSB,
                    PIO_SM0_SHIFTCTRL_PULL_THRESH_BITS);
    pio_sm_restart(BUS_PIO, bus_sm);
    pio_sm_set_enabled(BUS_PIO, bus_sm, true);
    bus_is16 = is16;
}

// 8-bit words. Returns when the last bit is out.
static void bus_write(const uint8_t *data, size_t len) {
    // Narrow writes are replicated over the 32-bit register, so the byte also
    // lands in the top bits, which are shifted out first.
    io_rw_8 *tx = (io_rw_8 *)&BUS_PIO->txf[bus_sm];
    while (len--) {
        while (pio_sm_is_tx_fifo_full(BUS_PIO, bus_sm)) tight_loop_contents();
        *tx = *data++;
    }
    bus_wait_idle();
}

#else  // hardware SPI (PL022)

// SPI mode 3. The panel accepts modes 0 and 3 alike, but with CPHA = 0 the
// PL022 pulses its frame signal between words, which costs 1.5 clocks per word
// (measured); with CPHA = 1 words follow each other without a gap.
#define BUS_CPOL SPI_CPOL_1
#define BUS_CPHA SPI_CPHA_1

static void bus_init(void) {
    spi_init(LCD_SPI, LCD_SPI_HZ);
    spi_set_format(LCD_SPI, 8, BUS_CPOL, BUS_CPHA, SPI_MSB_FIRST);
    gpio_set_function(LCD_PIN_SCK, GPIO_FUNC_SPI);
    gpio_set_function(LCD_PIN_MOSI, GPIO_FUNC_SPI);
}

static inline volatile void *bus_tx_reg(void) { return &spi_get_hw(LCD_SPI)->dr; }
static inline uint bus_tx_dreq(void) { return spi_get_dreq(LCD_SPI, true); }
uint32_t lcd_bus_hz(void) { return spi_get_baudrate(LCD_SPI); }

static void bus_wait_idle(void) {
    while (spi_is_busy(LCD_SPI)) tight_loop_contents();
    // We only transmit; throw away what the RX FIFO collected and clear overrun.
    while (spi_is_readable(LCD_SPI)) (void)spi_get_hw(LCD_SPI)->dr;
    spi_get_hw(LCD_SPI)->icr = SPI_SSPICR_RORIC_BITS;
}

static void bus_set_bits(bool is16) {
    if (bus_is16 == is16) return;
    spi_set_format(LCD_SPI, is16 ? 16 : 8, BUS_CPOL, BUS_CPHA, SPI_MSB_FIRST);
    bus_is16 = is16;
}

// 8-bit words. Returns when the last bit is out.
static void bus_write(const uint8_t *data, size_t len) { spi_write_blocking(LCD_SPI, data, len); }

#endif

// Caller holds lcd_lock (or runs before core 1 / DMA starts), and the bus is idle.
static __attribute__((noinline)) void cmd_locked(uint8_t c, const uint8_t *data, size_t len) {
    bus_set_bits(false);
    cs(0);
    dc(0);
    bus_write(&c, 1);
    if (len) {
        dc(1);
        bus_write(data, len);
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
    CMD(0x3A, COLMOD_16BIT);
    colmod = COLMOD_16BIT;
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

// Start a blit immediately. Caller holds lcd_lock and guarantees the bus is idle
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

    const uint8_t want_colmod = req->pixels == PIXELS_888 ? COLMOD_18BIT : COLMOD_16BIT;
    if (colmod != want_colmod) {
        colmod = want_colmod;
        cmd_locked(0x3A, &want_colmod, 1);
    }

    // CS goes high between the command and the pixels, so the panel ignores
    // whatever SCK does while the word width changes.
    cmd_locked(0x2C, NULL, 0);
    const bool is16 = req->pixels == PIXELS_565;
    bus_set_bits(is16);
    dc(1);
    cs(0);

    // Number of 16-bit words or of bytes.
    const uint32_t count = (uint32_t)req->w * req->h * (is16 ? 1 : req->pixels == PIXELS_888 ? 3 : 2);
    dma_channel_configure((uint)dma_ch,
                          is16 ? &dma_cfg16 : &dma_cfg8,
                          bus_tx_reg(),
                          req->buf,
                          dma_encode_transfer_count(count),
                          true);
    // CS stays low until the DMA completion IRQ has seen the last bit out.
}

static void lcd_dma_irq_handler(void) {
    dma_hw->ints0 = 1u << (uint)dma_ch;
    uint32_t saved = spin_lock_blocking(lcd_lock);
    if (q_count) {
        bus_wait_idle();
        cs(1);
        core_inflight[queue[q_head].owner]--;
        q_head = (q_head + 1) % QUEUE_LEN;
        if (--q_count) start_blit_locked(&queue[q_head]);
    }
    spin_unlock(lcd_lock, saved);
}

void lcd_init(void) {
    int lock_num = spin_lock_claim_unused(true);
    lcd_lock = spin_lock_init((uint)lock_num);

    const uint out_pins[] = {LCD_PIN_CS, LCD_PIN_DC, LCD_PIN_RST, LCD_PIN_BL};
    for (unsigned i = 0; i < sizeof out_pins / sizeof out_pins[0]; i++) {
        gpio_init(out_pins[i]);
        gpio_set_dir(out_pins[i], GPIO_OUT);
        gpio_put(out_pins[i], 1);
    }
    gpio_put(LCD_PIN_BL, 0);
    bus_init();  // after CS is high, so the panel ignores the pins settling

    dma_ch = dma_claim_unused_channel(true);
    const uint dreq = bus_tx_dreq();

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

    dma_channel_configure((uint)dma_ch, &dma_cfg8, bus_tx_reg(), NULL, 0, false);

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

void lcd_blit_wait(unsigned max_inflight) {
    const uint core = get_core_num();
    if (core_inflight[core] <= max_inflight) return;
    const uint32_t t0 = time_us_32();
    while (core_inflight[core] > max_inflight) tight_loop_contents();
    __dmb();
    wait_us[core] += time_us_32() - t0;
}

void lcd_blit_finish(void) { lcd_blit_wait(0); }

uint32_t lcd_take_wait_us(void) {
    uint32_t *w = &wait_us[get_core_num()];
    uint32_t v = *w;
    *w = 0;
    return v;
}

static void enqueue_blit(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                         const void *buf, pixels_t pixels) {
    if (w == 0 || h == 0) return;

    const uint8_t core = (uint8_t)get_core_num();
    const blit_req_t req = {
        .x = x,
        .y = y,
        .w = w,
        .h = h,
        .buf = buf,
        .owner = core,
        .pixels = pixels,
    };

    for (;;) {
        const uint32_t saved = spin_lock_blocking(lcd_lock);
        const bool room = q_count < QUEUE_LEN;
        if (room) {
            blit_req_t *slot = &queue[(q_head + q_count) % QUEUE_LEN];
            *slot = req;
            core_inflight[core]++;
            if (q_count++ == 0) start_blit_locked(slot);
        }
        spin_unlock(lcd_lock, saved);
        if (room) return;
    }
}

void lcd_blit_start(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t *buf) {
    enqueue_blit(x, y, w, h, buf, PIXELS_565_BE);
}

void lcd_blit_start16(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint16_t *buf) {
    enqueue_blit(x, y, w, h, buf, PIXELS_565);
}

void lcd_blit_start888(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t *buf) {
    enqueue_blit(x, y, w, h, buf, PIXELS_888);
}
