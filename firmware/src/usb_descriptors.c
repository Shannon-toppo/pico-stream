// USB descriptors: a single CDC-ACM interface (shows up as a COM port).
#include <string.h>

#include "pico/unique_id.h"
#include "tusb.h"

// Raspberry Pi VID with the PIDs the Pico SDK uses for its own CDC stdio.
// The serial number starts with "PSTREAM-" so the PC can tell us apart.
#define USB_VID 0x2E8A
#if PICO_RP2040
#define USB_PID 0x000A
#else
#define USB_PID 0x0009
#endif

static const tusb_desc_device_t desc_device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = USB_VID,
    .idProduct = USB_PID,
    .bcdDevice = 0x0100,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};

uint8_t const *tud_descriptor_device_cb(void) { return (uint8_t const *)&desc_device; }

enum { ITF_NUM_CDC = 0, ITF_NUM_CDC_DATA, ITF_NUM_TOTAL };

#define EPNUM_CDC_NOTIF 0x81
#define EPNUM_CDC_OUT 0x02
#define EPNUM_CDC_IN 0x82
#define CONFIG_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN)

static const uint8_t desc_configuration[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, CONFIG_TOTAL_LEN, 0, 250),
    TUD_CDC_DESCRIPTOR(ITF_NUM_CDC, 4, EPNUM_CDC_NOTIF, 8, EPNUM_CDC_OUT, EPNUM_CDC_IN, 64),
};

uint8_t const *tud_descriptor_configuration_cb(uint8_t index) {
    (void)index;
    return desc_configuration;
}

static char serial_str[8 + 2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

static const char *const string_desc[] = {
    NULL,  // 0: language id (handled below)
    "pico-stream",
    "pico-stream GC9A01",
    serial_str,
    "pico-stream video",
};

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
    (void)langid;
    static uint16_t desc_str[48];
    size_t count;

    if (index == 0) {
        desc_str[1] = 0x0409;  // English (US)
        count = 1;
    } else {
        if (index >= sizeof string_desc / sizeof string_desc[0]) return NULL;
        if (index == 3 && serial_str[0] == '\0') {
            memcpy(serial_str, "PSTREAM-", 8);
            pico_get_unique_board_id_string(serial_str + 8, sizeof serial_str - 8);
        }
        const char *s = string_desc[index];
        count = strlen(s);
        if (count > 47) count = 47;
        for (size_t i = 0; i < count; i++) desc_str[1 + i] = (uint8_t)s[i];
    }
    desc_str[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * count + 2));
    return desc_str;
}
