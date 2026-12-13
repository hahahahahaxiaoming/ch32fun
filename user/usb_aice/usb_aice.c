#include <string.h>
#include "fsusb.h"
#include "usb_aice.h"
#include "aice_protocol.h"
#include "../usb_bootloader/boot_config.h"

enum { AICE_EP_OUT = 2, AICE_EP_IN = 3 };

// Vendor setup request 0x5a reads the first bulk OUT packet since bus reset.
static uint8_t first_packet[AICE_BULK_PACKET_SIZE + 1];
static uint8_t capture[AICE_BULK_PACKET_SIZE + 1];

static const uint8_t enter_boot_request[] = {0x80, 'B', 'O', 'O', 'T', 1};
static uint8_t enter_boot_reply[] __attribute__((aligned(4))) = {0x80, 0};
enum BootState { BOOT_IDLE, BOOT_REQUESTED, BOOT_REPLY_SENT, BOOT_ACKED };
static volatile enum BootState boot_state;


void aice_usb_reset(void)
{
    first_packet[0] = 0;
    boot_state = BOOT_IDLE;
    aice_reset();
}

int HandleSetupCustom(struct _USBState *ctx, int code)
{
#if AICE_PROFILE
    if (code == 0x5c && ctx->USBFS_SetupReqType == 0xc0 && ctx->USBFS_IndexValue == 0) {
        const unsigned length = aice_profile_read(capture);
        ctx->pCtrlPayloadPtr = capture;
        return ctx->USBFS_SetupReqLen < length ? ctx->USBFS_SetupReqLen : length;
    }
#endif
    if ((code != 0x5a && code != 0x5b) || ctx->USBFS_SetupReqType != 0xc0 || ctx->USBFS_IndexValue != 0)
        return 0;

    const uint8_t *packet = code == 0x5a ? first_packet : aice_first_unhandled();
    unsigned length = packet[0] + 1U;
    memcpy(capture, packet, length);
    ctx->pCtrlPayloadPtr = capture;
    return ctx->USBFS_SetupReqLen < length ? ctx->USBFS_SetupReqLen : length;
}


void HandleDataOut(struct _USBState *ctx, int ep, uint8_t *data, int len)
{
    (void)ctx;
    if (ep != AICE_EP_OUT)
        return;
    if (!(USBFS->INT_ST & RB_UIS_TOG_OK)) {
        UEP_CTRL_RX(AICE_EP_OUT) ^= USBFS_UEP_R_TOG;
        return;
    }
    if (len < 0 || len > AICE_BULK_PACKET_SIZE)
        return;
    if (len > 0 && first_packet[0] == 0) {
        memcpy(first_packet + 1, data, (unsigned)len);
        first_packet[0] = (uint8_t)len;
    }
    if (boot_state != BOOT_IDLE)
        return;
    if (!aice_receiving() && len == sizeof(enter_boot_request) &&
        memcmp(data, enter_boot_request, sizeof(enter_boot_request)) == 0) {
        boot_state = BOOT_REQUESTED;
        return;
    }
    aice_receive(data, (unsigned)len);
}

void usb_aice_init(void)
{
#if defined(CH32X033)
    RCC->APB1PCENR |= RCC_APB1Periph_PWR;
    PWR->CTLR |= PWR_CTLR_PVDE;
#endif
    USBFSSetup();
}

void usb_aice_poll(void)
{
    const uint32_t now = SysTick->CNTL;
    const unsigned configured = USBFSCTX.USBFS_DevConfig;
    if (boot_state == BOOT_IDLE && !aice_work_due(now, configured)) {
        if (configured)
            aice_idle_clock();
        return;
    }

    NVIC_DisableIRQ(USB_IRQn);
    aice_service_timers(SysTick->CNTL, USBFSCTX.USBFS_DevConfig && boot_state == BOOT_IDLE);
    if (boot_state == BOOT_ACKED) {
#if defined(CH32X033)
        __disable_irq();
        USBFS->BASE_CTRL = USBFS_UC_RESET_SIE | USBFS_UC_CLR_ALL;
        AFIO->CTLR &= ~(USB_IOEN | UDP_PUE_MASK | UDM_PUE_MASK);
        GPIOC->CFGXR = (GPIOC->CFGXR & ~(0xfu << 4)) | (GPIO_CFGLR_IN_FLOAT << 4);
        BOOT_SOFT_REQUEST[0] = BOOT_SOFT_REQUEST_MAGIC;
        BOOT_SOFT_REQUEST[1] = ~BOOT_SOFT_REQUEST_MAGIC;
        __asm__ volatile("fence iorw, iorw" ::: "memory");
        NVIC_SystemReset();
#else
        USBFSReset();
        __disable_irq();
        R8_GLOB_RESET_KEEP = BOOT_REQUEST_MARKER;
        SYS_SAFE_ACCESS(R8_RST_WDOG_CTRL |= RB_SOFTWARE_RESET;);
#endif
        for (;;) {}
    }
    if (USBFSCTX.USBFS_DevConfig) {
        if (boot_state == BOOT_REQUESTED &&
            USBFS_SendEndpointNEW(AICE_EP_IN, enter_boot_reply, sizeof(enter_boot_reply), 0) == 0) {
            boot_state = BOOT_REPLY_SENT;
        } else if (boot_state == BOOT_IDLE && !USBFSCTX.endpoints[AICE_EP_IN].busy) {
            unsigned length;
            uint8_t *reply = aice_reply(&length);
            if (length && USBFS_SendEndpointNEW(AICE_EP_IN, reply, length, 0) == 0)
                aice_reply_sent(reply);
        }
    }
    NVIC_EnableIRQ(USB_IRQn);
}

int HandleInRequest(struct _USBState *ctx, int ep, uint8_t *data, int len)
{
    (void)ctx;
    if (ep == AICE_EP_IN && boot_state == BOOT_REPLY_SENT)
        boot_state = BOOT_ACKED;
    (void)data;
    (void)len;
    return 0;
}
