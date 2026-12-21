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

// Large RX FIFO so USB keeps receiving while the main loop is busy.
#define CFG_TUD_CDC_RX_BUFSIZE 4096
#define CFG_TUD_CDC_TX_BUFSIZE 512

// Size of one OUT transfer. The CDC driver re-arms the endpoint only from
// tud_task(), so with 64 bytes (one USB packet) the link carries just one
// packet per tud_task() call -- about 80 KB/s while core 0 is decoding and
// calls it once per drawn block. With 1 KB the RP2040 driver receives up to
// 16 packets in its interrupt handler before tud_task() has to step in.
// A transfer ends when it is full or the host sends a short packet; the PC
// keeps every write from being an exact multiple of 64 bytes so the tail of
// a write never waits in this buffer (see SerialSink.write in stream.py).
#define CFG_TUD_CDC_EP_BUFSIZE 1024
