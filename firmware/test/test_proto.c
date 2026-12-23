// Host-side test of the wire protocol parser: gcc -I../src test_proto.c ../src/proto.c
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proto.h"

#define W 240
#define H 240
#define NSLOTS 4
#define SLOT (24 * 1024)
static uint8_t slots[NSLOTS][SLOT];
static bool busy[NSLOTS];
static bool release_on_frame = true;  // test harness frees slots right away

static int acquire(void *ctx, uint8_t **buf) {
    (void)ctx;
    for (int i = 0; i < NSLOTS; i++) {
        if (!busy[i]) {
            busy[i] = true;
            *buf = slots[i];
            return i;
        }
    }
    return -1;
}

static void reset_pool(void) { memset(busy, 0, sizeof busy); }

typedef struct {
    int frames, infos, stalls;
    proto_frame_t last;
    uint8_t first, final;
} result_t;

// Feed bytes in chunks of `chunk` (simulates USB FIFO reads of varying size).
static result_t feed(proto_t *p, const uint8_t *data, size_t len, size_t chunk) {
    result_t r = {0};
    size_t pos = 0;
    while (pos < len) {
        size_t avail = len - pos < chunk ? len - pos : chunk;
        while (avail) {
            uint8_t *dst;
            size_t want = proto_want(p, &dst);
            if (want == 0) {  // no free slot
                r.stalls++;
                return r;
            }
            size_t n = want < avail ? want : avail;
            memcpy(dst, data + pos, n);
            pos += n;
            avail -= n;
            proto_event_t ev = proto_commit(p, n);
            if (ev == PROTO_EV_FRAME) {
                r.frames++;
                r.last = p->frame;
                assert(p->frame.slot >= 0 && p->frame.data == slots[p->frame.slot]);
                assert(busy[p->frame.slot]);
                r.first = p->frame.data[0];
                r.final = p->frame.data[p->frame.len - 1];
                if (release_on_frame) busy[p->frame.slot] = false;
            } else if (ev == PROTO_EV_INFO) {
                r.infos++;
            }
        }
    }
    return r;
}

static void put16(uint8_t *o, uint16_t v) { o[0] = v & 0xff; o[1] = v >> 8; }

static size_t put_raw(uint8_t *out, uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t fill) {
    memcpy(out, "PSF1", 4);
    put16(out + 4, x);
    put16(out + 6, y);
    put16(out + 8, w);
    put16(out + 10, h);
    size_t px = (size_t)w * h * 2;
    memset(out + 12, fill, px);
    return 12 + px;
}

static size_t put_jpeg(uint8_t *out, uint16_t x, uint16_t y, uint32_t len, uint8_t fill) {
    memcpy(out, "PSJ1", 4);
    put16(out + 4, x);
    put16(out + 6, y);
    out[8] = len & 0xff;
    out[9] = (len >> 8) & 0xff;
    out[10] = (len >> 16) & 0xff;
    out[11] = len >> 24;
    memset(out + 12, fill, len);
    out[12 + len - 1] = (uint8_t)(fill + 1);  // distinct last byte
    return 12 + len;
}

