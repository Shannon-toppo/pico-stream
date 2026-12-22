// Host-side test of the LCD driver, for both ways of making the SPI signal:
//   gcc -DLCD_USE_PIO=1 -Ifake_sdk -I../src test_lcd.c ../src/lcd.c -o test_lcd
//   gcc -DLCD_USE_PIO=0 -Ifake_sdk -I../src test_lcd.c ../src/lcd.c -o test_lcd_spi
//
// lcd.c runs unchanged on a fake SDK. Behind it sits a fake GC9A01 that
// interprets the bytes it is sent, so the tests look at the resulting picture.
// A DMA transfer reads its buffer only when it completes, which is the latest
// moment the real one could; its interrupt arrives at random points in between.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "fake_pico.h"
#include "lcd.h"

#define CHECK(cond, ...)                                  \
    do {                                                  \
        if (!(cond)) {                                    \
            printf("FAILED %s:%d: ", __func__, __LINE__); \
            printf(__VA_ARGS__);                          \
            printf("\n");                                 \
            exit(1);                                      \
        }                                                 \
    } while (0)

static uint32_t rng = 2463534242u;
static uint32_t rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}
static int range(int lo, int hi) { return lo + (int)(rnd() % (uint32_t)(hi - lo + 1)); }

// ------------------------------------------------------------------ fake panel

static uint32_t gram[LCD_H][LCD_W];  // 18 bits per pixel, 6 for each colour
static bool cs_level = true, dc_level;
static uint8_t command;
static int params;
static uint8_t args[4];
static int win[4];  // x0, x1, y0, y1
static int px_x, px_y;
static uint8_t px_bytes[3], colmod;
static int px_have;

static uint32_t from_565(uint16_t p) {  // the panel fills the missing low bits
    const uint32_t r = p >> 11, g = p >> 5 & 63, b = p & 31;
    return (r << 1 | r >> 4) << 12 | g << 6 | (b << 1 | b >> 4);
}
static uint32_t from_888(const uint8_t *p) { return (uint32_t)(p[0] >> 2 << 12 | p[1] >> 2 << 6 | p[2] >> 2); }
static unsigned commands[256];

static void panel_byte(uint8_t b) {
    CHECK(!cs_level, "byte %02X while the panel is not selected", b);
    if (!dc_level) {
        command = b;
        commands[b]++;
        params = 0;
        px_have = 0;
        if (b == 0x2C) px_x = win[0], px_y = win[2];
        return;
    }
    if (command == 0x2A || command == 0x2B) {
        CHECK(params < 4, "too many parameters for %02X", command);
        args[params++] = b;
        if (params == 4) {
            int *w = command == 0x2A ? win : win + 2;
            w[0] = args[0] << 8 | args[1];
            w[1] = args[2] << 8 | args[3];
        }
    } else if (command == 0x3A) {
        CHECK(b == 0x05 || b == 0x06, "unknown pixel format %02X", b);
        colmod = b;
    } else if (command == 0x2C) {
        px_bytes[px_have++] = b;
        if (px_have < (colmod == 0x06 ? 3 : 2)) return;
        px_have = 0;
        CHECK(px_y <= win[3], "more pixels than fit the window");
        CHECK(px_x < LCD_W && px_y < LCD_H, "pixel outside the panel: %d,%d", px_x, px_y);
        gram[px_y][px_x] = colmod == 0x06 ? from_888(px_bytes) : from_565((uint16_t)(px_bytes[0] << 8 | px_bytes[1]));
        if (++px_x > win[1]) px_x = win[0], px_y++;
    }
}

// ------------------------------------------------------------------ fake Pico

static uint core;
static bool locked, in_irq;
static uint32_t now, sys_hz = 200000000;
static void (*irq_handler)(void);
static struct {
    bool active;
    const void *from;
    uint32_t count;
    int size;
} dma;
static struct fake_dma dma_regs;
struct fake_dma *dma_hw = &dma_regs;
static uint word_bits;  // width the serial port is set to
static unsigned transfers;

