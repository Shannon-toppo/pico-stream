#include "proto.h"

#include <string.h>

static const uint8_t MAGIC_RAW[4] = {'P', 'S', 'F', '1'};
static const uint8_t MAGIC_JPEG[4] = {'P', 'S', 'J', '1'};
static const uint8_t MAGIC_JPEG18[4] = {'P', 'S', 'J', '2'};
static const uint8_t MAGIC_DITHERED[4] = {'P', 'S', 'J', '3'};
static const uint8_t MAGIC_INFO[4] = {'P', 'S', 'I', '?'};

static uint16_t rd16(const uint8_t *b) { return (uint16_t)(b[0] | (b[1] << 8)); }
static uint32_t rd32(const uint8_t *b) {
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

void proto_init(proto_t *p, proto_acquire_fn acquire, void *ctx, uint32_t max_payload,
                uint16_t disp_w, uint16_t disp_h) {
    memset(p, 0, sizeof(*p));
    p->acquire = acquire;
    p->ctx = ctx;
    p->max_payload = max_payload;
    p->disp_w = disp_w;
    p->disp_h = disp_h;
    p->rx.slot = -1;
}

int proto_reset(proto_t *p) {
    int slot = p->in_payload ? p->rx.slot : -1;
    p->hdr_len = 0;
    p->need_slot = false;
    p->in_payload = false;
    p->got = 0;
    p->rx_buf = NULL;
    p->rx.slot = -1;
    return slot;
}

bool proto_in_progress(const proto_t *p) { return p->in_payload || p->need_slot || p->hdr_len > 0; }

bool proto_waiting_for_slot(const proto_t *p) { return p->need_slot; }

size_t proto_want(proto_t *p, uint8_t **dst) {
    if (p->need_slot) {
        int slot = p->acquire(p->ctx, &p->rx_buf);
        if (slot < 0) {
            *dst = NULL;
            return 0;
        }
        p->rx.slot = slot;
        p->need_slot = false;
        p->in_payload = true;
        p->got = 0;
    }
    if (p->in_payload) {
        *dst = p->rx_buf + p->got;
        return p->rx.len - p->got;
    }
    *dst = p->hdr + p->hdr_len;
    // Read the magic one byte at a time so we can slide over garbage.
    return p->hdr_len < 4 ? 1 : PROTO_HDR_LEN - p->hdr_len;
}

static void drop_first_byte(proto_t *p) {
    memmove(p->hdr, p->hdr + 1, p->hdr_len - 1);
    p->hdr_len--;
    p->resyncs++;
}

// Validate a complete 12-byte header and fill p->rx. False if it is bogus.
static bool parse_header(proto_t *p) {
    proto_frame_t f = {0};
    f.slot = -1;
    f.x = rd16(p->hdr + 4);
    f.y = rd16(p->hdr + 6);
    if (memcmp(p->hdr, MAGIC_RAW, 4) == 0) {
        f.kind = PROTO_KIND_RAW;
        f.w = rd16(p->hdr + 8);
        f.h = rd16(p->hdr + 10);
        if (f.w == 0 || f.h == 0 || (uint32_t)f.x + f.w > p->disp_w ||
            (uint32_t)f.y + f.h > p->disp_h)
            return false;
        f.len = (uint32_t)f.w * f.h * 2;
    } else {
        f.kind = PROTO_KIND_JPEG;
        f.dither = memcmp(p->hdr, MAGIC_DITHERED, 4) == 0;
        f.deep_color = f.dither || memcmp(p->hdr, MAGIC_JPEG18, 4) == 0;
        f.len = rd32(p->hdr + 8);
        if (f.x >= p->disp_w || f.y >= p->disp_h || f.len < 4) return false;
    }
    if (f.len > p->max_payload) return false;
    p->rx = f;
    return true;
}

proto_event_t proto_commit(proto_t *p, size_t n) {
    if (p->in_payload) {
        p->got += (uint32_t)n;
        if (p->got < p->rx.len) return PROTO_EV_NONE;
        p->frame = p->rx;
        p->frame.data = p->rx_buf;
        p->frames++;
        p->in_payload = false;  // the slot now belongs to the caller
        proto_reset(p);
        return PROTO_EV_FRAME;
    }

    p->hdr_len += n;
    // Re-examine the header buffer until it is either incomplete or accepted.
    for (;;) {
        if (p->hdr_len > 0 && p->hdr[0] == 0x00) {  // padding between messages
            memmove(p->hdr, p->hdr + 1, p->hdr_len - 1);
            p->hdr_len--;
            continue;
        }
        if (p->hdr_len < 4) return PROTO_EV_NONE;
        if (memcmp(p->hdr, MAGIC_INFO, 4) == 0) {
            // Keep anything that arrived after the info request.
            memmove(p->hdr, p->hdr + 4, p->hdr_len - 4);
            p->hdr_len -= 4;
            return PROTO_EV_INFO;
        }
        if (memcmp(p->hdr, MAGIC_RAW, 4) != 0 && memcmp(p->hdr, MAGIC_JPEG, 4) != 0 &&
            memcmp(p->hdr, MAGIC_JPEG18, 4) != 0 && memcmp(p->hdr, MAGIC_DITHERED, 4) != 0) {
            drop_first_byte(p);
            continue;
        }
        if (p->hdr_len < PROTO_HDR_LEN) return PROTO_EV_NONE;
        if (!parse_header(p)) {
            drop_first_byte(p);
            continue;
        }
        p->hdr_len = 0;
        p->need_slot = true;  // proto_want acquires the slot
        return PROTO_EV_NONE;
    }
}
