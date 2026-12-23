// pico-stream: receive frames over USB CDC and show them on a GC9A01 round LCD.
//
// The PC sends each frame as two JPEGs (top half, bottom half). Both cores
// decode at the same time and share the SPI bus (lcd.c serialises it):
//
//   core 0: USB -> parser -> free receive slot
//             top-half payloads    -> core 1 (via the inter-core FIFO)
//             bottom-half payloads -> decoded by core 0 itself, servicing USB
//                                     between blocks so receiving never stops
//   core 1: decodes top-half payloads
//
// Payloads are routed by position (y < LCD_H/2 -> core 1), so each region is
// always drawn in order by the same core. A whole-frame JPEG (y = 0) simply
// goes to core 1, as raw strips go to whichever core owns their region.
#include <stdio.h>

#include "config.h"
#include "hardware/clocks.h"
#include "hardware/sync.h"
#include "jpeg_frame.h"
#include "lcd.h"
#include "pico/bootrom.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"
#include "proto.h"
#include "tusb.h"

// Four receive slots: one being decoded by each core, two being received.
// One payload is half a JPEG frame (up to about 15 KB at 30 fps, never more
// than a slot), a whole JPEG frame, or one raw strip.
#define NSLOTS 4
#define SLOT_SIZE (24 * 1024)
#define RX_TIMEOUT_US 200000  // drop a half-received payload after 200 ms of silence

static uint8_t slots[NSLOTS][SLOT_SIZE] __attribute__((aligned(4)));
static proto_frame_t jobs[NSLOTS];
static volatile bool slot_busy[NSLOTS];
static proto_t proto;

// Payloads core 0 decodes itself, in arrival order (core 0 only).
// Each entry records how many jobs had been sent to core 1 before it, so core 0
// waits until core 1 has queued all of that frame's top half (y=0..127) for the
// LCD before it draws the bottom half (y=128..239). Blits go out in the order
// they were queued, so this eliminates the mid-screen seam while both cores
// stay overlapped on adjacent frames (top N+1 alongside bottom N).
static int q0[NSLOTS];
static uint32_t q0_c1_seq[NSLOTS];
static unsigned q0_head, q0_count;
static uint32_t c1_pushed;
static volatile uint32_t c1_done;

static absolute_time_t last_rx;

// Statistics, one set per core.
typedef struct {
    volatile uint32_t shown, jpeg_err, last_err;
    volatile uint64_t busy_us, wait_us;
} core_stats_t;
static core_stats_t stats[2];

#if PICO_RP2350
#define CHIP_NAME "rp2350"
#else
#define CHIP_NAME "rp2040"
#endif

// ---------------------------------------------------------------- both cores

// Draw one payload with this core's decoder, then give its slot back.
static void process(int core, int slot, void (*on_block)(void)) {
    proto_frame_t *f = &jobs[slot];
    core_stats_t *st = &stats[core];
    uint32_t t0 = time_us_32();
    if (f->kind == PROTO_KIND_RAW) {
        lcd_blit_start(f->x, f->y, f->w, f->h, f->data);
        lcd_blit_finish();
    } else {
        int err = jpeg_frame_show(core, f->data, f->len, f->x, f->y, f->deep_color, f->dither, on_block);
        if (err) {
            st->jpeg_err++;
            st->last_err = (uint32_t)err;
        }
    }
    st->busy_us += time_us_32() - t0;
    st->wait_us += lcd_take_wait_us();
    st->shown++;
    __dmb();
    slot_busy[slot] = false;
}

// ---------------------------------------------------------------- core 1

static void core1_main(void) {
    for (;;) {
        int slot = (int)multicore_fifo_pop_blocking();
        process(1, slot, NULL);
        __dmb();
        c1_done++;
    }
}

// ---------------------------------------------------------------- core 0

static int acquire_slot(void *ctx, uint8_t **buf) {
    (void)ctx;
    for (int i = 0; i < NSLOTS; i++) {
        if (!slot_busy[i]) {
            slot_busy[i] = true;
            *buf = slots[i];
            return i;
        }
    }
    return -1;
}

// Colour bars so you can check the wiring before the PC sends anything.
static void show_test_pattern(void) {
    static const uint16_t bars[] = {0xFFFF, 0xFFE0, 0x07FF, 0x07E0, 0xF81F, 0xF800, 0x001F, 0x0000};
    const int rows = SLOT_SIZE / (LCD_W * 2);
    uint8_t *buf = slots[0];
    for (int y = 0; y < rows; y++) {
        for (int x = 0; x < LCD_W; x++) {
            uint16_t c = bars[x * 8 / LCD_W];
            uint8_t *p = buf + (y * LCD_W + x) * 2;
            p[0] = c >> 8;
            p[1] = c & 0xFF;
        }
    }
    for (int y = 0; y < LCD_H; y += rows) {
        int h = LCD_H - y < rows ? LCD_H - y : rows;
        lcd_blit_start(0, (uint16_t)y, LCD_W, (uint16_t)h, buf);
        lcd_blit_finish();
    }
}