static void complete_dma(void) {
    CHECK(dma.active && !locked, "interrupt at an impossible moment");
    CHECK(!cs_level && dc_level, "pixels sent with CS=%d DC=%d", cs_level, dc_level);
    CHECK(word_bits == (dma.size == DMA_SIZE_16 ? 16u : 8u), "DMA size does not match the %u-bit port", word_bits);
    for (uint32_t i = 0; i < dma.count; i++) {
        if (dma.size == DMA_SIZE_16) {
            const uint16_t v = ((const uint16_t *)dma.from)[i];
            panel_byte((uint8_t)(v >> 8));
            panel_byte((uint8_t)v);
        } else {
            panel_byte(((const uint8_t *)dma.from)[i]);
        }
    }
    dma.active = false;
    transfers++;
    const uint was = core;
    core = 0;  // the interrupt is handled by core 0
    in_irq = true;
    irq_handler();
    in_irq = false;
    core = was;
}

void fake_idle(void) {
    now += 3;
    CHECK(!locked, "waiting with the lock held");
    CHECK(dma.active, "waiting for something that never happens");
    complete_dma();
}

static void maybe_interrupt(void) {
    if (dma.active && !locked && !in_irq && rnd() % 4 == 0) complete_dma();
}

uint get_core_num(void) { return core; }
void sleep_ms(uint32_t ms) { now += ms * 1000; }
uint32_t time_us_32(void) { return now++; }
uint32_t clock_get_hz(int clock) { return (void)clock, sys_hz; }

static spin_lock_t the_lock;
int spin_lock_claim_unused(bool required) { return (void)required, 1; }
spin_lock_t *spin_lock_init(uint num) { return (void)num, &the_lock; }
uint32_t spin_lock_blocking(spin_lock_t *lock) {
    CHECK(lock == &the_lock && !locked, "lock taken twice");
    locked = true;
    return 1;
}
void spin_unlock(spin_lock_t *lock, uint32_t saved) {
    CHECK(lock == &the_lock && locked && saved == 1, "unlock");
    locked = false;
    maybe_interrupt();
}
void irq_set_exclusive_handler(uint num, void (*handler)(void)) { (void)num, irq_handler = handler; }
void irq_set_enabled(uint num, bool enabled) { (void)num, (void)enabled; }

void gpio_init(uint pin) { (void)pin; }
void gpio_set_dir(uint pin, bool out) { (void)pin, (void)out; }
void gpio_put(uint pin, bool level) {
    if (pin == LCD_PIN_CS) {
        CHECK(!level || px_have == 0, "deselected in the middle of a pixel");
        cs_level = level;
    }
    if (pin == LCD_PIN_DC) dc_level = level;
}
void gpio_set_function(uint pin, int function) { (void)pin, (void)function; }
void gpio_set_drive_strength(uint pin, int strength) { (void)pin, (void)strength; }
void gpio_set_slew_rate(uint pin, int rate) { (void)pin, (void)rate; }

int dma_claim_unused_channel(bool required) { return (void)required, 5; }
dma_channel_config dma_channel_get_default_config(uint channel) { return (void)channel, (dma_channel_config){0}; }
void channel_config_set_transfer_data_size(dma_channel_config *c, int size) { c->size = size; }
void channel_config_set_dreq(dma_channel_config *c, uint dreq) { (void)c; CHECK(dreq == 7, "wrong DREQ %u", dreq); }
void channel_config_set_read_increment(dma_channel_config *c, bool on) { c->read_increment = on; }
void channel_config_set_write_increment(dma_channel_config *c, bool on) { c->write_increment = on; }
uint32_t dma_encode_transfer_count(uint32_t count) { return count; }
void dma_channel_acknowledge_irq0(uint channel) { (void)channel; }
void dma_channel_set_irq0_enabled(uint channel, bool enabled) { (void)channel, (void)enabled; }
void dma_channel_configure(uint channel, const dma_channel_config *c, volatile void *to, const volatile void *from,
                           uint32_t count, bool start) {
    CHECK(channel == 5 && !dma.active, "DMA channel is busy");
    CHECK(c->read_increment && !c->write_increment, "DMA increments");
    CHECK(to == (LCD_USE_PIO ? (void *)&fake_pio.txf[2] : (void *)&fake_spi.dr), "DMA target");
    if (!start) return;
    dma.active = true;
    dma.from = (const void *)from;
    dma.count = count;
    dma.size = c->size;
}

