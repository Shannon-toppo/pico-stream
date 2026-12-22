// TinyUSB configuration: one CDC (virtual COM port) interface, device mode.
#pragma once

#ifndef CFG_TUSB_RHPORT0_MODE
#define CFG_TUSB_RHPORT0_MODE OPT_MODE_DEVICE
#endif
#ifndef CFG_TUD_ENABLED
#define CFG_TUD_ENABLED 1
#endif
#ifndef CFG_TUSB_OS
#define CFG_TUSB_OS OPT_OS_PICO
#endif

#define CFG_TUD_ENDPOINT0_SIZE 64

#define CFG_TUD_CDC 1
#define CFG_TUD_MSC 0
#define CFG_TUD_HID 0
#define CFG_TUD_MIDI 0
#define CFG_TUD_VENDOR 0

#define CFG_TUD_CDC_TX_BUFSIZE 512

// Size of one OUT transfer. The RP2040 driver receives the packets of a transfer
// in its interrupt handler, but the CDC driver starts the next transfer only from
// tud_task(), which core 0 calls once per drawn block while it decodes. The link
// stands still in between, so transfers should be long: with 64 bytes (one USB
// packet) it carries about 80 KB/s, with 1 KB up to 0.85 MB/s, with 8 KB 0.95 MB/s.
// A transfer ends when it is full or the host sends a short packet; the PC
// keeps every write from being an exact multiple of 64 bytes so the tail of
// a write never waits in this buffer (see SerialSink.write in stream.py).
#define CFG_TUD_CDC_EP_BUFSIZE 8192

// RX FIFO. A new transfer starts only when a whole one fits, so with twice the
// size USB keeps receiving while the last transfer is being read out.
#define CFG_TUD_CDC_RX_BUFSIZE 16384
