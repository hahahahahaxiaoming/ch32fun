#include "ch32fun.h"
#include "sdp.h"
#include "usb_aice.h"

int main(void)
{
    SystemInit();
    sdp_init();
    usb_aice_init();
    for (;;)
        usb_aice_poll();
}
