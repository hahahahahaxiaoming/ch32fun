#ifndef AICE_SDP_GPIO_H
#define AICE_SDP_GPIO_H

#include "ch32fun.h"

#if defined(CH32X033)
#define SDP_DATA_PIN 18u /* PC18 / PIOC IO0 */
#define SDP_CLOCK_PIN 19u /* PC19 / PIOC IO1 */
#define SDP_PORT_OUT GPIOC->OUTDR
#define SDP_PORT_IN GPIOC->INDR
#define SDP_DIRECTION_REG GPIOC->CFGXR
#define SDP_CLOCK_SET_REG GPIOC->BSXR
#define SDP_CLOCK_CLEAR_REG GPIOC->BSXR
#define SDP_CLOCK_SET_VALUE (1u << (SDP_CLOCK_PIN - 16u))
#define SDP_CLOCK_CLEAR_VALUE (SDP_CLOCK_SET_VALUE << 16)
#else
#define SDP_DATA_PIN 3u /* PA3 */
#define SDP_CLOCK_PIN 2u /* PA2 */
#define SDP_PORT_OUT R32_PA_OUT
#define SDP_PORT_IN R32_PA_PIN
#define SDP_DIRECTION_REG R32_PA_DIR
#define SDP_CLOCK_SET_REG R32_PA_SET
#define SDP_CLOCK_CLEAR_REG R32_PA_CLR
#define SDP_CLOCK_SET_VALUE SDP_CLOCK_MASK
#define SDP_CLOCK_CLEAR_VALUE SDP_CLOCK_MASK
#endif
#define SDP_DATA_MASK (1u << SDP_DATA_PIN)
#define SDP_CLOCK_MASK (1u << SDP_CLOCK_PIN)

#if defined(CH32X033)
#define SDP_DATA_CFG_SHIFT ((SDP_DATA_PIN - 16u) * 4u)
#define SDP_CLOCK_CFG_SHIFT ((SDP_CLOCK_PIN - 16u) * 4u)
#define SDP_CFG_MASK ((0xfu << SDP_DATA_CFG_SHIFT) | (0xfu << SDP_CLOCK_CFG_SHIFT))

static inline __attribute__((always_inline)) uint32_t sdp_direction(void)
{
    uint32_t config = SDP_DIRECTION_REG;
    return ((config >> SDP_DATA_CFG_SHIFT) & 3u ? SDP_DATA_MASK : 0u) |
           ((config >> SDP_CLOCK_CFG_SHIFT) & 3u ? SDP_CLOCK_MASK : 0u);
}

static inline __attribute__((always_inline)) uint32_t sdp_direction_value(uint32_t pins)
{
    return (SDP_DIRECTION_REG & ~SDP_CFG_MASK) |
           ((pins & SDP_DATA_MASK ? GPIO_CFGLR_OUT_50Mhz_PP : GPIO_CFGLR_IN_FLOAT)
            << SDP_DATA_CFG_SHIFT) |
           ((pins & SDP_CLOCK_MASK ? GPIO_CFGLR_OUT_50Mhz_PP : GPIO_CFGLR_IN_FLOAT)
            << SDP_CLOCK_CFG_SHIFT);
}

static inline __attribute__((always_inline)) void sdp_data_write(unsigned level)
{
    const uint32_t bit = 1u << (SDP_DATA_PIN - 16u);
    GPIOC->BSXR = level ? bit : bit << 16;
}

/* PC18 supports pull-up. The X033 has no internal pull-down on PC18. */
static inline __attribute__((always_inline)) void sdp_pullup(unsigned enable)
{
    if (enable)
        sdp_data_write(1);
    SDP_DIRECTION_REG = (SDP_DIRECTION_REG & ~(0xfu << SDP_DATA_CFG_SHIFT)) |
        ((enable ? GPIO_CFGLR_IN_PUPD : GPIO_CFGLR_IN_FLOAT) << SDP_DATA_CFG_SHIFT);
}
#define sdp_pulldown(pin, enable) ((void)(pin), (void)(enable))
#define sdp_pullup_enabled() ((SDP_DIRECTION_REG >> SDP_DATA_CFG_SHIFT & 0xfu) == GPIO_CFGLR_IN_PUPD)
#define sdp_pulldown_enabled() 0u
#else
#define sdp_direction() SDP_DIRECTION_REG
#define sdp_direction_value(pins) (pins)
#define sdp_data_write(level) funDigitalWrite(PA3, level)
static inline __attribute__((always_inline)) void sdp_pullup(unsigned enable)
{
    if (enable)
        R32_PA_PU |= SDP_DATA_MASK;
    else
        R32_PA_PU &= ~SDP_DATA_MASK;
}

static inline __attribute__((always_inline)) void sdp_pulldown(uint32_t pin, unsigned enable)
{
    if (enable)
        R32_PA_PD_DRV |= pin;
    else
        R32_PA_PD_DRV &= ~pin;
}
#define sdp_pullup_enabled() ((R32_PA_PU & SDP_DATA_MASK) != 0)
#define sdp_pulldown_enabled() ((R32_PA_PD_DRV & SDP_DATA_MASK) != 0)
#endif

static inline __attribute__((always_inline)) void sdp_set_direction(uint32_t pins)
{
    SDP_DIRECTION_REG = sdp_direction_value(pins);
}

static inline __attribute__((always_inline)) void sdp_clock_write(unsigned level)
{
    if (level)
        SDP_CLOCK_SET_REG = SDP_CLOCK_SET_VALUE;
    else
        SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
}

#endif