int main(void) {
    uint8_t *s = malloc(16 * (SLOT + 64));
    proto_t p;
    size_t chunks[] = {1, 7, 64, 4096, 1 << 20};

    for (size_t c = 0; c < sizeof chunks / sizeof chunks[0]; c++) {
        size_t chunk = chunks[c];
        size_t n;
        result_t r;
        release_on_frame = true;

        // 1) a raw frame split into strips that each fit a slot
        reset_pool();
        proto_init(&p, acquire, NULL, SLOT, W, H);
        n = 0;
        for (int y = 0; y < H; y += 51) n += put_raw(s + n, 0, y, W, y + 51 <= H ? 51 : H - y, 0x10 + y / 51);
        r = feed(&p, s, n, chunk);
        assert(r.frames == 5 && r.last.kind == PROTO_KIND_RAW);
        assert(r.last.y == 204 && r.last.h == 36 && r.last.len == W * 36 * 2);
        assert(r.first == 0x14 && r.final == 0x14);

        // 2) garbage + info + two JPEG halves
        reset_pool();
        proto_init(&p, acquire, NULL, SLOT, W, H);
        const char junk[] = "xxPSPSJ\x01zzPSF";
        memcpy(s, junk, sizeof junk - 1);
        n = sizeof junk - 1;
        memcpy(s + n, "PSI?", 4);
        n += 4;
        n += put_jpeg(s + n, 0, 0, 12345, 0x33);
        n += put_jpeg(s + n, 0, 128, 4321, 0x35);
        r = feed(&p, s, n, chunk);
        assert(r.infos == 1 && r.frames == 2);
        assert(r.last.kind == PROTO_KIND_JPEG && r.last.len == 4321 && r.last.y == 128);
        assert(r.first == 0x35 && r.final == 0x36);
        assert(!r.last.deep_color);

        // 2b) the same header with the other magic asks for 18-bit colour
        reset_pool();
        proto_init(&p, acquire, NULL, SLOT, W, H);
        n = put_jpeg(s, 0, 0, 777, 0x41);
        s[3] = '2';
        r = feed(&p, s, n, chunk);
        assert(r.frames == 1 && r.last.kind == PROTO_KIND_JPEG && r.last.len == 777 && r.last.deep_color);
        assert(!r.last.dither);
        n = put_jpeg(s, 0, 0, 776, 0x42);
        s[3] = '3';  // dithered as well
        r = feed(&p, s, n, chunk);
        assert(r.frames == 1 && r.last.len == 776 && r.last.deep_color && r.last.dither);
        n = put_jpeg(s, 0, 128, 778, 0x43);  // and only for that payload
        r = feed(&p, s, n, chunk);
        assert(r.frames == 1 && r.last.len == 778 && !r.last.deep_color && !r.last.dither && p.resyncs == 0);

        // 3) bad headers are skipped: rect off screen, raw too big for a slot,
        //    JPEG longer than a slot; the valid payload after them still parses
        reset_pool();
        proto_init(&p, acquire, NULL, SLOT, W, H);
        memcpy(s, "PSF1", 4);
        put16(s + 4, 200); put16(s + 6, 0); put16(s + 8, 100); put16(s + 10, 10);
        n = 12;
        memcpy(s + n, "PSF1", 4);
        put16(s + n + 4, 0); put16(s + n + 6, 0); put16(s + n + 8, W); put16(s + n + 10, H);
        n += 12;
        memcpy(s + n, "PSJ1\0\0\0\0\xff\xff\x01\x00", 12);  // len 0x1ffff > SLOT
        n += 12;
        n += put_jpeg(s + n, 0, 0, 2000, 0x55);
        r = feed(&p, s, n, chunk);
        assert(r.frames == 1 && r.last.kind == PROTO_KIND_JPEG && r.last.len == 2000);
        assert(p.resyncs > 0);

        // 4) a JPEG that exactly fills a slot is accepted
        reset_pool();
        proto_init(&p, acquire, NULL, SLOT, W, H);
        n = put_jpeg(s, 0, 0, SLOT, 0x66);
        r = feed(&p, s, n, chunk);
        assert(r.frames == 1 && r.last.len == SLOT);

        // 5) slots are held by the "decoders": the parser stalls when all four
        //    are busy and resumes into the slot that is freed
        reset_pool();
        release_on_frame = false;
        proto_init(&p, acquire, NULL, SLOT, W, H);
        n = 0;
        for (int i = 0; i < 6; i++) n += put_jpeg(s + n, 0, (i & 1) ? 128 : 0, 1000 + i, (uint8_t)(0x70 + i * 2));
        size_t consumed_frames = 0;
        r = feed(&p, s, n, chunk);
        consumed_frames += r.frames;
        assert(r.frames == 4 && r.stalls == 1);
        assert(proto_waiting_for_slot(&p) && proto_in_progress(&p));
        uint8_t *dst;
        assert(proto_want(&p, &dst) == 0);  // still nothing free
        busy[2] = false;                     // a decoder finishes slot 2
        size_t used = 0;
        for (int i = 0; i < 4; i++) used += 12 + 1000 + i;
        r = feed(&p, s + used, n - used, chunk);
        assert(r.frames == 1 && r.last.slot == 2 && r.last.len == 1004 && r.stalls == 1);
        busy[0] = false;
        used += 12 + 1004;
        r = feed(&p, s + used, n - used, chunk);
        assert(r.frames == 1 && r.last.slot == 0 && r.last.len == 1005 && r.stalls == 0);
        (void)consumed_frames;
        release_on_frame = true;

        // 6) zero padding between messages is skipped without counting a resync
        reset_pool();
        proto_init(&p, acquire, NULL, SLOT, W, H);
        n = put_jpeg(s, 0, 0, 1000, 0x80);
        s[n++] = 0;
        memcpy(s + n, "PSI?", 4);
        n += 4;
        s[n++] = 0;
        n += put_jpeg(s + n, 0, 128, 1001, 0x82);
        s[n++] = 0;
        r = feed(&p, s, n, chunk);
        assert(r.frames == 2 && r.infos == 1 && p.resyncs == 0 && !proto_in_progress(&p));

        // 7) reset in the middle of a payload hands the slot back to the caller
        reset_pool();
        proto_init(&p, acquire, NULL, SLOT, W, H);
        n = put_jpeg(s, 0, 0, 20000, 0x77);
        r = feed(&p, s, n / 2, chunk);
        assert(r.frames == 0 && proto_in_progress(&p) && !proto_waiting_for_slot(&p));
        int held = proto_reset(&p);
        assert(held == 0 && busy[0]);
        busy[held] = false;
        assert(!proto_in_progress(&p) && proto_reset(&p) == -1);
        n = put_jpeg(s, 0, 0, 20000, 0x78);
        r = feed(&p, s, n, chunk);
        assert(r.frames == 1 && r.first == 0x78);
    }
    free(s);
    puts("proto tests: OK");
    return 0;
}
