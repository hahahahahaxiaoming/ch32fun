#ifndef BRIDGE_USB_IDENTITY_H
#define BRIDGE_USB_IDENTITY_H
#include "board.h"
#if BRIDGE_RS485
#define BRIDGE_USB_PRODUCT u"USB RS485"
#else
#define BRIDGE_USB_PRODUCT u"USB UART"
#endif
#define BRIDGE_UID_BYTES 5
#define BRIDGE_SERIAL_CHARS (2 * BRIDGE_UID_BYTES)
struct bridge_serial_descriptor {
    uint8_t length;
    uint8_t type;
    uint16_t text[BRIDGE_SERIAL_CHARS];
};
extern struct bridge_serial_descriptor bridge_serial;
void usb_identity_init(void);
#endif