static void send_info(void) {
    uint32_t c0 = stats[0].shown, c1 = stats[1].shown;
    uint64_t b0 = stats[0].busy_us, b1 = stats[1].busy_us;
    uint64_t w0 = stats[0].wait_us, w1 = stats[1].wait_us;
    uint32_t shown = c0 + c1;
    uint32_t avg_us = shown ? (uint32_t)((b0 + b1) / shown) : 0;
    uint32_t wait_us = shown ? (uint32_t)((w0 + w1) / shown) : 0;
    uint32_t c0_avg_us = c0 ? (uint32_t)(b0 / c0) : 0;
    uint32_t c0_wait_us = c0 ? (uint32_t)(w0 / c0) : 0;
    uint32_t c1_avg_us = c1 ? (uint32_t)(b1 / c1) : 0;
    uint32_t c1_wait_us = c1 ? (uint32_t)(w1 / c1) : 0;
    char line[384];
    int n = snprintf(
        line, sizeof line,
        "PSTREAM 3 %dx%d %s fw=" PICO_PROGRAM_VERSION_STRING " sys=%luMHz spi=%u max=%u jpeg=1 dec=2 "
        "depth=18 chroma=444 dither=1 frames=%lu shown=%lu "
        "c0=%lu c1=%lu avg_us=%lu spi_wait_us=%lu c0_avg_us=%lu c0_wait_us=%lu "
        "c1_avg_us=%lu c1_wait_us=%lu ram=%d jpeg_err=%lu last_err=%lu resyncs=%lu\n",
        LCD_W, LCD_H, CHIP_NAME, (unsigned long)(clock_get_hz(clk_sys) / 1000000),
        (unsigned)lcd_bus_hz(), (unsigned)SLOT_SIZE,
        (unsigned long)proto.frames, (unsigned long)shown,
        (unsigned long)c0, (unsigned long)c1,
        (unsigned long)avg_us, (unsigned long)wait_us,
        (unsigned long)c0_avg_us, (unsigned long)c0_wait_us,
        (unsigned long)c1_avg_us, (unsigned long)c1_wait_us, PICO_COPY_TO_RAM,
        (unsigned long)(stats[0].jpeg_err + stats[1].jpeg_err),
        (unsigned long)(stats[1].last_err ? stats[1].last_err : stats[0].last_err),
        (unsigned long)proto.resyncs);
    tud_cdc_write(line, (uint32_t)n);
    tud_cdc_write_flush();
}

static void dispatch(const proto_frame_t *f) {
    jobs[f->slot] = *f;
    __dmb();
    if (f->y < LCD_H / 2) {
        c1_pushed++;
        multicore_fifo_push_blocking((uint32_t)f->slot);  // never full: <= NSLOTS jobs
    } else {
        unsigned idx = (q0_head + q0_count) % NSLOTS;
        q0[idx] = f->slot;
        q0_c1_seq[idx] = c1_pushed;
        q0_count++;
    }
}

// Service USB and move received bytes into slots. Called from the main loop
// and, while core 0 decodes, after every block it draws.
static void pump(void) {
    tud_task();

    uint32_t avail = tud_cdc_available();
    while (avail) {
        uint8_t *dst;
        size_t want = proto_want(&proto, &dst);
        if (want == 0) break;  // all slots busy: leave the data in the USB FIFO
        uint32_t n = tud_cdc_read(dst, want < avail ? (uint32_t)want : avail);
        if (n == 0) break;
        avail -= n;
        last_rx = get_absolute_time();

        proto_event_t ev = proto_commit(&proto, n);
        if (ev == PROTO_EV_FRAME) {
            dispatch(&proto.frame);
        } else if (ev == PROTO_EV_INFO) {
            send_info();
        }
    }

    if (proto_waiting_for_slot(&proto)) {
        last_rx = get_absolute_time();  // we are the slow side, not the PC
    } else if (proto_in_progress(&proto) &&
               absolute_time_diff_us(last_rx, get_absolute_time()) > RX_TIMEOUT_US) {
        int s = proto_reset(&proto);
        if (s >= 0) slot_busy[s] = false;
    }
}

// Opening the port at 1200 baud reboots into BOOTSEL mode for easy reflashing.
void tud_cdc_line_coding_cb(uint8_t itf, cdc_line_coding_t const *coding) {
    (void)itf;
    if (coding->bit_rate == 1200) reset_usb_boot(0, 0);
}

int main(void) {
    // The system clock is set up by the SDK before main(); see FastClock in
    // build.ps1 (PICO_USE_FASTEST_SUPPORTED_CLOCK).
    lcd_init();
    jpeg_frame_init();
    show_test_pattern();
    (void)lcd_take_wait_us();  // forget the boot test pattern

    proto_init(&proto, acquire_slot, NULL, SLOT_SIZE, LCD_W, LCD_H);
    multicore_launch_core1(core1_main);
    tud_init(0);
    last_rx = get_absolute_time();

    for (;;) {
        pump();
        if (q0_count && (int32_t)(c1_done - q0_c1_seq[q0_head]) >= 0) {
            int s = q0[q0_head];
            q0_head = (q0_head + 1) % NSLOTS;
            q0_count--;
            process(0, s, pump);
        }
    }
}