// PIO. The driver asks for the FIFO state before each byte and at the end, so
// that is when the byte written since the last question is picked up.
fake_pio_t fake_pio;
static bool byte_expected, sm_running;
static uint16_t program[2];

static uint threshold(void) { return fake_pio.sm[2].shiftctrl >> PIO_SM0_SHIFTCTRL_PULL_THRESH_LSB & 31; }
static void take_byte(void) {
    if (byte_expected) panel_byte(*(uint8_t *)&fake_pio.txf[2]);
    byte_expected = false;
}
int pio_add_program(PIO pio, const pio_program_t *p) {
    CHECK(pio == pio0 && p->length == 2, "PIO program");
    memcpy(program, p->instructions, sizeof program);
    return 30;
}
int pio_claim_unused_sm(PIO pio, bool required) { return (void)pio, (void)required, 2; }
pio_sm_config pio_get_default_sm_config(void) { return (pio_sm_config){0}; }
void sm_config_set_wrap(pio_sm_config *c, uint target, uint wrap) { (void)c; CHECK(target == 30 && wrap == 31, "wrap"); }
void sm_config_set_sideset(pio_sm_config *c, uint bits, bool optional, bool pindirs) {
    (void)c; CHECK(bits == 1 && !optional && !pindirs, "side-set");
}
void sm_config_set_sideset_pins(pio_sm_config *c, uint pin) { (void)c; CHECK(pin == LCD_PIN_SCK, "SCK pin"); }
void sm_config_set_out_pins(pio_sm_config *c, uint pin, uint n) { (void)c; CHECK(pin == LCD_PIN_MOSI && n == 1, "MOSI pin"); }
void sm_config_set_fifo_join(pio_sm_config *c, int join) { (void)c, (void)join; }
void sm_config_set_out_shift(pio_sm_config *c, bool right, bool autopull, uint n) {
    CHECK(!right && autopull, "must send the top bit first");
    c->threshold = n;
}
void pio_sm_set_pins_with_mask(PIO pio, uint sm, uint32_t v, uint32_t mask) { (void)pio, (void)sm, (void)v, (void)mask; }
void pio_sm_set_consecutive_pindirs(PIO pio, uint sm, uint pin, uint n, bool out) { (void)pio, (void)sm, (void)pin, (void)n, (void)out; }
void pio_gpio_init(PIO pio, uint pin) { (void)pio, (void)pin; }
void pio_sm_init(PIO pio, uint sm, uint offset, const pio_sm_config *c) {
    CHECK(pio == pio0 && sm == 2 && offset == 30, "state machine");
    fake_pio.sm[2].shiftctrl = c->threshold << PIO_SM0_SHIFTCTRL_PULL_THRESH_LSB;
    word_bits = c->threshold;
}
static bool restarted;
void pio_sm_set_enabled(PIO pio, uint sm, bool enabled) {
    CHECK(pio == pio0 && sm == 2 && cs_level && !dma.active, "state machine stopped or started during a transfer");
    if (enabled && threshold() != word_bits) {
        CHECK(restarted, "word width changed without a restart: old bits would be sent");
        word_bits = threshold();
    }
    restarted = false;
    sm_running = enabled;
}
void pio_sm_restart(PIO pio, uint sm) {
    (void)pio, (void)sm;
    CHECK(!sm_running, "restarted while running");
    restarted = true;
}
uint pio_get_dreq(PIO pio, uint sm, bool tx) { return pio == pio0 && sm == 2 && tx ? 7 : 0; }
bool pio_sm_is_tx_fifo_full(PIO pio, uint sm) {
    (void)pio, (void)sm;
    CHECK(sm_running && word_bits == 8 && !dma.active, "command byte while the port is not ready for it");
    take_byte();
    byte_expected = true;
    return false;
}
bool pio_sm_is_tx_fifo_empty(PIO pio, uint sm) {
    (void)pio, (void)sm;
    take_byte();
    return true;
}

