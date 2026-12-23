// Tests that need the real hardware. Build and flash with
//   .\build.ps1 -FastClock -Ram -DeviceTest
// and start with run_device_test.py (or send "r" from a serial terminal).
//
// 1. The decoder's assembly gives exactly the pixels and errors of the C
//    version, which test_jpeg420.c checks on the PC, also for damaged JPEGs.
// 2. The panel receives what the driver sends at the configured SPI clock. The
//    GC9A01 cannot return its pixels, but register 36h can be read back.
#include <stdio.h>

#include "../src/lcd.c"
#include "../src/jpeg420.h"
#include "jpeg_maker.h"
#include "pico/stdio_usb.h"

void portable_init(void);
int portable_decode(jpeg420_t *j, uint8_t *data, uint32_t len, int max_h, jpeg420_format_t format,
                    const jpeg420_sink_t *sink);

static int failures;

// ------------------------------------------------------------------ decoder

#define JPG_MAX (24 * 1024)
static uint8_t master[JPG_MAX + 2048] __attribute__((aligned(4)));
static uint8_t work[JPG_MAX + 2048] __attribute__((aligned(4)));
static jpeg420_t fast_decoder, portable_decoder;
static uint32_t hash;
static jpeg420_format_t format;

static void span(void *ctx, int y, int h, int *lo, int *hi) {
    (void)ctx, (void)h;
    *lo = y / 4;  // some blocks on the left are invisible
    *hi = 239;
}

static void draw(void *ctx, int x, int y, int w, int h, void *px) {
    (void)ctx;
    uint32_t sum = hash ^ (uint32_t)(x | y << 10 | w << 20);
    const uint16_t *p = px;
    for (int i = 0; i < w * h / 2 * JPEG420_BYTES_PER_PIXEL(format); i++) sum = (sum ^ p[i]) * 16777619u;
    hash = sum;
}

typedef int (*decode_fn)(jpeg420_t *, uint8_t *, uint32_t, int, jpeg420_format_t, const jpeg420_sink_t *);

static uint32_t run(decode_fn decode, jpeg420_t *j, uint32_t len, int *err, uint32_t *us) {
    static const jpeg420_sink_t sink = {span, draw, NULL};
    memcpy(work, master, sizeof work);
    hash = 2166136261u;
    const uint32_t t = time_us_32();
    *err = decode(j, work, len, 240, format, &sink);
    *us += time_us_32() - t;
    return hash;
}

static void test_decoder(int images) {
    enum { KINDS = 5 };
    static const char *const kinds[KINDS] = {"4:2:0 to RGB565", "4:2:0 to RGB888", "4:4:4 to RGB888",
                                             "4:2:0 to RGB888, dithered", "4:4:4 to RGB888, dithered"};
    uint32_t rng = 20260101, us_fast[KINDS] = {0}, us_portable[KINDS] = {0};
    int same = 0, damaged = 0, refused = 0, skipped = 0;
    jpeg420_init();
    portable_init();
    for (int i = 0; i < images; i++) {
        const int kind = i / JM_STYLES % KINDS;
        format = kind > 2 ? JPEG420_RGB888_DITHERED : kind ? JPEG420_RGB888 : JPEG420_RGB565;
        const jm_spec_t s = {jm_range(&rng, 1, 240), jm_range(&rng, 1, 128), jm_range(&rng, 0, 1) * jm_range(&rng, 1, 30),
                             (jm_style_t)(i % JM_STYLES), (jm_tables_t)(i / JM_STYLES / KINDS % JM_TABLES), jm_rand(&rng),
                             kind == 2 || kind == 4 ? 8 : 16};
        uint32_t len = jm_make(&s, master, JPG_MAX, NULL, NULL);
        if (len > JPG_MAX) {
            skipped++;
            continue;
        }
        const bool damage = jm_range(&rng, 0, 2) == 2;
        if (damage) len = jm_damage(&rng, master, len), damaged++;
        for (uint32_t k = len; k < sizeof master; k++) master[k] = (uint8_t)jm_rand(&rng);
        int err_fast, err_portable;
        const uint32_t a = run(jpeg420_decode, &fast_decoder, len, &err_fast, &us_fast[kind]);
        const uint32_t b = run(portable_decode, &portable_decoder, len, &err_portable, &us_portable[kind]);
        if (err_fast) refused++;
        if (a == b && err_fast == err_portable && (damage || err_fast == JPEG420_OK)) {
            same++;
            continue;
        }
        failures++;
        printf("FAILED image %d (%s %dx%d restart %d style %d tables %d seed %lu%s): errors %d and %d, hashes %08lX and %08lX\n",
               i, kinds[kind], s.width, s.height, s.restart, s.style, s.tables, (unsigned long)s.seed, damage ? ", damaged" : "",
               err_fast, err_portable, (unsigned long)a, (unsigned long)b);
        if (failures > 5) return;
    }
    printf("decoder: %d images identical to the C version (%d of them damaged, %d refused, %d too large to test)\n", same,
           damaged, refused, skipped);
    for (int f = 0; f < KINDS; f++)
        printf("decoder: %s %lu ms, C version %lu ms\n", kinds[f], (unsigned long)(us_fast[f] / 1000),
               (unsigned long)(us_portable[f] / 1000));
}

// ------------------------------------------------------------------ SPI link

