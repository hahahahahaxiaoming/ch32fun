#ifndef AICE_USB_CONFIG_H
#define AICE_USB_CONFIG_H
#include "ch32fun.h"
#include "usb_defines.h"
#include "usb_aice.h"

#define FUSB_BUFFERS_NUMBER 4
#define FUSB_EP1_MODE USBFS_EP_MODE_TX
#define FUSB_EP2_MODE USBFS_EP_MODE_RX
#define FUSB_EP3_MODE USBFS_EP_MODE_TX
#define FUSB_SUPPORTS_SLEEP 0
#define FUSB_HID_INTERFACES 0
#define FUSB_USER_HANDLERS 1
#define FUSB_VDD_5V FUNCONF_USE_5V_VDD
/* USB endpoint DMA buffers live in RAM. Run protocol handling from flash. */
#define FUSB_FROM_RAM 0
#define FUSB_RESET_CALLBACK aice_usb_reset

static const uint8_t device_descriptor[] = {
    18,1,0,2,0,0,0,64, 0xfc,0x1c,0,0,
#if defined(CH32X033)
    0x30,0x03, /* USB device revision identifying the CH32X033 AICE firmware. */
#else
    0,0,
#endif
    0,1,0,1
};
static const uint8_t config_descriptor[] = {
    9,2,39,0,1,1,0,0x80,50,
    9,4,0,0,3,0xff,0,0,0,
    7,5,0x81,3,4,0,10,
    7,5,0x02,2,64,0,0,
    7,5,0x83,2,64,0,0,
};
static const uint8_t language[] = {4,3,9,4};
static const struct { uint8_t len,type; uint16_t text[sizeof("AndeShape AICE")-1]; } product =
    {sizeof(product),3,u"AndeShape AICE"};

static const struct descriptor_list_struct {
    uint32_t lIndexValue;
    const uint8_t *addr;
    uint8_t length;
} descriptor_list[] = {
    {0x100,device_descriptor,sizeof(device_descriptor)},
    {0x200,config_descriptor,sizeof(config_descriptor)},
    {0x300,language,sizeof(language)},
    {0x04090301,(const uint8_t *)&product,sizeof(product)},
};
#define DESCRIPTOR_LIST_ENTRIES (sizeof(descriptor_list)/sizeof(descriptor_list[0]))
#endif