// Hardware SPI
spi_inst_t fake_spi;
static uint spi_hz;
uint spi_init(spi_inst_t *spi, uint hz) {
    (void)spi;
    uint div = 2;
    while (sys_hz / div > hz) div += 2;
    word_bits = 8;
    return spi_hz = sys_hz / div;
}
void spi_set_format(spi_inst_t *spi, uint bits, int cpol, int cpha, int order) {
    (void)spi, (void)order;
    CHECK(cs_level && !dma.active, "SPI format changed during a transfer");
    CHECK(cpol == SPI_CPOL_1 && cpha == SPI_CPHA_1, "mode 3 is the one without gaps");
    word_bits = bits;
}
uint spi_get_dreq(spi_inst_t *spi, bool tx) { return (void)spi, tx ? 7 : 0; }
uint spi_get_baudrate(const spi_inst_t *spi) { return (void)spi, spi_hz; }
bool spi_is_busy(const spi_inst_t *spi) { return (void)spi, false; }
bool spi_is_readable(const spi_inst_t *spi) { return (void)spi, false; }
int spi_write_blocking(spi_inst_t *spi, const uint8_t *data, size_t len) {
    (void)spi;
    CHECK(word_bits == 8 && !dma.active, "command byte while the port is not ready for it");
    for (size_t i = 0; i < len; i++) panel_byte(data[i]);
    return (int)len;
}

// ------------------------------------------------------------------ tests

static uint32_t expected[LCD_H][LCD_W];

static void check_picture(const char *what) {
    for (int y = 0; y < LCD_H; y++)
        for (int x = 0; x < LCD_W; x++)
            CHECK(gram[y][x] == expected[y][x], "%s: pixel %d,%d is %05X, not %05X", what, x, y,
                  (unsigned)gram[y][x], (unsigned)expected[y][x]);
}

static void test_clock(void) {
    static const struct {
        uint32_t sys, pio, spi;
    } want[] = {{125000000, 62500000, 62500000}, {200000000, 66666666, 50000000}, {150000000, 50000000, 37500000}};
    for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++) {
        sys_hz = want[i].sys;
        lcd_init();
        const uint32_t hz = lcd_bus_hz();
        CHECK(hz == (LCD_USE_PIO ? want[i].pio : want[i].spi), "%u Hz at a system clock of %u Hz", (unsigned)hz, (unsigned)sys_hz);
        if (LCD_USE_PIO) {
            const uint low = 1 + (program[0] >> 8 & 15), high = 1 + (program[1] >> 8 & 15);
            CHECK(sys_hz / (low + high) == hz, "program takes %u+%u cycles per bit", low, high);
            CHECK(!(program[0] & 0x1000) && (program[1] & 0x1000), "SCK must rise after the data bit is out");
        }
    }
    sys_hz = 200000000;
    lcd_init();
    printf("clock: OK\n");
}

// Both cores draw blocks into a random picture, each from buffers that it
// overwrites as soon as lcd_blit_wait() lets it, like the JPEG decoder does.
// `deep`: percentage of blocks with 3 bytes per pixel.
static void test_two_cores(int deep) {
    enum { BUFFERS = 4, PIXELS = 80 * 16 };
    static uint8_t buf[2][BUFFERS][PIXELS * 3] __attribute__((aligned(4)));
    static int next[2];
    const unsigned colmods = commands[0x3A];
    for (int i = 0; i < 10000; i++) {
        core = rnd() & 1;
        uint8_t *b = buf[core][next[core]];
        next[core] = (next[core] + 1) % BUFFERS;
        const int w = range(1, 80), h = range(1, 16), x = range(0, LCD_W - w);
        const int y = rnd() % 3 ? range(0, 14) * 16 : range(0, LCD_H - h);  // often the same rows again
        const bool is888 = range(1, 100) <= deep;
        for (int k = 0; k < PIXELS * 3; k += 4) *(uint32_t *)(void *)(b + k) = rnd();
        for (int k = 0; k < w * h; k++)
            expected[y + k / w][x + k % w] = is888 ? from_888(b + k * 3) : from_565(((uint16_t *)(void *)b)[k]);
        if (is888)
            lcd_blit_start888((uint16_t)x, (uint16_t)y, (uint16_t)w, (uint16_t)h, b);
        else
            lcd_blit_start16((uint16_t)x, (uint16_t)y, (uint16_t)w, (uint16_t)h, (uint16_t *)(void *)b);
        lcd_blit_wait(BUFFERS - 1);
    }
    core = 0, lcd_blit_finish();
    core = 1, lcd_blit_finish();
    CHECK(!dma.active, "transfers left");
    check_picture("two cores");
    CHECK(commands[0x2B] < commands[0x2A], "row addresses are sent even when they did not change");
    if (deep == 0 || deep == 100)
        CHECK(commands[0x3A] - colmods <= 1, "pixel format sent %u times without a change", commands[0x3A] - colmods);
    printf("two cores, %d%% deep colour: OK\n", deep);
}

