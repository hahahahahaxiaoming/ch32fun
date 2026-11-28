#include "fsusb.h"
#include "DAP_config.h"
#include "DAP.h"
#include "dap_validate.h"
#include "../usb_bootloader/boot_config.h"

static const uint8_t ms_compat[] = {
    40,0,0,0, 0,1, 4,0, 1,0,0,0,0,0,0,0,
    0,1,'W','I','N','U','S','B',0,0, 0,0,0,0,0,0,0,0, 0,0,0,0,0,0
};
static const struct __attribute__((packed)) {
    uint32_t length;
    uint16_t version,index,count;
    uint32_t section_length,type;
    uint16_t name_length,name[21];
    uint32_t data_length;
    uint16_t guid[40];
} ms_properties = {
    146,0x100,5,1,136,7,42,u"DeviceInterfaceGUIDs",80,
    u"{CDB3B5AD-293B-4663-AA36-1AAE46463776}\0"
};
_Static_assert(sizeof(ms_properties) == 146, "WCID properties size");

/* A slot remains occupied until its response has actually reached the host. */
/* Unadvertised spare capacity keeps OUT receptive to asynchronous Abort
 * when a conforming host has all advertised packets outstanding. */
#define SLOT_COUNT (2 * DAP_PACKET_COUNT)
/* USB full-speed bulk maximum packet size; a DAP packet may span several. */
#define USB_PACKET_MAX 64U
static uint8_t requests[SLOT_COUNT][DAP_PACKET_SIZE];
static uint8_t responses[SLOT_COUNT][DAP_PACKET_SIZE] __attribute__((aligned(4)));
/* Packet lengths, not slot indices: uint16_t holds the 512-byte configuration. */
static uint16_t request_len[SLOT_COUNT], response_len[SLOT_COUNT];
static volatile uint32_t received, processed, sent, epoch;
static volatile uint8_t tx_active, reset_pending;
/* Slot being filled by a multi-packet OUT transfer. */
static uint32_t rx_slot, rx_fill;
static uint8_t rx_partial;
/* Chunked IN transfer state for the response currently on the wire. */
static uint32_t tx_slot, tx_offset, tx_chunk;
/* Command/response working copies, kept out of the main stack so that the
 * 512-byte configuration still leaves room for the SWD call chain. */
static uint8_t request[DAP_PACKET_SIZE], response[DAP_PACKET_SIZE];
static volatile uint32_t milliseconds, last_activity;
static volatile uint8_t activity_seen;

static const uint8_t enter_boot_request[] = {ID_DAP_Vendor0, 'B', 'O', 'O', 'T', 1};
enum { BOOT_IDLE, BOOT_WAIT_ACK, BOOT_ACKED };
static volatile uint8_t boot_state;
static uint32_t boot_response_sequence;
static uint32_t boot_requested_at;

