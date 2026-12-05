#include "ch32fun.h"
#include "sdp.h"
#include "usb_aice.h"
#include <string.h>

int main(void)
{
    SystemInit();
#if defined(CH32X033)
    /* ch32fun's X03x startup copies .data but leaves .highcode to the app. */
    extern char _highcode_lma[], _highcode_vma_start[], _highcode_vma_end[];
    memcpy(_highcode_vma_start, _highcode_lma, _highcode_vma_end - _highcode_vma_start);
    __asm__ volatile("fence.i" ::: "memory");
#endif
    sdp_init();
    usb_aice_init();
    for (;;)
        usb_aice_poll();
}