// 8-bit big-endian strips (raw mode) in between 16-bit blocks.
static void test_both_widths(void) {
    static uint8_t strip[LCD_W * 51 * 2];
    static uint16_t block[64 * 16];
    core = 0;
    for (int i = 0; i < 400; i++) {
        const int h = range(1, 51), y = range(0, LCD_H - h);
        for (int k = 0; k < LCD_W * h; k++) {
            const uint16_t v = (uint16_t)rnd();
            strip[k * 2] = (uint8_t)(v >> 8), strip[k * 2 + 1] = (uint8_t)v;
            expected[y + k / LCD_W][k % LCD_W] = from_565(v);
        }
        lcd_blit_start(0, (uint16_t)y, LCD_W, (uint16_t)h, strip);
        const int bx = range(0, LCD_W - 64), by = range(0, LCD_H - 16);
        for (int k = 0; k < 64 * 16; k++) expected[by + k / 64][bx + k % 64] = from_565(block[k] = (uint16_t)rnd());
        lcd_blit_start16((uint16_t)bx, (uint16_t)by, 64, 16, block);
        lcd_blit_finish();
    }
    check_picture("both widths");
    printf("8-bit and 16-bit blits: OK\n");
}

// A core waits for its own blits only, and for no more of them than it asked.
static void test_waiting(void) {
    static uint16_t px[16] = {1, 2, 3};
    for (int own = 1; own <= 4; own++)
        for (int limit = 0; limit <= 4; limit++) {
            core = 0, lcd_blit_finish();
            core = 1, lcd_blit_finish();
            const unsigned before = transfers;
            for (int i = 0; i < own; i++) {  // own blits first, then the other core's
                core = 1, lcd_blit_start16(0, 0, 4, 4, px);
            }
            for (int i = 0; i < 4; i++) core = 0, lcd_blit_start16(8, 8, 4, 4, px);
            const unsigned done = transfers - before;  // by chance, meanwhile
            core = 1, lcd_blit_wait((unsigned)limit);
            const unsigned need = own > limit ? (unsigned)(own - limit) : 0;
            CHECK(transfers - before == (done > need ? done : need), "%d blits, limit %d: %u were sent", own, limit,
                  transfers - before);
        }
    core = 0, lcd_blit_finish();
    // Nobody waits: the queue has to hold the callers back itself.
    for (int i = 0; i < 200; i++) core = rnd() & 1, lcd_blit_start16(0, 0, 4, 4, px);
    core = 0, lcd_blit_finish();
    core = 1, lcd_blit_finish();
    const unsigned before = transfers;
    core = 0, lcd_blit_start16(3, 3, 0, 5, px);
    CHECK(transfers == before && !dma.active, "an empty blit was sent");
    (void)lcd_take_wait_us();
    CHECK(lcd_take_wait_us() == 0, "waiting time is not reset");
    printf("waiting: OK\n");
}

int main(void) {
    test_clock();
    test_two_cores(0);
    test_two_cores(100);
    test_two_cores(30);
    test_both_widths();
    test_waiting();
    printf("lcd tests (%s): OK\n", LCD_USE_PIO ? "PIO" : "hardware SPI");
    return 0;
}