static void activity(void) { last_activity = milliseconds; activity_seen = 1; }
static void rx_enable(void) {
    unsigned occupied = received - sent + (rx_partial ? 1U : 0U);
    UEP_CTRL_RX(2) = (UEP_CTRL_RX(2) & ~USBFS_UEP_R_RES_MASK) |
        ((boot_state == BOOT_IDLE && occupied < SLOT_COUNT) ?
         USBFS_UEP_R_RES_ACK : USBFS_UEP_R_RES_NAK);
}
void dap_usb_reset(void) {
    DAP_TransferAbort = 1;
    ++epoch;
    received = processed = sent = 0;
    tx_active = 0;
    if (boot_state == BOOT_WAIT_ACK) boot_state = BOOT_IDLE;
    reset_pending = 1;
    PORT_OFF();
}
int HandleSetupCustom(struct _USBState *ctx, int code) {
    const uint8_t *p;
    unsigned length;
    uint16_t index = ctx->USBFS_IndexValue >> 16;
    uint16_t value = ctx->USBFS_IndexValue;
    if (code != DAP_MS_VENDOR_CODE || value != 0) return 0;
    if (ctx->USBFS_SetupReqType == 0xc0 && index == 4) {
        p = ms_compat; length = sizeof(ms_compat);
    } else if ((ctx->USBFS_SetupReqType == 0xc1 || ctx->USBFS_SetupReqType == 0xc0) && index == 5) {
        p = (const uint8_t *)&ms_properties; length = sizeof(ms_properties);
    } else return 0;
    ctx->pCtrlPayloadPtr = (uint8_t *)p;
    return ctx->USBFS_SetupReqLen < length ? ctx->USBFS_SetupReqLen : length;
}
void HandleDataOut(struct _USBState *ctx, int ep, uint8_t *data, int len) {
    (void)ctx;
    if (ep != 2) return;
    if (!(USBFS->INT_ST & RB_UIS_TOG_OK)) {
        UEP_CTRL_RX(2) ^= USBFS_UEP_R_TOG;
        return;
    }
    if (boot_state != BOOT_IDLE || len < 0 || (unsigned)len > USB_PACKET_MAX) return;
    activity();
    if (len == 0) {
        /* Zero-length packet terminates a transfer whose length was an exact
         * multiple of the USB maximum packet size. */
        if (rx_partial && rx_fill) {
            request_len[rx_slot] = rx_fill;
            ++received;
        }
        rx_partial = 0; rx_fill = 0;
        rx_enable();
        return;
    }
    if (!rx_partial) {
        /* Abort is a standalone one-byte command and has no response packet. */
        if ((unsigned)len == 1 && data[0] == ID_DAP_TransferAbort) {
            DAP_TransferAbort = 1;
            return;
        }
        if (received - sent >= SLOT_COUNT) { rx_enable(); return; }
        rx_slot = received % SLOT_COUNT;
        rx_fill = 0;
        rx_partial = 1;
    }
    if (rx_fill + (unsigned)len > DAP_PACKET_SIZE) {
        /* Larger than the advertised packet size: drop the fragment. */
        rx_partial = 0; rx_fill = 0;
        rx_enable();
        return;
    }
    memcpy(requests[rx_slot] + rx_fill, data, len);
    rx_fill += (unsigned)len;
    /* Short packet ends the transfer; a full buffer also publishes it so that
     * a missing zero-length packet cannot stall the queue. */
    if ((unsigned)len < USB_PACKET_MAX || rx_fill >= DAP_PACKET_SIZE) {
        request_len[rx_slot] = rx_fill;
        ++received;
        rx_partial = 0; rx_fill = 0;
    }
    rx_enable();
}
int HandleInRequest(struct _USBState *ctx, int ep, uint8_t *data, int len) {
    (void)data; (void)len;
    if (ep != 1 || !tx_active) return 0;
    tx_offset += tx_chunk;
    if (tx_offset < response_len[tx_slot]) {
        /* Continue the same response in the next USB packet. */
        unsigned remain = response_len[tx_slot] - tx_offset;
        unsigned n = remain > USB_PACKET_MAX ? USB_PACKET_MAX : remain;
        UEP_DMA(1) = (uintptr_t)(responses[tx_slot] + tx_offset);
        tx_chunk = n;
        return (int)n;
    }
    ++sent; tx_active = 0; activity(); rx_enable();
    if (boot_state == BOOT_WAIT_ACK && sent == boot_response_sequence) {
        boot_state = BOOT_ACKED;
        return 0;
    }
    /* fsusb toggles DATA0/1 and arms the returned length after this callback.
     * Keep the next completed response flowing even while main does SWD.
     * The slot stays immutable until its IN completion releases it. */
    if (ctx->USBFS_DevConfig && sent != processed &&
        !ctx->USBFS_errata_dont_send_endpoint_in_window && !ctx->USBFS_SetupReqLen) {
        unsigned slot = sent % SLOT_COUNT;
        unsigned remain = response_len[slot];
        unsigned n = remain > USB_PACKET_MAX ? USB_PACKET_MAX : remain;
        UEP_DMA(1) = (uintptr_t)responses[slot];
        tx_slot = slot; tx_offset = 0; tx_chunk = n; tx_active = 1;
        return (int)n;
    }
    return 0;
}
static void reboot_to_bootloader(void) __attribute__((noreturn));
static void reboot_to_bootloader(void) {
    PORT_OFF();
    USBFSReset();
    __disable_irq();
    R8_GLOB_RESET_KEEP = BOOT_REQUEST_MARKER;
    SYS_SAFE_ACCESS(R8_RST_WDOG_CTRL |= RB_SOFTWARE_RESET;);
    for (;;) { }
}
void SysTick_Handler(void) DAP_IRQ_ATTRIBUTE;
void SysTick_Handler(void) {
    SysTick->CMP = SysTick->CNT + CPU_CLOCK / 1000;
    SysTick->SR = 0;
    ++milliseconds;
    /* 50 ms on/off while traffic continues, off 120 ms after last packet. */
    funDigitalWrite(PA7,activity_seen && milliseconds - last_activity < 120 &&
                    (milliseconds / 50) % 2 == 0);
}
int main(void) {
    SystemInit();
    R16_PIN_ALTERNATE &= ~RB_PIN_DEBUG_EN;
    usb_identity_init(); DAP_Setup();
    funDigitalWrite(PA7,0); funPinMode(PA7,GPIO_ModeOut_PP_5mA);
    SysTick->CTLR = 0; SysTick->CNT = 0; SysTick->CMP = CPU_CLOCK / 1000 - 1;
    SysTick->CTLR = SYSTICK_CTLR_STE | SYSTICK_CTLR_STIE | SYSTICK_CTLR_STCLK;
    NVIC_EnableIRQ(SysTick_IRQn);
    USBFSSetup();
    for (;;) {
        unsigned length = 0;
        NVIC_DisableIRQ(USB_IRQn);
        if (boot_state == BOOT_ACKED) reboot_to_bootloader();
        if (boot_state == BOOT_WAIT_ACK && milliseconds - boot_requested_at >= 2000) {
            boot_state = BOOT_IDLE;
            rx_enable();
        }
        if (reset_pending) { DAP_Setup(); reset_pending = 0; }
        uint32_t generation = epoch, current = processed;
        int ready = boot_state == BOOT_IDLE && USBFSCTX.USBFS_DevConfig && current != received;
        unsigned slot = current % SLOT_COUNT;
        if (ready) {
            length = request_len[slot];
            memcpy(request,requests[slot],length);
        }
        NVIC_EnableIRQ(USB_IRQn);
        if (ready) {
            /* Local copies survive a USB reset/reuse of the ring during SWD. */
            unsigned n = 1;
            response[0] = ID_DAP_Invalid;
            int enter_boot = length == sizeof(enter_boot_request) &&
                memcmp(request, enter_boot_request, sizeof(enter_boot_request)) == 0;
            if (enter_boot) {
                response[0] = ID_DAP_Vendor0;
                response[1] = DAP_OK;
                n = 2;
            } else if (dap_validate(request,length)) {
                n = DAP_ExecuteCommand(request,response) & 0xffff;
            }
            NVIC_DisableIRQ(USB_IRQn);
            if (epoch == generation) {
                memcpy(responses[slot],response,n);
                response_len[slot] = n;
                ++processed;
                if (enter_boot) {
                    boot_response_sequence = processed;
                    boot_requested_at = milliseconds;
                    boot_state = BOOT_WAIT_ACK;
                    rx_enable();
                }
            } else PORT_OFF();
            NVIC_EnableIRQ(USB_IRQn);
        }
        NVIC_DisableIRQ(USB_IRQn);
        if (USBFSCTX.USBFS_DevConfig && !tx_active && sent != processed) {
            unsigned slot = sent % SLOT_COUNT;
            unsigned n = response_len[slot];
            if (n > USB_PACKET_MAX) n = USB_PACKET_MAX;
            if (USBFS_SendEndpointNEW(1,responses[slot],n,0) == 0) {
                tx_slot = slot; tx_offset = 0; tx_chunk = n; tx_active = 1;
            }
        }
        NVIC_EnableIRQ(USB_IRQn);
    }
}
