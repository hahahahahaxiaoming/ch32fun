#ifndef USB_UART_BRIDGE_BOARD_H
#define USB_UART_BRIDGE_BOARD_H

#include "ch32fun.h"

#ifndef BRIDGE_RS485
#define BRIDGE_RS485 0
#endif

#if defined(CH32X033)
/* USART3 remap 1. Use port C pin numbers for GPIOC->CFGXR. */
#define UART_TX_PIN 18u /* PC18 */
#define UART_RX_PIN 19u /* PC19 */
#define BRIDGE_LED_PIN PA6
#else
#define UART_TX_PIN PA3
#define UART_RX_PIN PA2
#define RS485_DIR_PIN PA7
#if !BRIDGE_RS485
/* UART build: PA7 is the activity LED (active high, same polarity as the bootloader). */
#define BRIDGE_LED_PIN PA7
#endif
#endif

#endif