// Slow bit-banged access to the panel's registers, to check what arrived.
static void slow_begin(uint8_t c) {
    static const uint pins[] = {LCD_PIN_SCK, LCD_PIN_MOSI};
    for (int i = 0; i < 2; i++) {
        gpio_put(pins[i], 0);
        gpio_set_dir(pins[i], GPIO_OUT);
        gpio_set_function(pins[i], GPIO_FUNC_SIO);
    }
    dc(0);
    cs(0);
    for (int i = 7; i >= 0; i--) {
        gpio_put(LCD_PIN_MOSI, c >> i & 1);
        busy_wait_at_least_cycles(40);
        gpio_put(LCD_PIN_SCK, 1);
        busy_wait_at_least_cycles(40);
        gpio_put(LCD_PIN_SCK, 0);
    }
    dc(1);
}

static void slow_end(void) {
    cs(1);
    gpio_set_dir(LCD_PIN_MOSI, GPIO_OUT);
    for (int pin = 0; pin < 2; pin++) {
#if LCD_USE_PIO
        pio_gpio_init(BUS_PIO, pin ? LCD_PIN_MOSI : LCD_PIN_SCK);
#else
        gpio_set_function(pin ? LCD_PIN_MOSI : LCD_PIN_SCK, GPIO_FUNC_SPI);
#endif
    }
}

static uint8_t read_register(uint8_t c) {
    uint8_t v = 0;
    slow_begin(c);
    gpio_set_dir(LCD_PIN_MOSI, GPIO_IN);
    for (int i = 0; i < 8; i++) {
        busy_wait_at_least_cycles(60);
        v = (uint8_t)(v << 1 | gpio_get(LCD_PIN_MOSI));
        gpio_put(LCD_PIN_SCK, 1);
        busy_wait_at_least_cycles(40);
        gpio_put(LCD_PIN_SCK, 0);
    }
    slow_end();
    return v;
}

static void write_register_slowly(uint8_t c, uint8_t v) {
    slow_begin(c);
    for (int i = 7; i >= 0; i--) {
        gpio_put(LCD_PIN_MOSI, v >> i & 1);
        busy_wait_at_least_cycles(40);
        gpio_put(LCD_PIN_SCK, 1);
        busy_wait_at_least_cycles(40);
        gpio_put(LCD_PIN_SCK, 0);
    }
    slow_end();
}

// 36h (memory access control): bits 7..2 are free to use and appear in 0Bh.
static bool arrived(uint8_t v) { return ((read_register(0x0B) ^ v) & 0xFC) == 0; }

static void test_link(int writes, int bursts) {
    static uint16_t words[1024];
    uint32_t rng = 4711;
    lcd_init();
    printf("SPI: %lu Hz, %s\n", (unsigned long)lcd_bus_hz(), LCD_USE_PIO ? "PIO" : "hardware SPI");
    int bad = 0;
    for (int i = 0; i < 100; i++) {
        const uint8_t v = (uint8_t)jm_rand(&rng);
        write_register_slowly(0x36, v);
        if (!arrived(v)) bad++;
    }
    if (bad) {
        printf("SPI: SKIPPED, this panel module cannot be read back\n");
        lcd_init();
        return;
    }
    static const uint8_t formats[] = {COLMOD_18BIT, COLMOD_16BIT};
    for (int i = 0; i < 2; i++) {  // 3Ah appears in the lower bits of 0Ch
        cmd_locked(0x3A, &formats[i], 1);
        if ((read_register(0x0C) & 7) == formats[i]) continue;
        failures++;
        printf("FAILED: the panel does not accept pixel format %02Xh\n", formats[i]);
    }
    for (int i = 0; i < writes; i++) {
        const uint8_t v = (uint8_t)jm_rand(&rng);
        cmd_locked(0x36, &v, 1);
        if (!arrived(v)) bad++;
    }
    printf("SPI: %d of %d register writes wrong\n", bad, writes);

    // The register keeps the last byte of a long transfer. A single clock
    // edge too few or too many anywhere in its 16384 bits shifts that byte.
    int bad_bursts = 0;
    dma_channel_set_irq0_enabled((uint)dma_ch, false);
    for (int i = 0; i < 1024; i++) words[i] = (uint16_t)jm_rand(&rng);
    for (int i = 0; i < bursts; i++) {
        for (int k = 0; k < 8; k++) words[jm_rand(&rng) % 1024] = (uint16_t)jm_rand(&rng);
        words[1023] = (uint16_t)jm_rand(&rng);
        cmd_locked(0x36, NULL, 0);
        bus_set_bits(true);
        dc(1);
        cs(0);
        dma_channel_configure((uint)dma_ch, &dma_cfg16, bus_tx_reg(), words, dma_encode_transfer_count(1024), true);
        dma_channel_wait_for_finish_blocking((uint)dma_ch);
        bus_wait_idle();
        cs(1);
        if (!arrived((uint8_t)words[1023])) bad_bursts++;
    }
    dma_channel_acknowledge_irq0((uint)dma_ch);
    dma_channel_set_irq0_enabled((uint)dma_ch, true);
    printf("SPI: %d of %d long transfers wrong\n", bad_bursts, bursts);
    if (bad || bad_bursts) {
        failures++;
        printf("FAILED: lower LCD_SPI_HZ in config.h or shorten the wires\n");
    }
    lcd_init();
}

int main(void) {
    stdio_init_all();
    for (;;) {
        while (getchar_timeout_us(100000) != 'r') {
        }
        failures = 0;
        printf("system clock %lu Hz\n", (unsigned long)clock_get_hz(clk_sys));
        test_decoder(1000);
        test_link(20000, 2000);
        printf("device tests: %s\n", failures ? "FAILED" : "OK");
        stdio_flush();
    }
}
