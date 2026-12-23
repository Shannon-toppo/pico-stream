// pico-stream wire protocol (PC -> Pico), parsed without copying payloads twice.
//
// Raw:    "PSF1" | x:u16le | y:u16le | w:u16le | h:u16le | w*h*2 bytes RGB565 big-endian
// JPEG:   "PSJ1" | x:u16le | y:u16le | len:u32le          | len bytes baseline JPEG
//         "PSJ2"   the same, but shown with 18 instead of 16 bits per pixel; only
//                  these may be 4:4:4 instead of 4:2:0
//         "PSJ3"   the same as PSJ2, but dithered
// Info:   "PSI?"  -> Pico answers one text line ("PSTREAM ...\n")
// Zero bytes between messages are padding and ignored (the PC adds one when a
// write would otherwise be an exact multiple of the 64-byte USB packet size).
//
// Every header is 12 bytes. A payload must fit in one receive slot
// (max_payload); the PC splits frames into several payloads to stay under it.
// When a header has been accepted the parser asks the caller for a free slot
// (acquire callback) and writes the payload straight into it.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PROTO_HDR_LEN 12

typedef enum {
    PROTO_EV_NONE = 0,
    PROTO_EV_FRAME,  // a complete payload is in proto.frame
    PROTO_EV_INFO,   // host asked who we are
} proto_event_t;

typedef enum {
    PROTO_KIND_RAW = 0,
    PROTO_KIND_JPEG,
} proto_kind_t;

typedef struct {
    proto_kind_t kind;
    int slot;                 // receive slot holding the payload (from acquire)
    uint8_t *data;
    uint32_t len;
    uint16_t x, y, w, h;      // w/h are 0 for JPEG (taken from the image)
    bool deep_color;          // JPEG only: show it with 18 bits per pixel
    bool dither;              // only with deep_color
} proto_frame_t;

// Return a free slot index and its buffer, or -1 if none is free right now
// (the parser then waits; call proto_want again later).
typedef int (*proto_acquire_fn)(void *ctx, uint8_t **buf);

typedef struct {
    // configuration
    proto_acquire_fn acquire;
    void *ctx;
    uint32_t max_payload;
    uint16_t disp_w, disp_h;

    // receive state
    uint8_t hdr[PROTO_HDR_LEN];
    size_t hdr_len;
    bool need_slot;           // header accepted, waiting for a free slot
    bool in_payload;
    uint32_t got;
    uint8_t *rx_buf;
    proto_frame_t rx;

    // last completed payload (valid after PROTO_EV_FRAME)
    proto_frame_t frame;

    // counters
    uint32_t frames, resyncs;
} proto_t;

void proto_init(proto_t *p, proto_acquire_fn acquire, void *ctx, uint32_t max_payload,
                uint16_t disp_w, uint16_t disp_h);

// Where the next bytes should go, and at most how many. Returns 0 while the
// parser waits for a free slot.
size_t proto_want(proto_t *p, uint8_t **dst);

// Tell the parser that n bytes (n <= proto_want) were written to dst.
proto_event_t proto_commit(proto_t *p, size_t n);

// True while part of a header or payload has been received (also while
// waiting for a slot).
bool proto_in_progress(const proto_t *p);

// True while a complete header waits for a free slot (not a stalled sender).
bool proto_waiting_for_slot(const proto_t *p);

// Drop any partial header/payload (e.g. after a receive timeout). The caller
// owns any slot that was acquired: proto_reset returns its index, or -1.
int proto_reset(proto_t *p);
