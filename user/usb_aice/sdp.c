#include <string.h>
#include "ch32fun.h"
#include "sdp.h"
#include "sdp_gpio.h"
#include "sdp_dim_profiles.h"
#include "../usb_bootloader/boot_config.h"

#if defined(CH32X033)
#define AICE_LED_PIN PA7
#else
#define AICE_LED_PIN BOOT_LED_PIN
#endif

static unsigned sdp_sample_early;
static unsigned sdp_delay_cycles;
static unsigned sdp_turnaround_cycles;
static uint32_t sdp_setup_readback;
static uint32_t last_target_poll;
static volatile uint32_t target_poll_interval;
static uint32_t profiled_scan_start;
enum TransferLedState { TRANSFER_LED_IDLE, TRANSFER_LED_ON, TRANSFER_LED_OFF };
static volatile uint8_t transfer_led_state;
static uint32_t last_transfer_tick;
static uint32_t transfer_led_tick;

#define BP26_IDCODE 0x1000063dU
#define SDP_DISCONNECTED_POLL_TICKS (350847U * (FUNCONF_SYSTEM_CORE_CLOCK / 1000000U))
#define SDP_CONNECTED_POLL_TICKS (80U * (FUNCONF_SYSTEM_CORE_CLOCK / 100U))
#define TRANSFER_LED_HALF_PERIOD (100U * (FUNCONF_SYSTEM_CORE_CLOCK / 1000U))
#define TRANSFER_LED_IDLE_TIMEOUT (150U * (FUNCONF_SYSTEM_CORE_CLOCK / 1000U))

static inline __attribute__((always_inline)) void sdp_drive_pins(unsigned level)
{
    sdp_clock_write(level);
    sdp_data_write(level);
#if defined(CH32X033)
    sdp_set_direction(SDP_CLOCK_MASK | SDP_DATA_MASK);
#else
    funPinMode(PA2, GPIO_ModeOut_PP_5mA);
    funPinMode(PA3, GPIO_ModeOut_PP_5mA);
#endif
}

static inline void sdp_release_pins(void)
{
#if defined(CH32X033)
    sdp_set_direction(0);
#else
    funPinMode(PA2, GPIO_ModeIN_Floating);
    funPinMode(PA3, GPIO_ModeIN_Floating);
#endif
}

/* Preserve the clock padding used by the experimental SDP sequences. */
static inline __attribute__((always_inline)) void sdp_delay(uint32_t count)
{
    __asm__ volatile(
        "beqz %0, 1f\n\t"
        "0: addi %0, %0, -1\n\t"
        "bnez %0, 0b\n"
        "1:"
        : "+r"(count));
}

/* An OScan1 logical cycle sends inverted TDI, then TMS, then samples TDO.
 * Leave TMSC as an input for the entire TDO phase. */
static unsigned sdp_clock(int drive)
{
    sdp_clock_write(0);
    if (drive < 0) {
        sdp_set_direction(sdp_direction() & ~SDP_DATA_MASK);
        sdp_delay(sdp_turnaround_cycles);
    } else {
        sdp_data_write((unsigned)drive & 1U);
        sdp_set_direction(sdp_direction() | SDP_DATA_MASK);
    }
    sdp_delay(sdp_delay_cycles);
    unsigned early = ((SDP_PORT_IN & SDP_DATA_MASK) != 0);
    sdp_clock_write(1);
    sdp_delay(sdp_delay_cycles);
    return sdp_sample_early ? early : ((SDP_PORT_IN & SDP_DATA_MASK) != 0);
}

static unsigned sdp_jtag_bit(unsigned tms, unsigned tdi)
{
    sdp_clock(tdi ^ 1U);
    sdp_clock(tms);
    return sdp_clock(-1);
}

static void sdp_escape(unsigned transitions, unsigned level)
{
    sdp_clock(level);
    for (unsigned i = 0; i < transitions; ++i) {
        level ^= 1U;
        sdp_data_write(level & 1U);
        sdp_delay(sdp_delay_cycles);
    }
    sdp_clock_write(0);
    sdp_delay(sdp_delay_cycles);
}

static void sdp_clock_activation_words(void)
{
    static const uint8_t activation[] = {0x0c, 0x08, 0x00};
    for (unsigned i = 0; i < sizeof(activation); ++i)
        for (unsigned bit = 0; bit < 4; ++bit)
            sdp_clock((activation[i] >> bit) & 1U);
}

static void sdp_short_activate(unsigned reset_edges, unsigned select_edges)
{
    sdp_escape(reset_edges, 1);
    for (unsigned i = 0; i < 24; ++i)
        sdp_clock(1);
    sdp_clock(0);
    sdp_escape(select_edges, 0);
    sdp_clock_activation_words();
}

/* Pad-level startup corresponding to the two OpenOCD FTDI paths. */
static uint32_t sdp_read_idcode_ftdi_variant(unsigned micro, unsigned tap_reset, unsigned tdi,
                                            unsigned selection_edges, unsigned enter_idle)
{
    sdp_clock_write(0);
    if (micro) {
        sdp_escape(8, 1);
        for (unsigned i = 0; i < 25; ++i)
            sdp_clock(1);
    } else {
        sdp_escape(8, 0);
        for (unsigned i = 0; i < 3; ++i)
            sdp_clock(0);
    }
    sdp_escape(selection_edges, 0);
    sdp_clock_activation_words();

    if (tap_reset)
        for (unsigned i = 0; i < 6; ++i)
            sdp_jtag_bit(1, tdi);
    if (enter_idle)
        sdp_jtag_bit(0, tdi);
    if (!micro || tap_reset)
        for (unsigned i = 0; i < 7; ++i)
            sdp_jtag_bit(0, tdi);
    sdp_jtag_bit(1, tdi); /* Select-DR */
    sdp_jtag_bit(0, tdi); /* Capture-DR */
    sdp_jtag_bit(0, tdi); /* Shift-DR */
    uint32_t idcode = 0;
    for (unsigned bit = 0; bit < 32; ++bit)
        idcode |= (uint32_t)sdp_jtag_bit(bit == 31, tdi) << bit;
    sdp_jtag_bit(1, tdi); /* Update-DR */
    sdp_jtag_bit(0, tdi); /* Idle */
    return idcode;
}

static uint32_t sdp_read_idcode_ftdi(unsigned micro, unsigned tap_reset, unsigned tdi)
{
    return sdp_read_idcode_ftdi_variant(micro, tap_reset, tdi, 6, 0);
}

static uint32_t sdp_read_idcode(void)
{
    /* TAP reset selects IDCODE on an IDCODE-capable single TAP. */
    for (unsigned i = 0; i < 6; ++i)
        sdp_jtag_bit(1, 1);
    sdp_jtag_bit(0, 1); // Idle
    sdp_jtag_bit(1, 1); // Select-DR
    sdp_jtag_bit(0, 1); // Capture-DR
    sdp_jtag_bit(0, 1); // Shift-DR

    uint32_t idcode = 0;
    for (unsigned bit = 0; bit < 32; ++bit)
        idcode |= (uint32_t)sdp_jtag_bit(bit == 31, 1) << bit;
    sdp_jtag_bit(1, 1); // Update-DR
    sdp_jtag_bit(0, 1); // Idle
    return idcode;
}

/* The high/low clock prefix shared by stock AICE pin setup and ID scans. */
static void sdp_calibration_prefix(unsigned signal_with_clock_high)
{
    sdp_clock_write(0);
    sdp_data_write(0);
    sdp_set_direction(sdp_direction() | SDP_DATA_MASK);
    sdp_delay(sdp_delay_cycles);
    if (signal_with_clock_high) {
        sdp_clock_write(1);
        sdp_delay(sdp_delay_cycles);
        sdp_data_write(1);
        sdp_delay(sdp_delay_cycles);
    }

    for (unsigned i = 0; i < 230; ++i)
        sdp_clock(1);
    for (unsigned i = 0; i < 12; ++i)
        sdp_clock(0);
}

static const char calibration_preamble[] = "11001011001001";

static void sdp_send_calibration_preamble(unsigned signal_with_clock_high)
{
    sdp_calibration_prefix(signal_with_clock_high);
    for (unsigned i = 0; i < sizeof(calibration_preamble) - 1; ++i)
        sdp_clock(calibration_preamble[i] - '0');
}

static const struct {
    uint8_t count;
    uint8_t tms;
    uint8_t tdi;
} scan_setup[] = {
    {124, 1, 1}, {1, 1, 0}, {3, 1, 1}, {32, 1, 0},
    {1, 1, 1}, {2, 0, 0}, {2, 1, 0}, {1, 0, 0},
};

/* Replay only the driven phases of one stock AICE auto-clock ID scan. */
static uint32_t sdp_read_idcode_calibration(unsigned signal_with_clock_high)
{
    sdp_send_calibration_preamble(signal_with_clock_high);
    for (unsigned i = 0; i < sizeof(scan_setup) / sizeof(scan_setup[0]); ++i)
        for (unsigned j = 0; j < scan_setup[i].count; ++j)
            sdp_jtag_bit(scan_setup[i].tms, scan_setup[i].tdi);

    uint32_t idcode = 0;
    for (unsigned bit = 0; bit < 32; ++bit)
        idcode |= (uint32_t)sdp_jtag_bit(bit == 31, 1) << bit;

    sdp_jtag_bit(0, 0);
    sdp_jtag_bit(0, 1);
    return idcode;
}

static inline __attribute__((always_inline)) void sdp_tight_pad(void)
{
    /* Keep both halves of each pulse visible at 24 MHz capture. */
    __asm__ volatile(".rept 9\n\tnop\n\t.endr" ::: "memory");
}

enum {
    SDP_RELEASE_ON_HIGH = 1U << 0,
    SDP_SAMPLE_BEFORE_RISE = 1U << 1,
    SDP_EXTEND_RESPONSE_WINDOW = 1U << 2,
    SDP_FAST_ACTIVATION = 1U << 3,
    SDP_SAMPLE_ACTIVATION = 1U << 4,
    SDP_PROFILED_CLOCK = 1U << 5,
    SDP_REPLAY_EMPTY_SCAN = 1U << 6,
    SDP_PREPARE_NEXT_PHASE = 1U << 7,
    SDP_CLEAN_PREAMBLE_START = 1U << 8,
    SDP_SCAN_STANDARD_DR = 1U << 9,
    SDP_TRACE_READBACK = 1U << 10,
    SDP_READ_PULLDOWN = 1U << 11,
    SDP_READ_PULLUP = 1U << 12,
    SDP_READ_LONG_SETTLE = 1U << 13,
    SDP_TRACE_HANDOFF = 1U << 14,
    SDP_STOCK_PREAMBLE = 1U << 15,
    SDP_DIRECT_PREAMBLE = 1U << 16,
    SDP_SHORT_SETUP = 1U << 17,
    SDP_PHASE_PAD_ONE = 1U << 18,
    SDP_PHASE_PAD_TWO = 1U << 19,
    SDP_ROTATE_READ_PHASE = 1U << 20,
    SDP_ROTATE_READ_EARLY = 1U << 21,
    SDP_FAST_CLOCK_DRIVE = 1U << 22,
};

static inline __attribute__((always_inline)) unsigned sdp_activation_bit(
    uint32_t port, uint32_t driven, uint32_t released,
    unsigned value, unsigned sample, unsigned long_high)
{
    const uint32_t clock = SDP_CLOCK_MASK;
    const uint32_t data = SDP_DATA_MASK;
    const uint32_t output = port | (value ? data : 0);
    if (sample)
        sdp_set_direction(released);
    SDP_PORT_OUT = output;
    if (!sample)
        sdp_set_direction(driven);
    __asm__ volatile(".rept 6\n\tnop\n\t.endr" ::: "memory");
    SDP_PORT_OUT = output | clock;
    __asm__ volatile(".rept 5\n\tnop\n\t.endr" ::: "memory");
    if (long_high)
        __asm__ volatile(".rept 13\n\tnop\n\t.endr" ::: "memory");
    return sample ? (SDP_PORT_IN & data) != 0 : value;
}

/* The stock capture uses shorter TCK periods during the 230 high bits. */
static void __attribute__((section(".highcode"))) sdp_send_tight_preamble(
    unsigned signal_with_clock_high, unsigned high_clocks, unsigned zero_clocks,
    unsigned activation, uint8_t *samples)
{
    const uint32_t clock = SDP_CLOCK_MASK;
    const uint32_t data = SDP_DATA_MASK;
    const uint32_t port = SDP_PORT_OUT & ~(clock | data);
    SDP_PORT_OUT = port;
    sdp_set_direction(sdp_direction() | data);
    sdp_tight_pad();
    if (signal_with_clock_high) {
        SDP_PORT_OUT = port | clock;
        sdp_tight_pad();
        SDP_PORT_OUT = port | clock | data;
        sdp_tight_pad();
    }

    if (high_clocks)
        SDP_PORT_OUT = port | data;
    for (unsigned i = 0; i < high_clocks; ++i) {
        __asm__ volatile(".rept 5\n\tnop\n\t.endr" ::: "memory");
        SDP_PORT_OUT = port | clock | data;
        __asm__ volatile(".rept 5\n\tnop\n\t.endr" ::: "memory");
        SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
    }
    SDP_PORT_OUT = port;
    for (unsigned i = 0; i < zero_clocks; ++i) {
        sdp_tight_pad();
        SDP_PORT_OUT = port | clock;
        sdp_tight_pad();
        SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
    }

    if (activation & SDP_FAST_ACTIVATION) {
        const unsigned sample = (activation & SDP_SAMPLE_ACTIVATION) != 0;
        const uint32_t driven = sdp_direction();
        const uint32_t released = driven & ~data;
        // Start with the four raw clocks. Compare driving or sampling at offsets 6, 9 and 12.
        sdp_activation_bit(port, driven, released, 1, 0, 0);
        sdp_activation_bit(port, driven, released, 1, 0, 0);
        sdp_activation_bit(port, driven, released, 0, 0, 0);
        sdp_activation_bit(port, driven, released, 0, 0, 1);
        sdp_activation_bit(port, driven, released, 1, 0, 0);
        sdp_activation_bit(port, driven, released, 0, 0, 0);
        const unsigned early = sdp_activation_bit(port, driven, released, 1, sample, 1);
        sdp_activation_bit(port, driven, released, 1, 0, 0);
        sdp_activation_bit(port, driven, released, 0, 0, 0);
        const unsigned middle = sdp_activation_bit(port, driven, released, 0, sample, 1);
        sdp_activation_bit(port, driven, released, 1, 0, 0);
        sdp_activation_bit(port, driven, released, 0, 0, 0);
        const unsigned late = sdp_activation_bit(port, driven, released, 0, sample, 1);
        sdp_activation_bit(port, driven, released, 1, 0, 0);
        SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
        *samples = early | (middle << 1) | (late << 2);
        return;
    }

    for (unsigned i = 0; i < sizeof(calibration_preamble) - 1; ++i) {
        const uint32_t bit = port | ((uint32_t)(calibration_preamble[i] - '0') << SDP_DATA_PIN);
        SDP_PORT_OUT = bit;
        sdp_tight_pad();
        SDP_PORT_OUT = bit | clock;
        sdp_tight_pad();
        SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
    }
}

static inline __attribute__((always_inline)) void sdp_wait_from_edge(uint32_t edge, uint32_t ticks)
{
    while ((uint32_t)(SysTick->CNTL - edge) < ticks)
        ;
}

/* Inspect the first divergent read phase without routing an extra GPIO. */
static inline __attribute__((always_inline)) uint8_t sdp_trace_read_phase(
    uint32_t clock, uint32_t data, uint32_t released, uint32_t output, unsigned trace_mode)
{
    uint8_t trace = (SDP_PORT_IN & data) != 0;
    if (!(trace_mode & 1U))
        SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
    sdp_set_direction(released);
    if (trace_mode & 1U)
        SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
    trace |= ((sdp_direction() & data) != 0) << 1;
    trace |= ((SDP_PORT_IN & data) != 0) << 2;
    if (trace_mode & 2U)
        sdp_pulldown(data, 1);
    else if (trace_mode & 16U)
        sdp_pullup(1);
    Delay_Us((trace_mode & 4U) ? 10 : 1);
    trace |= ((SDP_PORT_IN & data) != 0) << 3;
    SDP_PORT_OUT = output | clock;
    sdp_tight_pad();
    trace |= ((SDP_PORT_IN & data) != 0) << 4;
    if (trace_mode & 2U)
        sdp_pulldown(data, 0);
    else if (trace_mode & 16U)
        sdp_pullup(0);
    return trace;
}

/* Emit the three phases without returning to flash between clocks. */
static void sdp_shift_tight(
    const uint8_t *phases, uint8_t *samples, unsigned count, unsigned extra_wait,
    unsigned turnaround, uint8_t *trace, unsigned trace_mode)
{
    const uint32_t clock = SDP_CLOCK_MASK;
    const uint32_t data = SDP_DATA_MASK;
    const uint32_t port = SDP_PORT_OUT & ~(clock | data);
    const uint32_t released = sdp_direction() & ~data;
    const uint32_t driven = released | data;

    for (unsigned i = 0; i < count; ++i) {
        const uint32_t first = port | ((uint32_t)(phases[i] & 1U) << SDP_DATA_PIN);
        const uint32_t second = port | ((uint32_t)(phases[i] & 2U) << 2);

        SDP_PORT_OUT = first;
        sdp_set_direction(driven);
        sdp_tight_pad();
        SDP_PORT_OUT = first | clock;
        const unsigned response_window =
            (turnaround & SDP_EXTEND_RESPONSE_WINDOW) && i >= 122 && i <= 128;
        uint32_t edge = response_window ? SysTick->CNTL : 0;
        sdp_tight_pad();

        SDP_PORT_OUT = second;
        sdp_tight_pad();
        if (response_window && i >= 125)
            sdp_wait_from_edge(edge, i == 126 ? 75 : 50);
        SDP_PORT_OUT = second | clock;
        if (response_window)
            edge = SysTick->CNTL;
        sdp_tight_pad();

        /* Direct scan: (391 - 14 prefix clocks - 2 phases) / 3 = 125. */
        const unsigned id_phase = (i >= 166 && i < 198) || (i >= 207 && i < 239);
        if (trace && (i == 125 || ((trace_mode & 8U) && id_phase))) {
            uint8_t observed = sdp_trace_read_phase(clock, data, released, second, trace_mode);
            if (i == 125)
                *trace = observed;
            samples[i] = (observed >> 4) & 1U;
            continue;
        }
        if (turnaround & SDP_RELEASE_ON_HIGH) {
            sdp_set_direction(released);
            sdp_tight_pad();
            SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
        } else {
            SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
            sdp_set_direction(released);
        }
        sdp_tight_pad();
        if (extra_wait)
            sdp_delay(extra_wait);
        if (response_window) {
            // The stock scan stretches TMS to TDO before its first target response.
            const unsigned ticks = i == 124 ? 100 : i < 124 ? 50 : i == 125 ? 29 : 25;
            sdp_wait_from_edge(edge, ticks);
        }
        if (turnaround & SDP_SAMPLE_BEFORE_RISE)
            samples[i] = (SDP_PORT_IN & data) != 0;
        SDP_PORT_OUT = second | clock;
        sdp_tight_pad();
        if (!(turnaround & SDP_SAMPLE_BEFORE_RISE))
            samples[i] = (SDP_PORT_IN & data) != 0;
    }
    SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
}

static unsigned sdp_pack_scan_setup(uint8_t *phases)
{
    unsigned count = 0;

    for (unsigned i = 0; i < sizeof(scan_setup) / sizeof(scan_setup[0]); ++i) {
        const uint8_t phase = (scan_setup[i].tdi ^ 1U) | (scan_setup[i].tms << 1);
        for (unsigned j = 0; j < scan_setup[i].count; ++j)
            phases[count++] = phase;
    }
    return count;
}

static unsigned sdp_pack_id_clocks(uint8_t *phases)
{
    memset(phases, 0, 31);
    phases[31] = 2;
    return 32;
}

// High times in HCLK ticks for the three rising edges of one logical cycle.
#define SDP_CLOCK_PROFILE(first, second, third) \
    ((uint32_t)(first) | ((uint32_t)(second) << 8) | ((uint32_t)(third) << 16))
static const uint32_t sdp_scan_clock_profiles[] __attribute__((section(".srodata.aice_clock"))) = {
    [0 ... 27] = SDP_CLOCK_PROFILE(8, 29, 8),
    [28] = SDP_CLOCK_PROFILE(8, 75, 8),
    [29 ... 59] = SDP_CLOCK_PROFILE(8, 29, 8),
    [60] = SDP_CLOCK_PROFILE(8, 75, 8),
    [61 ... 91] = SDP_CLOCK_PROFILE(8, 29, 8),
    [92] = SDP_CLOCK_PROFILE(8, 79, 8),
    [93 ... 123] = SDP_CLOCK_PROFILE(8, 29, 8),
    SDP_CLOCK_PROFILE(8, 83, 12), SDP_CLOCK_PROFILE(33, 12, 12), SDP_CLOCK_PROFILE(58, 8, 8),
    [127 ... 157] = SDP_CLOCK_PROFILE(29, 8, 8),
    SDP_CLOCK_PROFILE(221, 8, 71), SDP_CLOCK_PROFILE(8, 12, 12),
    SDP_CLOCK_PROFILE(54, 4, 8), SDP_CLOCK_PROFILE(33, 8, 4),
    SDP_CLOCK_PROFILE(29, 4, 8), SDP_CLOCK_PROFILE(29, 4, 8),
    SDP_CLOCK_PROFILE(79, 8, 33), SDP_CLOCK_PROFILE(8, 8, 54),
    [166 ... 199] = SDP_CLOCK_PROFILE(8, 8, 29),
};
#undef SDP_CLOCK_PROFILE

static inline __attribute__((always_inline)) void sdp_hold_clock_high(unsigned ticks)
{
    // Account for the GPIO store and loop setup before adding the variable delay.
    int remaining = (int)ticks - 8;
    __asm__ volatile(
        "1: addi %[remaining], %[remaining], -3\n"
        "bgtz %[remaining], 1b\n"
        : [remaining] "+r"(remaining) :: "memory");
}

static inline __attribute__((always_inline)) void sdp_empty_pulse(
    uint32_t port, unsigned bit, unsigned high, unsigned low)
{
    const uint32_t level = port | ((bit & 1U) << SDP_DATA_PIN);
    SDP_PORT_OUT = level;
    __asm__ volatile(".rept %c0\n\tnop\n\t.endr" :: "i"(low) : "memory");
    SDP_PORT_OUT = level | (SDP_CLOCK_MASK);
    __asm__ volatile(".rept 5\n\tnop\n\t.endr" ::: "memory");
    sdp_hold_clock_high(high);
    SDP_PORT_OUT = level;
}

static void __attribute__((noinline, section(".highcode"))) sdp_empty_finish_cycle(
    uint32_t port, unsigned bits, unsigned h0, unsigned h1, unsigned h2)
{
    sdp_empty_pulse(port, bits >> 2, h0, 5);
    sdp_empty_pulse(port, bits >> 1, h1, 8);
    sdp_empty_pulse(port, bits, h2, 8);
}

#define AICE_EMPTY_PULSE_ASM \
        ".macro aice_empty_hold ticks\n" \
        ".if \\ticks > 16\n" \
        "li t2, (\\ticks-1)/3\n" \
        "9: addi t2, t2, -1\n" \
        "bnez t2, 9b\n" \
        ".rept (\\ticks-1)%%3\n" \
        "nop\n" \
        ".endr\n" \
        ".else\n" \
        ".rept \\ticks\n" \
        "nop\n" \
        ".endr\n" \
        ".endif\n" \
        ".endm\n" \
        ".macro aice_empty_pulse bit high low\n" \
        ".if \\bit\n" \
        "sw %[high_data], 0(%[output])\n" \
        ".else\n" \
        "sw %[low_data], 0(%[output])\n" \
        ".endif\n" \
        ".rept 4\n" \
        "nop\n" \
        ".endr\n" \
        ".if \\bit\n" \
        "sw %[high_data_clock], 0(%[output])\n" \
        ".else\n" \
        "sw %[low_data_clock], 0(%[output])\n" \
        ".endif\n" \
        "aice_empty_hold \\high-1\n" \
        ".if \\bit\n" \
        "sw %[high_data], 0(%[output])\n" \
        ".else\n" \
        "sw %[low_data], 0(%[output])\n" \
        ".endif\n" \
        "aice_empty_hold \\low-6\n" \
        ".endm\n" \
        ".macro aice_empty_cycle bits h0 h1 h2 l0 l1 l2\n" \
        "aice_empty_pulse ((\\bits>>2)&1), \\h0, \\l0\n" \
        "aice_empty_pulse ((\\bits>>1)&1), \\h1, \\l1\n" \
        "aice_empty_pulse (\\bits&1), \\h2, \\l2\n" \
        ".endm\n"

static void __attribute__((section(".highcode"))) sdp_replay_empty_scan(void)
{
    const uint32_t port = SDP_PORT_OUT & ~((SDP_CLOCK_MASK) | (SDP_DATA_MASK));
    // The no-target trace has 285 three-clock cycles. Drop TCK before advancing each loop.
    // Pulse arguments are D4, high ticks, and low ticks before the following pulse.
    __asm__ volatile(
        AICE_EMPTY_PULSE_ASM

        "li t0, 124\n"
        "1: aice_empty_pulse 0, 7, 10\n"
        "andi t1, t0, 31\n"
        "bnez t1, 2f\n"
        "aice_empty_pulse 0, 78, 21\n"
        "j 3f\n"
        "2: aice_empty_pulse 0, 29, 23\n"
        "3: aice_empty_pulse 1, 7, 11\n"
        "addi t0, t0, -1\n"
        "bnez t0, 1b\n"

        "aice_empty_cycle 7, 7, 83, 12, 13, 20, 14\n"
        "li t0, 32\n"
        "4: aice_empty_cycle 2, 32, 7, 7, 22, 17, 10\n"
        "addi t0, t0, -1\n"
        "bnez t0, 4b\n"
        ".purgem aice_empty_cycle\n"
        ".purgem aice_empty_pulse\n"
        ".purgem aice_empty_hold\n"
        :
        : [output] "r"(&SDP_PORT_OUT), [low_data] "r"(port),
          [high_data] "r"(port | (SDP_DATA_MASK)), [low_data_clock] "r"(port | (SDP_CLOCK_MASK)),
          [high_data_clock] "r"(port | (SDP_CLOCK_MASK) | (SDP_DATA_MASK))
        : "t0", "t1", "t2", "memory");
    sdp_empty_finish_cycle(port, 3, 29, 10, 10);
    sdp_empty_finish_cycle(port, 6, 95, 12, 75);
    sdp_empty_finish_cycle(port, 6, 10, 12, 12);
    sdp_empty_finish_cycle(port, 2, 50, 10, 10);
    __asm__ volatile(
        AICE_EMPTY_PULSE_ASM
        "li t0, 120\n"
        "5: andi t1, t0, 3\n"
        "li t2, 1\n"
        "bne t1, t2, 6f\n"
        "aice_empty_pulse 0, 72, 20\n"
        "j 7f\n"
        "6: aice_empty_pulse 0, 27, 21\n"
        "7: addi t1, t1, -1\n"
        "andi t1, t1, 2\n"
        "bnez t1, 8f\n"
        "aice_empty_pulse 1, 7, 11\n"
        "j 10f\n"
        "8: aice_empty_pulse 0, 7, 13\n"
        "10: aice_empty_pulse 0, 7, 7\n"
        "addi t0, t0, -1\n"
        "bnez t0, 5b\n"
        ".purgem aice_empty_cycle\n"
        ".purgem aice_empty_pulse\n"
        ".purgem aice_empty_hold\n"
        :
        : [output] "r"(&SDP_PORT_OUT), [low_data] "r"(port),
          [high_data] "r"(port | (SDP_DATA_MASK)), [low_data_clock] "r"(port | (SDP_CLOCK_MASK)),
          [high_data_clock] "r"(port | (SDP_CLOCK_MASK) | (SDP_DATA_MASK))
        : "t0", "t1", "t2", "memory");
    sdp_empty_finish_cycle(port, 0, 29, 10, 10);
    sdp_empty_finish_cycle(port, 0, 29, 10, 10);
    sdp_empty_finish_cycle(port, 3, 33, 10, 10);
    sdp_empty_finish_cycle(port, 6, 79, 10, 33);
    SDP_PORT_OUT = port;
}

#undef AICE_EMPTY_PULSE_ASM

static unsigned __attribute__((noinline)) sdp_trace_handoff(unsigned turnaround)
{
    const uint32_t data = SDP_DATA_MASK;
    uint32_t trace = (sdp_direction() & data) != 0;
    trace |= ((SDP_PORT_IN & data) != 0) << 1;
    if (turnaround & SDP_READ_PULLDOWN)
        sdp_pulldown(data, 1);
    if (turnaround & SDP_READ_PULLUP)
        sdp_pullup(1);
    trace |= sdp_pulldown_enabled() << 2;
    trace |= sdp_pullup_enabled() << 3;

    const uint32_t low_start = SysTick->CNTL;
    sdp_wait_from_edge(low_start, 100);
    trace |= ((SDP_PORT_IN & data) != 0) << 4;
    sdp_wait_from_edge(low_start, 800);
    trace |= ((SDP_PORT_IN & data) != 0) << 5;
    SDP_CLOCK_SET_REG = SDP_CLOCK_SET_VALUE;
    const uint32_t high_start = SysTick->CNTL;
    trace |= ((SDP_PORT_IN & data) != 0) << 6;
    sdp_wait_from_edge(high_start, 100);
    trace |= ((SDP_PORT_IN & data) != 0) << 7;
    sdp_wait_from_edge(high_start, 800);
    const unsigned sample = (SDP_PORT_IN & data) != 0;
    trace |= sample << 8;
    trace |= ((sdp_direction() & data) != 0) << 9;
    SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
    sdp_pulldown(data, 0);
    sdp_pullup(0);
    sdp_setup_readback = trace;
    return sample;
}

static inline __attribute__((always_inline)) void sdp_shift_profiled(
    const uint8_t *phases, const uint32_t *profiles, uint8_t *samples,
    unsigned count, unsigned turnaround)
{
    const uint32_t clock = SDP_CLOCK_MASK;
    const uint32_t data = SDP_DATA_MASK;
    const uint32_t port = SDP_PORT_OUT & ~(clock | data);
    const uint32_t driven = sdp_direction() | data;
    const uint32_t released = driven & ~data;
    const unsigned release_high = turnaround & SDP_RELEASE_ON_HIGH;
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t first = port | ((uint32_t)(phases[i] & 1U) << SDP_DATA_PIN);
        const uint32_t second = port | ((uint32_t)(phases[i] & 2U) << 2);
        const uint32_t high = profiles[i];
        const unsigned second_high = (high >> 8) & 255U;
        SDP_PORT_OUT = first;
        sdp_set_direction(driven);
        __asm__ volatile(".rept 5\n\tnop\n\t.endr" ::: "memory");
        SDP_PORT_OUT = first | clock;
        sdp_hold_clock_high((high & 255U) + 4U);

        SDP_PORT_OUT = second;
        __asm__ volatile(".rept 8\n\tnop\n\t.endr" ::: "memory");
        SDP_PORT_OUT = second | clock;
        sdp_hold_clock_high(second_high + 4U);

        if (release_high)
            sdp_set_direction(released);
        SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
        if (!release_high)
            sdp_set_direction(released);
        if ((turnaround & SDP_TRACE_HANDOFF) && i == 125) {
            samples[i] = sdp_trace_handoff(turnaround);
            continue;
        }
        const unsigned test_bias = (turnaround & (SDP_READ_PULLDOWN | SDP_READ_PULLUP)) &&
            !(turnaround & SDP_TRACE_HANDOFF) &&
            ((i >= 125 && i < 157) || (i >= 166 && i < 198));
        if (test_bias) {
            if (turnaround & SDP_READ_PULLDOWN)
                sdp_pulldown(data, 1);
            else
                sdp_pullup(1);
            if (turnaround & SDP_READ_LONG_SETTLE)
                sdp_wait_from_edge(SysTick->CNTL, 100);
        }
        if (second_high >= 29)
            __asm__ volatile(".rept 11\n\tnop\n\t.endr" ::: "memory");
        __asm__ volatile(".rept 9\n\tnop\n\t.endr" ::: "memory");
        SDP_PORT_OUT = second | clock;
        sdp_hold_clock_high(high >> 16);
        const uint32_t observed = SDP_PORT_IN;
        SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
        if (test_bias) {
            if (turnaround & SDP_READ_PULLDOWN)
                sdp_pulldown(data, 0);
            else
                sdp_pullup(0);
        }
        samples[i] = (observed & data) != 0;
    }
}

static inline __attribute__((always_inline)) void sdp_shift_prepared(
    const uint8_t *phases, const uint32_t *profiles, uint8_t *samples,
    unsigned count, unsigned release_high, uint32_t port, uint32_t driven)
{
    const uint32_t clock = SDP_CLOCK_MASK;
    const uint32_t data = SDP_DATA_MASK;
    const uint32_t released = driven & ~data;
    uint32_t first = port | ((uint32_t)(phases[0] & 1U) << SDP_DATA_PIN);
    SDP_PORT_OUT = first;
    __asm__ volatile(".rept 4\n\tnop\n\t.endr" ::: "memory");
    SDP_PORT_OUT = first | clock;

    for (unsigned i = 0; i < count; ++i) {
        const uint32_t high = profiles[i];
        const unsigned first_high = high & 255U;
        if (first_high > 18U)
            sdp_hold_clock_high(first_high - 7U);

        const uint32_t second = port | ((uint32_t)(phases[i] & 2U) << 2);
        SDP_PORT_OUT = second;
        __asm__ volatile(".rept 8\n\tnop\n\t.endr" ::: "memory");
        SDP_PORT_OUT = second | clock;
        if (release_high)
            sdp_set_direction(released);
        const unsigned second_high = (high >> 8) & 255U;
        sdp_hold_clock_high(second_high);
        SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
        if (!release_high)
            sdp_set_direction(released);

        // Prepare both levels for the following cycle while waiting for TDO.
        const unsigned more = i + 1 < count;
        first = more ? port | ((uint32_t)(phases[i + 1] & 1U) << SDP_DATA_PIN) : port;
        uint32_t next_rise = first | (more ? clock : 0);
        __asm__ volatile("" : "+r"(first), "+r"(next_rise) :: "memory");
        if (second_high >= 29U)
            __asm__ volatile(".rept 8\n\tnop\n\t.endr" ::: "memory");
        SDP_PORT_OUT = second | clock;
        sdp_hold_clock_high((high >> 16) + 5U);
        const uint32_t observed = SDP_PORT_IN;
        SDP_PORT_OUT = first;
        sdp_set_direction(driven);
        samples[i] = (observed & data) != 0;
        __asm__ volatile(".rept 4\n\tnop\n\t.endr" ::: "memory");
        SDP_PORT_OUT = next_rise;
    }
}

static inline __attribute__((always_inline)) unsigned sdp_pulse_with_setup(
    uint32_t port, uint32_t driven, unsigned value, unsigned high, unsigned sample, unsigned setup)
{
    const uint32_t data = SDP_DATA_MASK;
    const uint32_t level = port | ((value & 1U) << SDP_DATA_PIN);
    if (value < 2)
        SDP_PORT_OUT = level;
    sdp_set_direction(value < 2 ? driven : (driven & ~data));
    __asm__ volatile(".rept %c0\n\tnop\n\t.endr" :: "i"(setup) : "memory");
    SDP_CLOCK_SET_REG = SDP_CLOCK_SET_VALUE;
    sdp_hold_clock_high(high);
    const uint32_t observed = sample ? SDP_PORT_IN : 0;
    SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
    return (observed & data) != 0;
}

static inline __attribute__((always_inline)) unsigned sdp_rotated_pulse(
    uint32_t port, uint32_t driven, unsigned value, unsigned high, unsigned sample)
{
    return sdp_pulse_with_setup(port, driven, value, high, sample, 4);
}

static void __attribute__((noinline, section(".highcode"))) sdp_shift_rotated(
    const uint8_t *phases, uint8_t *samples, unsigned count, unsigned early_report)
{
    // Each group has three physical clocks. Determine ownership from the stock
    // connected and no-target traces, then sample only the host-released clock.
    static const uint8_t transition[][3] = {
        {2, 1, 0}, {2, 1, 0}, {2, 1, 0}, {2, 1, 1}, {2, 1, 0},
        {1, 1, 0}, {2, 1, 0}, {2, 0, 0}, {2, 0, 0}, {2, 1, 1},
        {2, 1, 0}, {1, 0, 2},
    };
    const uint32_t port = SDP_PORT_OUT & ~((SDP_CLOCK_MASK) | (SDP_DATA_MASK));
    const uint32_t driven = sdp_direction() | (SDP_DATA_MASK);
    for (unsigned i = 0; i < count; ++i) {
        unsigned first, second, third;
        if (i <= 124) {
            first = i == 124;
            second = 2;
            third = 1;
        } else if (i < 154) {
            first = 2;
            second = 1;
            third = 0;
        } else if (i < 166) {
            first = transition[i - 154][0];
            second = transition[i - 154][1];
            third = transition[i - 154][2];
        } else {
            first = phases[i] & 1U;
            second = (phases[i] >> 1) & 1U;
            third = i < 198 ? 2 : 0;
        }
        const uint32_t high = sdp_scan_clock_profiles[i];
        const unsigned a = sdp_rotated_pulse(port, driven, first, high & 255U, 1);
        const unsigned b = sdp_rotated_pulse(port, driven, second, (high >> 8) & 255U, 1);
        const unsigned c = sdp_rotated_pulse(port, driven, third, high >> 16, 1);
        samples[i] = first == 2 ? a : second == 2 ? b : c;
    }
    const unsigned skip = early_report ? 0 : 125;
    sdp_setup_readback = 0;
    for (unsigned i = 0; i < 32; ++i)
        sdp_setup_readback |= (uint32_t)samples[skip + i] << i;
}


/* The profile bytes describe host timing and GPIO direction from the original
 * SDP captures. Bits 1:0 drive low, drive high, or release TMSC. The upper
 * six bits are TCKC high time in 24 MHz capture samples.
 * Response fields are sampled from the released GPIO during the transfer. */
static const uint8_t edm_ctl_profile[] __attribute__((section(".rodata.aice_edm"))) = {
    0x09, 0x0d, 0x0c, 0x4c, 0x08, 0x08, 0x1e, 0x05, 0x08, 0x1e, 0x08, 0x04, 0x22, 0x08, 0x05, 0x50,
    0x0d, 0x48, 0x09, 0x08, 0x50, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04,
    0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e,
    0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04,
    0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08,
    0x1e, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a,
    0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08,
    0x08, 0x1a, 0x08, 0x04, 0x4a, 0x04, 0x08, 0x1e, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x05, 0x08,
    0x1e, 0x05, 0x08, 0x22, 0x09, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x09, 0x09, 0x4c,
    0x09, 0xc8, 0x09, 0x08, 0x50, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04,
    0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x08, 0x1e,
    0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x08, 0x1e, 0x08,
    0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08,
    0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a,
    0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08,
    0x08, 0x1a, 0x08, 0x04, 0x4a, 0x04, 0x08, 0x1e, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x05, 0x08,
    0x1e, 0x05, 0x08, 0x22, 0x09, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x05, 0x50,
    0x09, 0x3c, 0x09, 0x08, 0x4c, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08,
    0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e,
    0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08,
    0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08,
    0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a,
    0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08,
    0x08, 0x1a, 0x04, 0x04, 0x4e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x22, 0x08, 0x08, 0x1e, 0x09, 0x08,
    0x1e, 0x05, 0x08, 0x1e, 0x09, 0x08, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x09, 0x4e,
    0x09,
};

static const uint8_t edm_dbger_profile[] __attribute__((section(".rodata.aice_edm"))) = {
    0x0d, 0x09, 0x08, 0x4c, 0x05, 0x08, 0x22, 0x08, 0x04, 0x22, 0x09, 0x08, 0x1e, 0x04, 0x09, 0x55,
    0x09, 0x44, 0x0d, 0x0c, 0x50, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04,
    0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a,
    0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x08,
    0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x08,
    0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1e,
    0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08,
    0x08, 0x1a, 0x08, 0x08, 0x4a, 0x05, 0x08, 0x1e, 0x05, 0x08, 0x22, 0x08, 0x04, 0x1e, 0x04, 0x08,
    0x1e, 0x08, 0x04, 0x22, 0x09, 0x05, 0x50, 0x09, 0xc8, 0x0d, 0x0c, 0x50, 0x04, 0x08, 0x1e, 0x08,
    0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08,
    0x1a, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1a,
    0x08, 0x08, 0x1a, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08,
    0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04,
    0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x08, 0x08, 0x1e,
    0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x4a, 0x09, 0x08, 0x22, 0x09,
    0x08, 0x1e, 0x08, 0x08, 0x22, 0x08, 0x08, 0x22, 0x08, 0x08, 0x22, 0x08, 0x09, 0x4e, 0x09,
};

static const uint8_t edm_cmdr_profile[] __attribute__((section(".rodata.aice_edm"))) = {
    0x09, 0x09, 0x08, 0x48, 0x05, 0x08, 0x1e, 0x08, 0x04, 0x22, 0x09, 0x04, 0x1e, 0x04, 0x09, 0x50,
    0x0d, 0x48, 0x0d, 0x0c, 0x50, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04,
    0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e,
    0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04,
    0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08,
    0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1e,
    0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08,
    0x08, 0x1a, 0x08, 0x04, 0x4a, 0x04, 0x08, 0x1e, 0x05, 0x08, 0x22, 0x08, 0x04, 0x1e, 0x04, 0x08,
    0x1e, 0x05, 0x08, 0x22, 0x09, 0x09, 0x4c, 0x09, 0xc8, 0x09, 0x08, 0x50, 0x08, 0x08, 0x1a, 0x08,
    0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08,
    0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a,
    0x08, 0x04, 0x1a, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08,
    0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04,
    0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e,
    0x04, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x4a, 0x04, 0x08, 0x22, 0x09,
    0x08, 0x22, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x05, 0x08, 0x22, 0x08, 0x05, 0x52, 0x09,
};

static const uint8_t edm_dtr_profile[] __attribute__((section(".rodata.aice_edm"))) = {
    0x0d, 0x09, 0x08, 0x48, 0x05, 0x08, 0x22, 0x09, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x09, 0x54,
    0x09, 0x44, 0x0d, 0x0c, 0x50, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08,
    0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a,
    0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08,
    0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04,
    0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1e,
    0x04, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1e, 0x04,
    0x08, 0x1e, 0x08, 0x08, 0x4e, 0x08, 0x04, 0x22, 0x09, 0x05, 0x50, 0x09, 0xc8, 0x0d, 0x0c, 0x50,
    0x04, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04,
    0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08,
    0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e,
    0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08,
    0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08,
    0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x4a,
    0x08, 0x04, 0x22, 0x08, 0x05, 0x4c, 0x09, 0x3c, 0x09, 0x08, 0x50, 0x08, 0x08, 0x1a, 0x08, 0x08,
    0x1a, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a,
    0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04,
    0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04,
    0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e,
    0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04,
    0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x4a, 0x04, 0x08, 0x1e, 0x08, 0x09,
    0x4e, 0x09,
};

// Stock SDP word read. It returns the previous bus data, issues the address,
// then shifts out the requested data before repeating the same address.
// Keep the short control sequences in SRAM for the read scan.
static const uint8_t sdp_word_read_setup[] __attribute__((section(".srodata.aice_word_read"))) = {
    0x09, 0x09, 0x08, 0x4c, 0x04, 0x08, 0x20, 0x08, 0x04, 0x1c, 0x09,
    0x08, 0x1d, 0x04, 0x09, 0x54, 0x09, 0x44, 0x0d, 0x0c, 0x50,
};
static const uint8_t sdp_word_read_wait[] __attribute__((section(".srodata.aice_word_read"))) = {
    0x08, 0x04, 0x1e, 0x09, 0x05, 0x4e, 0x09, 0x28, 0x0c, 0x0c, 0x08,
    0x0c, 0x0c, 0x0c, 0x0c, 0x08, 0x0c, 0x0c, 0xc4, 0x0d, 0x0c, 0x50,
};
static const uint8_t sdp_word_read_exit[] __attribute__((section(".srodata.aice_word_read"))) = {
    0x08, 0x08, 0x1e, 0x04, 0x09, 0x4d, 0x0d, 0x2c, 0x0c, 0x0c, 0x08,
    0x0c, 0x0c, 0x0c, 0x0c, 0x08, 0x08, 0x0c, 0x90,
};


// Short non-data sections of the memory-write scan, loaded to SRAM at startup.
static const uint8_t sdp_word_write_setup[] __attribute__((section(".srodata.aice_word_write"))) = {
    0x09, 0x09, 0x08, 0x48, 0x04, 0x08, 0x20, 0x08, 0x04, 0x1c, 0x09,
    0x08, 0x1d, 0x04, 0x09, 0x54, 0x09, 0x44, 0x0d, 0x0c, 0x50,
};
// Leave four short Idle clocks after the address update before reading its echo.
static const uint8_t sdp_word_write_wait[] __attribute__((section(".srodata.aice_word_write"))) = {
    0x09, 0x04, 0x1e, 0x09, 0x05, 0x4e, 0x09, 0x28,
    0x0c, 0x0c, 0x0c, 0x0c,
    0xc4, 0x0d, 0x0c, 0x50,
};
static const uint8_t sdp_word_write_exit[] __attribute__((section(".srodata.aice_word_write"))) = {
    0x09, 0x04, 0x22, 0x08, 0x05, 0x4e, 0x09, 0x78, 0x48, 0x18,
};

typedef struct {
    uint32_t tdi_high;
    uint32_t tms_high;
    uint32_t tdo_high;
} SdpMemoryTiming;

static void __attribute__((noinline, section(".highcode"))) sdp_shift_edm(
    const uint8_t *pulses, unsigned count, unsigned first_bit, unsigned second_bit,
    uint32_t results[2])
{
    const uint32_t port = SDP_PORT_OUT & ~((SDP_CLOCK_MASK) | (SDP_DATA_MASK));
    const uint32_t driven = sdp_direction() | (SDP_DATA_MASK);
    uint32_t first = 0;
    uint32_t second = 0;
    SDP_PORT_OUT = port;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t pulse = pulses[i];
        const uint32_t bit = sdp_rotated_pulse(port, driven, pulse & 3U, pulse & ~3U, 1);
        if (i - first_bit < 96 && (i - first_bit) % 3 == 0)
            first = (first >> 1) | (bit << 31);
        if (i - second_bit < 96 && (i - second_bit) % 3 == 0)
            second = (second >> 1) | (bit << 31);
    }
    results[0] = first;
    results[1] = second;
}

static void __attribute__((noinline, section(".highcode"))) sdp_shift_memory_control(
    const uint8_t *pulses, unsigned count)
{
    const uint32_t port = SDP_PORT_OUT & ~((SDP_CLOCK_MASK) | (SDP_DATA_MASK));
    const uint32_t driven = sdp_direction() | (SDP_DATA_MASK);
#if defined(CH32X033)
    const uint32_t driven_config = sdp_direction_value(driven);
    const uint32_t released_config = sdp_direction_value(driven & ~SDP_DATA_MASK);
#endif
    SDP_PORT_OUT = port;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t pulse = pulses[i];
#if defined(CH32X033)
        if (pulse & 2U) {
            SDP_DIRECTION_REG = released_config;
        } else {
            SDP_PORT_OUT = port | ((uint32_t)(pulse & 1U) << SDP_DATA_PIN);
            SDP_DIRECTION_REG = driven_config;
        }
        __asm__ volatile("nop" ::: "memory");
        SDP_CLOCK_SET_REG = SDP_CLOCK_SET_VALUE;
        sdp_hold_clock_high(pulse & ~3U);
        SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
#else
        sdp_pulse_with_setup(port, driven, pulse & 3U, pulse & ~3U, 0, 1);
#endif
    }
}

static uint8_t __attribute__((noinline, section(".highcode"))) sdp_send_stock_preamble(
    uint32_t port, uint32_t driven, unsigned direct)
{
    const uint32_t clock = SDP_CLOCK_MASK;
    const uint32_t data = SDP_DATA_MASK;
    const uint32_t released = driven & ~data;
    uint32_t first, second, third;
    __asm__ volatile(
        ".macro stock_wait ticks\n"
        ".if \\ticks > 21\n"
        "li t2, (\\ticks-1)/3\n"
        "4: addi t2, t2, -1\n"
        "bnez t2, 4b\n"
        ".rept (\\ticks-1)%%3\n"
        "nop\n"
        ".endr\n"
        ".else\n"
        ".rept \\ticks\n"
        "nop\n"
        ".endr\n"
        ".endif\n"
        ".endm\n"
        ".macro stock_high_pulse\n"
        "sw %[one_high], 0(%[out])\n"
        "stock_wait 8\n"
        "sw %[one_low], 0(%[out])\n"
        "stock_wait 5\n"
        ".endm\n"
        ".macro stock_write level, high, hold, enable=0\n"
        "sw \\level, 0(%[out])\n"
        ".if \\enable\n"
        "sw %[driven], 0(%[dir])\n"
        ".endif\n"
        "stock_wait 7\n"
        "or t1, \\level, %[clock_mask]\n"
        "sw t1, 0(%[out])\n"
        "stock_wait \\high\n"
        "sw \\level, 0(%[out])\n"
        "stock_wait \\hold\n"
        ".endm\n"
        ".macro stock_read result\n"
        "sw %[released], 0(%[dir])\n"
        "stock_wait 9\n"
        "sw %[zero_high], 0(%[out])\n"
        "stock_wait 14\n"
        "lw \\result, 0(%[pin])\n"
        "stock_wait 9\n"
        "sw %[zero_low], 0(%[out])\n"
        "stock_wait 11\n"
        ".endm\n"

        "sw %[zero_low], 0(%[out])\n"
        "sw %[driven], 0(%[dir])\n"
        "bnez %[direct], 3f\n"
        // A data rise while TCK is high precedes the 230 high-data clocks.
        "sw %[zero_high], 0(%[out])\n"
        "stock_wait 61\n"
        "sw %[one_high], 0(%[out])\n"
        "stock_wait 45\n"
        "sw %[one_low], 0(%[out])\n"
        "stock_wait 6\n"
        "li t0, 45\n"
        "1:\n"
        ".rept 5\n"
        "stock_high_pulse\n"
        ".endr\n"
        "addi t0, t0, -1\n"
        "bnez t0, 1b\n"
        ".rept 4\n"
        "stock_high_pulse\n"
        ".endr\n"
        "sw %[one_high], 0(%[out])\n"
        "stock_wait 26\n"
        "sw %[zero_low], 0(%[out])\n"
        "stock_wait 12\n"

        "li t0, 11\n"
        "2: sw %[zero_high], 0(%[out])\n"
        "stock_wait 10\n"
        "sw %[zero_low], 0(%[out])\n"
        "stock_wait 13\n"
        "addi t0, t0, -1\n"
        "bnez t0, 2b\n"
        "sw %[zero_high], 0(%[out])\n"
        "stock_wait 58\n"
        "sw %[zero_low], 0(%[out])\n"
        "stock_wait 4\n"

        "3: stock_write %[one_low], 7, 5\n"
        "stock_write %[one_low], 9, 5\n"
        "stock_write %[zero_low], 9, 5\n"
        "stock_write %[zero_low], 46, 12\n"
        "stock_write %[one_low], 4, 4\n"
        "stock_write %[zero_low], 4, 0\n"
        "stock_read %[first]\n"
        "stock_write %[one_low], 6, 0, 1\n"
        "stock_write %[zero_low], 4, 0\n"
        "stock_read %[second]\n"
        "stock_write %[one_low], 6, 0, 1\n"
        "stock_write %[zero_low], 4, 0\n"
        "stock_read %[third]\n"
        "stock_write %[one_low], 5, 0, 1\n"
        ".purgem stock_read\n"
        ".purgem stock_write\n"
        ".purgem stock_high_pulse\n"
        ".purgem stock_wait\n"
        : [first] "=&r"(first), [second] "=&r"(second), [third] "=&r"(third)
        : [out] "r"(&SDP_PORT_OUT), [dir] "r"(&SDP_DIRECTION_REG), [pin] "r"(&SDP_PORT_IN),
          [clock_mask] "r"(clock), [zero_low] "r"(port), [zero_high] "r"(port | clock),
          [one_low] "r"(port | data), [one_high] "r"(port | clock | data),
          [driven] "r"(sdp_direction_value(driven)), [released] "r"(sdp_direction_value(released)), [direct] "r"(direct)
        : "t0", "t1", "t2", "memory");
    return ((first & data) != 0) | (((second & data) != 0) << 1) | (((third & data) != 0) << 2);
}

static uint32_t __attribute__((section(".highcode"))) sdp_read_idcode_tight(
    unsigned signal_with_clock_high, unsigned extra_wait, unsigned fast_prefix,
    unsigned turnaround, uint8_t *activation)
{
    enum { id_bits = 32, total_cycles = 166 + id_bits + 2 };
    uint8_t phases[total_cycles];
    // All shifters consume each phase before storing its sample.
    uint8_t *samples = phases;
    unsigned setup_cycles = sdp_pack_scan_setup(phases);
    if (AICE_ENABLE_DIAGNOSTICS && (turnaround & SDP_SCAN_STANDARD_DR)) {
        // Preserve the stock reset clocks, then take the standard TAP path to Shift-DR.
        static const uint8_t enter_dr[] = {1, 3, 1, 0};
        setup_cycles = 161;
        memcpy(phases + setup_cycles, enter_dr, sizeof(enter_dr));
        setup_cycles += sizeof(enter_dr);
    }
    unsigned count = setup_cycles + sdp_pack_id_clocks(phases + setup_cycles);
    phases[count++] = (AICE_ENABLE_DIAGNOSTICS && (turnaround & SDP_SCAN_STANDARD_DR)) ? 2 : 1;
    phases[count++] = 0;

    if (!AICE_ENABLE_DIAGNOSTICS || (turnaround & SDP_PROFILED_CLOCK)) {
        _Static_assert(total_cycles == sizeof(sdp_scan_clock_profiles) /
                       sizeof(sdp_scan_clock_profiles[0]), "SDP clock profile length");
        const uint32_t *profiles = sdp_scan_clock_profiles;
        if (turnaround & SDP_CLEAN_PREAMBLE_START)
            sdp_drive_pins(0);
        else
            sdp_drive_pins(1);
        if (AICE_ENABLE_DIAGNOSTICS && (turnaround & SDP_FAST_CLOCK_DRIVE))
            sdp_pulldown(SDP_CLOCK_MASK, 1);
        const uint32_t port = SDP_PORT_OUT & ~((SDP_CLOCK_MASK) | (SDP_DATA_MASK));
        const uint32_t driven = sdp_direction();
        profiled_scan_start = SysTick->CNTL;
        if (turnaround & SDP_STOCK_PREAMBLE)
            *activation = sdp_send_stock_preamble(port, driven, turnaround & SDP_DIRECT_PREAMBLE);
        else
            sdp_send_tight_preamble(signal_with_clock_high, 230, 12, turnaround, activation);
        if ((turnaround & SDP_REPLAY_EMPTY_SCAN) && *activation == 0) {
            sdp_replay_empty_scan();
            return 0;
        }
        if (AICE_ENABLE_DIAGNOSTICS && (turnaround & (SDP_PHASE_PAD_ONE | SDP_PHASE_PAD_TWO))) {
            sdp_empty_pulse(port, 0, 12, 8);
            if (turnaround & SDP_PHASE_PAD_TWO)
                sdp_empty_pulse(port, 0, 12, 8);
        }
        const unsigned start_cycle = (turnaround & SDP_SHORT_SETUP) ? 124 : 0;
        if (!AICE_ENABLE_DIAGNOSTICS || (turnaround & SDP_ROTATE_READ_PHASE))
            sdp_shift_rotated(phases, samples, count, turnaround & SDP_ROTATE_READ_EARLY);
        else if (turnaround & SDP_PREPARE_NEXT_PHASE)
            sdp_shift_prepared(phases + start_cycle, profiles + start_cycle, samples + start_cycle,
                               count - start_cycle, turnaround & SDP_RELEASE_ON_HIGH, port, driven);
        else
            sdp_shift_profiled(phases + start_cycle, profiles + start_cycle, samples + start_cycle,
                               count - start_cycle, turnaround);
    } else {
        if (activation) {
            sdp_drive_pins(1);
            sdp_send_tight_preamble(signal_with_clock_high, 230, 12, turnaround, activation);
        } else if (fast_prefix) {
            sdp_send_tight_preamble(signal_with_clock_high, 230, 12, 0, NULL);
        } else {
            sdp_send_calibration_preamble(signal_with_clock_high);
        }
        sdp_shift_tight(phases, samples, count, extra_wait, turnaround, NULL, 0);
    }
    uint32_t idcode = 0;
    for (unsigned i = 0; i < id_bits; ++i)
        idcode |= (uint32_t)samples[setup_cycles + i] << i;
    if (AICE_ENABLE_DIAGNOSTICS && (turnaround & SDP_TRACE_READBACK)) {
        sdp_setup_readback = 0;
        for (unsigned i = 0; i < 32; ++i)
            sdp_setup_readback |= (uint32_t)samples[125 + i] << i;
    }
    return idcode;
}

#if AICE_USE_PIOC
enum {
    PIOC_CFG_OFFSET = 0x1c,
    PIOC_RESULT_OFFSET = 0x1d,
    PIOC_START_OFFSET = 0x1e,
    PIOC_DATA_OFFSET = 0x20,
    PIOC_GATE = 1u << 0,
    PIOC_RESET = 1u << 1,
    PIOC_ROUTE_IO0 = 1u << 2,
    PIOC_ROUTE_IO1 = 1u << 3,
    PIOC_RESULT_READY = 1u << 6,
    PIOC_RAM_ADDRESS = 0x20004000u,
    PIOC_NOP = 0x0000,
    PIOC_CLOCK_LOW = 0x410b,  /* BC PORT_IO, 1 */
    PIOC_CLOCK_HIGH = 0x490b, /* BS PORT_IO, 1 */
    PIOC_DATA_LOW = 0x400b,   /* BC PORT_IO, 0 */
    PIOC_DRIVE_DATA = 0x2303, /* MOVA1F 3: both pins output. */
    PIOC_RELEASE_DATA = 0x2302, /* MOVA1F 2: IO1 output, IO0 input. */
    PIOC_SAMPLE_DATA = 0x001e, /* BCTC 2: IO0 input to carry. */
};

#define PIOC_NOP_2 PIOC_NOP, PIOC_NOP
#define PIOC_NOP_4 PIOC_NOP_2, PIOC_NOP_2
#define PIOC_NOP_6 PIOC_NOP_4, PIOC_NOP_2
#define PIOC_NOP_8 PIOC_NOP_4, PIOC_NOP_4
#define PIOC_NOP_16 PIOC_NOP_8, PIOC_NOP_8
#define PIOC_NOP_32 PIOC_NOP_16, PIOC_NOP_16
#define PIOC_NOP_64 PIOC_NOP_32, PIOC_NOP_32

/* RISC8B program, one instruction per word. Each clock edge takes one cycle. */
static const uint16_t pioc_idle_program[] = {
    PIOC_CLOCK_LOW, PIOC_RELEASE_DATA,
    PIOC_NOP_6,
    PIOC_CLOCK_HIGH, PIOC_NOP_4, PIOC_CLOCK_LOW, PIOC_NOP_6,
    PIOC_CLOCK_HIGH, PIOC_NOP_16, PIOC_NOP_2, PIOC_CLOCK_LOW, PIOC_NOP_6,
    PIOC_CLOCK_HIGH, PIOC_NOP_16, PIOC_NOP_2, PIOC_CLOCK_LOW, PIOC_NOP_6,
    PIOC_CLOCK_HIGH, PIOC_NOP_16, PIOC_NOP_8, PIOC_NOP_2, PIOC_CLOCK_LOW, PIOC_NOP_6,
    PIOC_CLOCK_HIGH, PIOC_NOP_64, PIOC_NOP_16, PIOC_NOP_6, PIOC_NOP,
    PIOC_CLOCK_LOW, PIOC_NOP_6,
    PIOC_CLOCK_HIGH, PIOC_NOP_64, PIOC_NOP_64, PIOC_NOP_64, PIOC_NOP_8, PIOC_NOP_2,
};

/* The first 31 triplets repeat. GPIO emits the longer final triplet and all
 * update/idle clocks so the existing bus-write and read pipeline stays intact. */
#define PIOC_RCR(reg) (0x1f00 | (reg))
#define PIOC_WRITE_BIT(reg) \
    PIOC_RCR(reg), 0x00e0, 0x00b0, /* BG2F/BP2F: carry via DATA_EXCH to IO0. */ \
    PIOC_DRIVE_DATA, PIOC_NOP_2, PIOC_CLOCK_HIGH, PIOC_NOP, PIOC_CLOCK_LOW, \
    PIOC_DATA_LOW, PIOC_NOP, PIOC_CLOCK_HIGH, PIOC_NOP, PIOC_CLOCK_LOW, \
    PIOC_RELEASE_DATA, PIOC_NOP_2, PIOC_CLOCK_HIGH, PIOC_NOP_4, PIOC_CLOCK_LOW
#define PIOC_READ_BIT(reg) (0x7000 | PIOC_SAMPLE_ENTRY), PIOC_RCR(reg)
#define PIOC_BITS_2(bit, reg) bit(reg), bit(reg)
#define PIOC_BITS_4(bit, reg) PIOC_BITS_2(bit, reg), PIOC_BITS_2(bit, reg)
#define PIOC_BITS_8(bit, reg) PIOC_BITS_4(bit, reg), PIOC_BITS_4(bit, reg)
#define PIOC_BITS_31(bit) \
    PIOC_BITS_8(bit, PIOC_DATA_OFFSET), PIOC_BITS_8(bit, PIOC_DATA_OFFSET + 1), \
    PIOC_BITS_8(bit, PIOC_DATA_OFFSET + 2), PIOC_BITS_4(bit, PIOC_DATA_OFFSET + 3), \
    PIOC_BITS_2(bit, PIOC_DATA_OFFSET + 3), bit(PIOC_DATA_OFFSET + 3)

// Hold TCKC low and release TMSC while the host switches the pins to PIOC.
#define PIOC_WAIT_FOR_HOST \
    PIOC_CLOCK_LOW, PIOC_DATA_LOW, PIOC_RELEASE_DATA, \
    0x2801, 0x101d, /* Signal CTRL_RD ready. */ \
    0x0014, 0x021e  /* WAITWR; read CTRL_WR to acknowledge start. */

static const uint16_t pioc_write_bits_program[] = {
    PIOC_BITS_31(PIOC_WRITE_BIT), 0x0030, /* RET */
};

enum {
    PIOC_IDLE_ENTRY = 2,
    PIOC_WRITE_BITS_ENTRY = PIOC_IDLE_ENTRY + sizeof(pioc_idle_program) / 2 + 1,
    PIOC_WRITE_ENTRY = PIOC_WRITE_BITS_ENTRY + sizeof(pioc_write_bits_program) / 2,
};

static const uint16_t pioc_write_program[] = {
    PIOC_WAIT_FOR_HOST, 0x7000 | PIOC_WRITE_BITS_ENTRY,
};

#define PIOC_DATA_HIGH 0x480b
#define PIOC_TAIL_PULSE(direction, setup, ...) \
    direction, setup, PIOC_CLOCK_HIGH, __VA_ARGS__, PIOC_CLOCK_LOW
#define PIOC_COPY_WORD_BYTE(reg) (0x0200 | ((reg) + 4)), (0x1000 | (reg))

// The fixed-address FIFO repeats every word after the first. Keep pin ownership
// across the first scan's word boundary and the repeated scan's first 31 bits.
static const uint16_t pioc_repeat_write_program[] = {
    PIOC_WAIT_FOR_HOST, 0x7000 | PIOC_WRITE_BITS_ENTRY,
    PIOC_RCR(PIOC_DATA_OFFSET + 3), 0x00e0, 0x00b0,
    PIOC_TAIL_PULSE(PIOC_DRIVE_DATA, PIOC_NOP_4, PIOC_NOP_4),
    PIOC_DATA_LOW, PIOC_TAIL_PULSE(PIOC_DRIVE_DATA, PIOC_NOP_4, PIOC_NOP_8),
    PIOC_TAIL_PULSE(PIOC_RELEASE_DATA, PIOC_NOP_4, PIOC_NOP_64, PIOC_NOP_8),
    PIOC_DATA_HIGH, PIOC_TAIL_PULSE(PIOC_DRIVE_DATA, PIOC_NOP_4, PIOC_NOP_8),
    PIOC_TAIL_PULSE(PIOC_DRIVE_DATA, PIOC_NOP_4, PIOC_NOP_8),
    PIOC_TAIL_PULSE(PIOC_RELEASE_DATA, PIOC_NOP_4, PIOC_NOP_64, PIOC_NOP_8, PIOC_NOP_4),
    PIOC_TAIL_PULSE(PIOC_DRIVE_DATA, PIOC_NOP_4, PIOC_NOP_8),
    PIOC_DATA_LOW, PIOC_TAIL_PULSE(PIOC_DRIVE_DATA, PIOC_NOP_4, PIOC_NOP_64, PIOC_NOP_32, PIOC_NOP_4),
    PIOC_DATA_HIGH, PIOC_TAIL_PULSE(PIOC_DRIVE_DATA, PIOC_NOP_4, PIOC_NOP_8, PIOC_NOP_4),
    PIOC_DATA_LOW, PIOC_TAIL_PULSE(PIOC_DRIVE_DATA, PIOC_NOP_4, PIOC_NOP_8, PIOC_NOP_4),
    PIOC_TAIL_PULSE(PIOC_RELEASE_DATA, PIOC_NOP_4, PIOC_NOP_64, PIOC_NOP_16),
    PIOC_COPY_WORD_BYTE(PIOC_DATA_OFFSET), PIOC_COPY_WORD_BYTE(PIOC_DATA_OFFSET + 1),
    PIOC_COPY_WORD_BYTE(PIOC_DATA_OFFSET + 2), PIOC_COPY_WORD_BYTE(PIOC_DATA_OFFSET + 3),
    0x7000 | PIOC_WRITE_BITS_ENTRY,
};

static const uint16_t pioc_sample_program[] = {
    PIOC_DRIVE_DATA, PIOC_NOP_4, PIOC_CLOCK_HIGH, PIOC_NOP_4, PIOC_CLOCK_LOW,
    PIOC_NOP_4, PIOC_CLOCK_HIGH, PIOC_NOP_6, PIOC_CLOCK_LOW,
    PIOC_RELEASE_DATA, PIOC_NOP_4, PIOC_CLOCK_HIGH, PIOC_NOP_16, PIOC_NOP_8,
    PIOC_NOP_2, PIOC_SAMPLE_DATA, PIOC_CLOCK_LOW, 0x0030, /* RET */
};

/* Each program ends with a jump to this completion routine. */
static const uint16_t pioc_done_program[] = {
    0x2801, 0x101d, /* MOVL 1; MOVA CTRL_RD */
    0x000c,         /* SLEEP */
};

enum {
    PIOC_REPEAT_WRITE_ENTRY = PIOC_WRITE_ENTRY + sizeof(pioc_write_program) / 2 + 1,
    PIOC_SAMPLE_ENTRY = PIOC_REPEAT_WRITE_ENTRY + sizeof(pioc_repeat_write_program) / 2 + 1,
    PIOC_READ_ENTRY = PIOC_SAMPLE_ENTRY + sizeof(pioc_sample_program) / 2,
};

static const uint16_t pioc_read_program[] = {
    PIOC_WAIT_FOR_HOST, PIOC_BITS_31(PIOC_READ_BIT),
    0x4003, PIOC_RCR(PIOC_DATA_OFFSET + 3), /* Align seven samples in bits 24–30. */
};

enum { PIOC_DONE_ENTRY = PIOC_READ_ENTRY + sizeof(pioc_read_program) / 2 + 1 };
_Static_assert(PIOC_DONE_ENTRY + sizeof(pioc_done_program) / 2 <= 2048,
               "SDP PIOC programs must fit in the 4 KiB instruction RAM");

static uint8_t pioc_ready;

static void sdp_pioc_load(volatile uint16_t *program, const uint16_t *code, unsigned count)
{
    for (unsigned i = 0; i < count; ++i)
        program[i] = code[i];
    program[count] = 0x6000 | PIOC_DONE_ENTRY;
}

static void sdp_pioc_init(void)
{
    volatile uint8_t *io = (volatile uint8_t *)PIOC_BASE;
    volatile uint16_t *program = (volatile uint16_t *)PIOC_RAM_ADDRESS;
    RCC->AHBPCENR |= RCC_AHBPeriph_IO2W;
    AFIO->PCFR1 &= ~AFIO_PCFR1_PIOC_REMAP;
    io[PIOC_CFG_OFFSET] = PIOC_RESET;
    program[0] = PIOC_NOP; /* Reserved reset word. Execution starts at word 1. */
    sdp_pioc_load(program + PIOC_IDLE_ENTRY, pioc_idle_program, sizeof(pioc_idle_program) / 2);
    for (unsigned i = 0; i < sizeof(pioc_write_bits_program) / 2; ++i)
        program[PIOC_WRITE_BITS_ENTRY + i] = pioc_write_bits_program[i];
    sdp_pioc_load(program + PIOC_WRITE_ENTRY, pioc_write_program, sizeof(pioc_write_program) / 2);
    sdp_pioc_load(program + PIOC_REPEAT_WRITE_ENTRY, pioc_repeat_write_program,
                  sizeof(pioc_repeat_write_program) / 2);
    for (unsigned i = 0; i < sizeof(pioc_sample_program) / 2; ++i)
        program[PIOC_SAMPLE_ENTRY + i] = pioc_sample_program[i];
    sdp_pioc_load(program + PIOC_READ_ENTRY, pioc_read_program, sizeof(pioc_read_program) / 2);
    for (unsigned i = 0; i < sizeof(pioc_done_program) / 2; ++i)
        program[PIOC_DONE_ENTRY + i] = pioc_done_program[i];
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    pioc_ready = 1;
}

enum SdpPiocStatus { SDP_PIOC_UNAVAILABLE, SDP_PIOC_DONE, SDP_PIOC_TIMEOUT };

static enum SdpPiocStatus __attribute__((section(".highcode"))) sdp_pioc_run(
    unsigned entry, uint32_t word, uint32_t *samples)
{
    if (!pioc_ready)
        return SDP_PIOC_UNAVAILABLE;
    /* USB bus reset releases both SDP pins from its ISR. Serialize hand-off. */
    const unsigned usb_irq_enabled = NVIC_GetStatusIRQ(USBFS_IRQn);
    NVIC_DisableIRQ(USBFS_IRQn);
    if (!(sdp_direction() & SDP_CLOCK_MASK)) {
        if (usb_irq_enabled)
            NVIC_EnableIRQ(USBFS_IRQn);
        return SDP_PIOC_UNAVAILABLE;
    }
    volatile uint8_t *io = (volatile uint8_t *)PIOC_BASE;
    volatile uint16_t *program = (volatile uint16_t *)PIOC_RAM_ADDRESS;
    uint32_t gpio = SDP_DIRECTION_REG;
    unsigned routes = PIOC_ROUTE_IO1;
    unsigned pin_mask = 0xfu << SDP_CLOCK_CFG_SHIFT;
    unsigned alternate = GPIO_CFGLR_OUT_50Mhz_AF_PP << SDP_CLOCK_CFG_SHIFT;
    if (entry == PIOC_IDLE_ENTRY) {
        sdp_clock_write(1);
    } else {
        sdp_clock_write(0);
        sdp_data_write(0);
        routes |= PIOC_ROUTE_IO0;
        pin_mask |= 0xfu << SDP_DATA_CFG_SHIFT;
        alternate |= GPIO_CFGLR_OUT_50Mhz_AF_PP << SDP_DATA_CFG_SHIFT;
        gpio = (gpio & ~(0xfu << SDP_DATA_CFG_SHIFT)) |
               (GPIO_CFGLR_IN_FLOAT << SDP_DATA_CFG_SHIFT);
    }
    program[1] = 0x6000 | entry;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    (void)io[PIOC_RESULT_OFFSET];
    const uint32_t gpio_alternate = (gpio & ~pin_mask) | alternate;
    if (entry == PIOC_IDLE_ENTRY) {
        SDP_DIRECTION_REG = gpio_alternate;
        io[PIOC_CFG_OFFSET] = routes | PIOC_GATE;
    } else {
        SDP_DIRECTION_REG = gpio;
        io[PIOC_CFG_OFFSET] = PIOC_GATE;
        *(volatile uint32_t *)(PIOC_BASE + PIOC_DATA_OFFSET) = word;
        if (entry == PIOC_REPEAT_WRITE_ENTRY)
            *(volatile uint32_t *)(PIOC_BASE + PIOC_DATA_OFFSET + 4) = word;
        const uint32_t start = funSysTick32();
        while (!(io[PIOC_CFG_OFFSET] & PIOC_RESULT_READY) &&
               (uint32_t)(funSysTick32() - start) < Ticks_from_Us(100)) {}
        if (!(io[PIOC_CFG_OFFSET] & PIOC_RESULT_READY)) {
            io[PIOC_CFG_OFFSET] = PIOC_RESET;
            pioc_ready = 0;
            sdp_reset();
            if (usb_irq_enabled)
                NVIC_EnableIRQ(USBFS_IRQn);
            return SDP_PIOC_TIMEOUT;
        }
        (void)io[PIOC_RESULT_OFFSET];
        io[PIOC_CFG_OFFSET] = routes | PIOC_GATE;
        SDP_DIRECTION_REG = gpio_alternate;
        io[PIOC_START_OFFSET] = 1;
    }
    const uint32_t start = funSysTick32();
    while (!(io[PIOC_CFG_OFFSET] & PIOC_RESULT_READY) &&
           (uint32_t)(funSysTick32() - start) < Ticks_from_Us(100)) {}
    const unsigned completed = (io[PIOC_CFG_OFFSET] & PIOC_RESULT_READY) != 0;
    (void)io[PIOC_RESULT_OFFSET];
    if (completed && samples)
        *samples = *(volatile uint32_t *)(PIOC_BASE + PIOC_DATA_OFFSET);
    SDP_DIRECTION_REG = gpio;
    io[PIOC_CFG_OFFSET] = PIOC_RESET;
    pioc_ready = completed;
    if (!completed && entry != PIOC_IDLE_ENTRY)
        sdp_reset();
    if (usb_irq_enabled)
        NVIC_EnableIRQ(USBFS_IRQn);
    return completed ? SDP_PIOC_DONE : SDP_PIOC_TIMEOUT;
}
#endif

// Stock AICE idles with TMSC low and repeats six unequal TCK pulses.
void __attribute__((section(".highcode"))) sdp_idle_clock_burst(void)
{
#if AICE_USE_PIOC
    if (sdp_pioc_run(PIOC_IDLE_ENTRY, 0, NULL) == SDP_PIOC_DONE)
        return;
#endif
    __asm__ volatile(
        ".macro idle_pulse high\n"
        "sw %[set_value], 0(%[set])\n"
        ".rept \\high\n"
        "nop\n"
        ".endr\n"
        "sw %[clear_value], 0(%[clear])\n"
        ".rept 6\n"
        "nop\n"
        ".endr\n"
        ".endm\n"
        "sw %[clear_value], 0(%[clear])\n"
        ".rept 6\n"
        "nop\n"
        ".endr\n"
        "idle_pulse 4\n"
        "idle_pulse 18\n"
        "idle_pulse 18\n"
        "idle_pulse 26\n"
        "idle_pulse 87\n"
        // Keep TCK high while main checks for USB work and polls the timer.
        "sw %[set_value], 0(%[set])\n"
        ".rept 202\n"
        "nop\n"
        ".endr\n"
        ".purgem idle_pulse\n"
        :
        : [set_value] "r"(SDP_CLOCK_SET_VALUE), [clear_value] "r"(SDP_CLOCK_CLEAR_VALUE),
          [set] "r"(&SDP_CLOCK_SET_REG), [clear] "r"(&SDP_CLOCK_CLEAR_REG)
        : "memory");
}

static inline __attribute__((always_inline)) void sdp_fixed_clock(unsigned high, unsigned low)
{
    SDP_CLOCK_SET_REG = SDP_CLOCK_SET_VALUE;
    __asm__ volatile(".rept %c0\n\tnop\n\t.endr" :: "i"(high) : "memory");
    SDP_CLOCK_CLEAR_REG = SDP_CLOCK_CLEAR_VALUE;
    __asm__ volatile(".rept %c0\n\tnop\n\t.endr" :: "i"(low) : "memory");
}

static void __attribute__((section(".highcode"))) sdp_empty_clocks_until(
    uint32_t start, uint32_t ticks, unsigned range)
{
    while ((uint32_t)(SysTick->CNTL - start) < ticks) {
        if (range == 0) {
            sdp_fixed_clock(4, 13);
            sdp_fixed_clock(4, 13);
            sdp_fixed_clock(25, 16);
        } else if (range == 1) {
            sdp_fixed_clock(8, 5);
            sdp_fixed_clock(8, 5);
            sdp_fixed_clock(8, 5);
        } else if (range == 3) {
            sdp_clock_write(1);
            sdp_hold_clock_high(70);
            sdp_clock_write(0);
        } else {
            sdp_fixed_clock(22, 22);
        }
    }
}

static void __attribute__((section(".highcode"))) sdp_empty_tail_fast_clocks(void)
{
    // The original keeps D4 high for a burst of 230 clocks at about 5.6 MHz.
    __asm__ volatile(
        "li t0, 46\n"
        "1:\n"
        ".rept 5\n"
        "sw %[set_value], 0(%[set])\n"
        ".rept 9\n"
        "nop\n"
        ".endr\n"
        "sw %[clear_value], 0(%[clear])\n"
        ".rept 5\n"
        "nop\n"
        ".endr\n"
        ".endr\n"
        "addi t0, t0, -1\n"
        "bnez t0, 1b\n"
        :
        : [set_value] "r"(SDP_CLOCK_SET_VALUE), [clear_value] "r"(SDP_CLOCK_CLEAR_VALUE),
          [set] "r"(&SDP_CLOCK_SET_REG), [clear] "r"(&SDP_CLOCK_CLEAR_REG)
        : "t0", "memory");
}

static void __attribute__((section(".highcode"))) sdp_empty_probe_tail(uint32_t start)
{
    // D4 transitions relative to the start of the short segment in the unloaded trace.
    static const uint16_t edges[] = {
        0, 163, 1550, 5683, 6067, 6125, 14054, 14179, 14225, 14258, 16367, 16633,
    };
    sdp_empty_clocks_until(start, 125900, 0);
    const uint32_t tail_start = SysTick->CNTL;
    for (unsigned i = 0; i < sizeof(edges) / sizeof(edges[0]); ++i) {
        if (i == 1) {
            sdp_fixed_clock(7, 7);
            sdp_fixed_clock(69, 10);
            sdp_fixed_clock(10, 6);
            sdp_wait_from_edge(tail_start, edges[i]);
        } else if (i == 2) {
            // The stock probe changes rate, then holds TCK high for about 6.8 us.
            sdp_empty_clocks_until(tail_start, 250, 1);
            sdp_empty_clocks_until(tail_start, 818, 3);
            sdp_clock_write(1);
            sdp_wait_from_edge(tail_start, 1508);
            sdp_clock_write(0);
            __asm__ volatile(".rept 5\n\tnop\n\t.endr" ::: "memory");
            sdp_clock_write(1);
            sdp_wait_from_edge(tail_start, edges[i]);
        } else if (i == 3) {
            sdp_clock_write(0);
            sdp_empty_tail_fast_clocks();
            sdp_wait_from_edge(tail_start, edges[i]);
        } else if (i == 5) {
            sdp_fixed_clock(8, 6);
            sdp_fixed_clock(8, 6);
            sdp_wait_from_edge(tail_start, edges[i]);
        } else {
            sdp_empty_clocks_until(tail_start, edges[i], 2);
        }
        sdp_data_write((i & 1U) == 0);
    }
    sdp_clock_write(1);
    sdp_wait_from_edge(SysTick->CNTL, 26100);
}


void sdp_reset(void)
{
    transfer_led_state = TRANSFER_LED_IDLE;
    sdp_release_pins();
    funDigitalWrite(AICE_LED_PIN, 1);
    target_poll_interval = 0;
}

void sdp_init(void)
{
#if defined(CH32X033)
    funGpioInitAll();
    AFIO->PCFR1 = (AFIO->PCFR1 & ~AFIO_PCFR1_SWJ_CFG) | AFIO_PCFR1_SWJ_CFG_DISABLE;
#if AICE_USE_PIOC
    sdp_pioc_init();
#endif
#else
    R16_PIN_ALTERNATE &= ~RB_PIN_DEBUG_EN;
#endif
    sdp_release_pins();
    funDigitalWrite(AICE_LED_PIN, 1);
#if defined(CH32X033)
    funPinMode(AICE_LED_PIN, GPIO_CFGLR_OUT_2Mhz_PP);
#else
    funPinMode(AICE_LED_PIN, GPIO_ModeOut_PP_5mA);
#endif
}

unsigned sdp_connected(void)
{
    return target_poll_interval == SDP_CONNECTED_POLL_TICKS;
}

unsigned sdp_poll_due(uint32_t now)
{
    return now - last_target_poll >= target_poll_interval;
}

unsigned sdp_check_connection(void)
{
    uint32_t config;
    const unsigned connected = sdp_edm_transfer(SDP_READ_EDMSR, EDM_CFG, 0, &config) &&
        config != 0 && config != UINT32_MAX;
    last_target_poll = SysTick->CNTL;
    if (!connected) {
        target_poll_interval = SDP_DISCONNECTED_POLL_TICKS;
        transfer_led_state = TRANSFER_LED_IDLE;
        funDigitalWrite(AICE_LED_PIN, 1);
    }
    return connected;
}

unsigned sdp_led_due(uint32_t now)
{
    return transfer_led_state != TRANSFER_LED_IDLE &&
        (now - transfer_led_tick >= TRANSFER_LED_HALF_PERIOD ||
         now - last_transfer_tick >= TRANSFER_LED_IDLE_TIMEOUT);
}

uint32_t sdp_scan(unsigned restart)
{
    if (restart)
        target_poll_interval = 0;
    uint8_t activation;
    const unsigned was_connected = target_poll_interval == SDP_CONNECTED_POLL_TICKS;
    unsigned scan = SDP_FAST_ACTIVATION | SDP_SAMPLE_ACTIVATION |
        SDP_PROFILED_CLOCK | SDP_ROTATE_READ_PHASE;
    if (was_connected)
        scan |= SDP_STOCK_PREAMBLE | SDP_DIRECT_PREAMBLE | SDP_CLEAN_PREAMBLE_START;
    else
        scan |= SDP_REPLAY_EMPTY_SCAN;
    const uint32_t id = sdp_read_idcode_tight(1, 0, 1, scan, &activation);
    sdp_drive_pins(0);
    if (!was_connected && activation == 0 && id != BP26_IDCODE)
        sdp_empty_probe_tail(profiled_scan_start);

    const unsigned connected = id == BP26_IDCODE;
    if (!connected || !was_connected) {
        transfer_led_state = TRANSFER_LED_IDLE;
        funDigitalWrite(AICE_LED_PIN, !connected);
    }
    target_poll_interval = connected ? SDP_CONNECTED_POLL_TICKS : SDP_DISCONNECTED_POLL_TICKS;
    last_target_poll = profiled_scan_start;
    return connected ? id : 0;
}

static void sdp_exchange_edmsr(uint8_t *pulses, unsigned address, unsigned write,
                               uint32_t value, uint32_t results[2])
{
    enum { write_data_bit = 21, first_header = 117, header_period = 128 };
    memcpy(pulses, edm_ctl_profile, sizeof(edm_ctl_profile));
    // Each of the three headers carries the seven-bit register address and write bit.
    for (unsigned i = 0; i < 3; ++i) {
        uint8_t *header = pulses + first_header + i * header_period;
        for (unsigned bit = 0; bit < 7; ++bit)
            header[3 * bit] = (header[3 * bit] & ~1U) | ((address >> bit) & 1U);
        header[21] |= write;
    }
    if (write) {
        for (unsigned bit = 0; bit < 32; ++bit)
            pulses[write_data_bit + 3 * bit] |= (value >> bit) & 1U;
    }
    sdp_shift_edm(pulses, sizeof(edm_ctl_profile), write ? write_data_bit : 151, 279, results);
    sdp_drive_pins(0);
}

static void note_target_transfer(void)
{
    last_transfer_tick = SysTick->CNTL;
    if (transfer_led_state == TRANSFER_LED_IDLE) {
        transfer_led_tick = last_transfer_tick;
        transfer_led_state = TRANSFER_LED_ON;
        funDigitalWrite(AICE_LED_PIN, 1);
    }
}

void sdp_update_led(uint32_t now)
{
    if (transfer_led_state == TRANSFER_LED_IDLE)
        return;

    if (now - last_transfer_tick >= TRANSFER_LED_IDLE_TIMEOUT) {
        transfer_led_state = TRANSFER_LED_IDLE;
        funDigitalWrite(AICE_LED_PIN, 0);
    } else if (now - transfer_led_tick >= TRANSFER_LED_HALF_PERIOD) {
        transfer_led_tick = now;
        transfer_led_state = transfer_led_state == TRANSFER_LED_ON ? TRANSFER_LED_OFF : TRANSFER_LED_ON;
        funDigitalWrite(AICE_LED_PIN, transfer_led_state == TRANSFER_LED_ON);
    }
}

static void __attribute__((noinline, section(".highcode"))) sdp_prepare_memory_field(
    uint8_t *pulses, const SdpMemoryTiming *timing, uint32_t word,
    unsigned count, unsigned tdo_base)
{
    uint32_t tdi_high = timing->tdi_high;
    uint32_t tms_high = timing->tms_high;
    uint32_t tdo_high = timing->tdo_high;
    for (unsigned i = 0; i < count; ++i, pulses += 3) {
        pulses[0] = (uint8_t)(4U + ((tdi_high & 1U) << 2) + (word & 1U));
        pulses[1] = (uint8_t)(4U + ((tms_high & 1U) << 2));
        pulses[2] = (uint8_t)(tdo_base + ((tdo_high & 1U) << 2));
        word >>= 1;
        tdi_high >>= 1;
        tms_high >>= 1;
        tdo_high >>= 1;
    }
}

static uint32_t sdp_load_be32(const uint8_t *data)
{
    return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
           ((uint32_t)data[2] << 8) | data[3];
}

static inline __attribute__((always_inline)) uint32_t sdp_memory_triplet(
    uint32_t tdi, uint32_t tms, uint32_t driven_config, uint32_t released_config,
    unsigned target_hold, unsigned sample)
{
    const uint32_t clock = SDP_CLOCK_MASK;
    const uint32_t data = SDP_DATA_MASK;
    SDP_PORT_OUT = tdi;
    SDP_DIRECTION_REG = driven_config;
    SDP_PORT_OUT = tdi | clock;
    __asm__ volatile("nop" ::: "memory");
    SDP_PORT_OUT = tms;
    __asm__ volatile("nop" ::: "memory");
    SDP_PORT_OUT = tms | clock;
    __asm__ volatile("nop" ::: "memory");

    // Release D4 after the two host phases and sample it on the third clock.
    SDP_PORT_OUT = tms;
    SDP_DIRECTION_REG = released_config;
    SDP_PORT_OUT = tms | clock;
    sdp_hold_clock_high(target_hold);
    const uint32_t bit = sample ? (SDP_PORT_IN & data) != 0 : 0;
    SDP_PORT_OUT = tms;
    return bit;
}

static uint32_t __attribute__((noinline, section(".highcode"))) sdp_shift_memory_bits(
    const uint8_t *pulses, unsigned count, unsigned sample)
{
    const uint32_t clock = SDP_CLOCK_MASK;
    const uint32_t data = SDP_DATA_MASK;
    const uint32_t port = SDP_PORT_OUT & ~(clock | data);
    const uint32_t driven = sdp_direction() | data;
    const uint32_t driven_config = sdp_direction_value(driven);
    const uint32_t released_config = sdp_direction_value(driven & ~data);
    uint32_t echo = 0;

    for (unsigned i = 0; i < count; ++i, pulses += 3) {
        const uint32_t tdi = port | ((pulses[0] & 1U) << SDP_DATA_PIN);
        const uint32_t tms = port | ((pulses[1] & 1U) << SDP_DATA_PIN);
        const uint32_t bit = sdp_memory_triplet(tdi, tms, driven_config, released_config,
                                               pulses[2] & ~3U, sample);
        echo = (echo >> 1) | (bit << 31);
    }
    return echo;
}

static uint32_t __attribute__((noinline, section(".highcode"))) sdp_shift_memory_field(
    uint32_t input, uint32_t hold_mask, unsigned count, unsigned hold, unsigned last_hold,
    unsigned sample)
{
    const uint32_t clock = SDP_CLOCK_MASK;
    const uint32_t data = SDP_DATA_MASK;
    const uint32_t port = SDP_PORT_OUT & ~(clock | data);
    const uint32_t driven = sdp_direction() | data;
    const uint32_t driven_config = sdp_direction_value(driven);
    const uint32_t released_config = sdp_direction_value(driven & ~data);
    uint32_t result = 0;

    for (; count > 1; --count) {
        const uint32_t tdi = port | ((input & 1U) << SDP_DATA_PIN);
        const unsigned target_hold = hold + ((hold_mask & 1U) << 2);
        const uint32_t bit = sdp_memory_triplet(tdi, port, driven_config, released_config,
                                               target_hold, sample);
        result = (result >> 1) | (bit << 31);
        input >>= 1;
        hold_mask >>= 1;
    }
    const uint32_t tdi = port | ((input & 1U) << SDP_DATA_PIN);
    const uint32_t bit = sdp_memory_triplet(tdi, port, driven_config, released_config, last_hold, sample);
    return (result >> 1) | (bit << 31);
}

#if defined(CH32X033)
static inline __attribute__((always_inline)) void sdp_fastout_gpio_bits(
    uint32_t port, uint32_t driven, uint32_t value, unsigned bits);

static void __attribute__((noinline, section(".highcode"))) sdp_shift_unsampled_read_field(
    uint32_t input, unsigned count, unsigned last_hold)
{
    const uint32_t port = SDP_PORT_OUT & ~(SDP_CLOCK_MASK | SDP_DATA_MASK);
    const uint32_t driven = sdp_direction() | SDP_DATA_MASK;
    sdp_fastout_gpio_bits(port, driven, input, count - 1);
    const uint32_t tdi = port | (((input >> (count - 1)) & 1U) << SDP_DATA_PIN);
    sdp_memory_triplet(tdi, port, sdp_direction_value(driven),
                       sdp_direction_value(driven & ~SDP_DATA_MASK), last_hold, 0);
}

static uint32_t __attribute__((noinline, section(".highcode"))) sdp_shift_sampled_read_data(void)
{
    const uint32_t port = SDP_PORT_OUT & ~(SDP_CLOCK_MASK | SDP_DATA_MASK);
    const uint32_t driven = sdp_direction() | SDP_DATA_MASK;
    const uint32_t driven_config = sdp_direction_value(driven);
    const uint32_t released_config = sdp_direction_value(driven & ~SDP_DATA_MASK);
    const uint32_t high = port | SDP_CLOCK_MASK;
    unsigned remaining = 31;
    uint32_t value = 0;
    uint32_t sample;

    // The first two clocks drive zero. Release TMSC for the third clock.
    __asm__ volatile(
        "1: sw %[port], 0(%[out])\n"
        "sw %[driven], 0(%[dir])\n"
        "sw %[high], 0(%[out])\n"
        "nop\n"
        "sw %[port], 0(%[out])\n"
        "nop\n"
        "sw %[high], 0(%[out])\n"
        "nop\n"
        "sw %[port], 0(%[out])\n"
        "sw %[released], 0(%[dir])\n"
        "sw %[high], 0(%[out])\n"
        ".rept 8\n nop\n .endr\n"
        "lw %[sample], 0(%[in])\n"
        "sw %[port], 0(%[out])\n"
        "srli %[sample], %[sample], %c[data_pin]\n"
        "slli %[sample], %[sample], 31\n"
        "srli %[value], %[value], 1\n"
        "or %[value], %[value], %[sample]\n"
        "addi %[remaining], %[remaining], -1\n"
        "bnez %[remaining], 1b\n"
        : [value] "+&r"(value), [remaining] "+&r"(remaining), [sample] "=&r"(sample)
        : [out] "r"(&SDP_PORT_OUT), [in] "r"(&SDP_PORT_IN), [dir] "r"(&SDP_DIRECTION_REG),
          [port] "r"(port), [high] "r"(high), [driven] "r"(driven_config),
          [released] "r"(released_config), [data_pin] "i"(SDP_DATA_PIN)
        : "memory");

    const uint32_t last = sdp_memory_triplet(port, port, driven_config, released_config, 72, 1);
    return (value >> 1) | (last << 31);
}
#endif

uint32_t sdp_read_mem_word(uint32_t word_address)
{
    note_target_transfer();
    sdp_shift_memory_control(sdp_word_read_setup, sizeof(sdp_word_read_setup));
    // Drain the previous data, submit the address, then collect the requested data.
#if defined(CH32X033)
    sdp_shift_unsampled_read_field(0, 32, 72);
    sdp_shift_unsampled_read_field(word_address, 30, 32);
#else
    sdp_shift_memory_field(0, 0x62108421U, 32, 24, 72, 0);
    sdp_shift_memory_field(word_address, 0x2929490bU, 30, 28, 32, 0);
#endif
    sdp_shift_memory_control(sdp_word_read_wait, sizeof(sdp_word_read_wait));
#if defined(CH32X033)
    const uint32_t value = sdp_shift_sampled_read_data();
    sdp_shift_unsampled_read_field(word_address, 30, 32);
#else
    const uint32_t value = sdp_shift_memory_field(0, 0x6318c423U, 32, 24, 72, 1);
    sdp_shift_memory_field(word_address, 0x2d29495bU, 30, 28, 32, 0);
#endif
    sdp_shift_memory_control(sdp_word_read_exit, sizeof(sdp_word_read_exit));
    sdp_drive_pins(0);
    return value;
}

unsigned sdp_transfer_mem_narrow(uint32_t address, unsigned width, unsigned write,
                                 uint32_t *value)
{
    // Byte and halfword accesses have different TAP setup bits and address widths.
    static const uint8_t setup[] = {
        0x09, 0x09, 0x08, 0x4c, 0x04, 0x08, 0x21, 0x09, 0x04, 0x1c, 0x08,
        0x08, 0x1d, 0x05, 0x09, 0x54, 0x09, 0x44, 0x0d, 0x0c, 0x50,
    };
    static const SdpMemoryTiming timing = {0, 1, 0};
    uint8_t pulses[96];
    const unsigned byte_access = width == 8;
    const unsigned address_bits = byte_access ? 32 : 31;
    const unsigned idle_clocks = write ? 6 : 9;

    note_target_transfer();
    memcpy(pulses, setup, sizeof(setup));
    if (byte_access) {
        pulses[4] |= 1;
        if (!write) {
            pulses[6] &= ~1U;
            pulses[9] |= 1;
        }
    }
    sdp_shift_memory_control(pulses, sizeof(setup));

    sdp_prepare_memory_field(pulses, &timing, write ? *value : 0, width, 26);
    sdp_shift_memory_bits(pulses, width, 0);
    sdp_prepare_memory_field(pulses, &timing, address, address_bits, 30);
    sdp_shift_memory_bits(pulses, address_bits, 0);

    // The narrow write updates the bus before a six-clock idle, and the read
    // uses a nine-clock idle. Both scans then return data and the address echo.
    memcpy(pulses, sdp_word_read_wait, 8);
    pulses[0] |= write;
    memset(pulses + 8, 0x0c, idle_clocks);
    memcpy(pulses + 8 + idle_clocks, sdp_word_read_wait + 18, 4);
    sdp_shift_memory_control(pulses, 12 + idle_clocks);

    sdp_prepare_memory_field(pulses, &timing, 0, width, 26);
    const uint32_t result = sdp_shift_memory_bits(pulses, width, !write) >> (32 - width);
    sdp_prepare_memory_field(pulses, &timing, address, address_bits, 30);
    const uint32_t echo = sdp_shift_memory_bits(pulses, address_bits, 1) >> (32 - address_bits);

    memcpy(pulses, sdp_word_read_exit, 8);
    pulses[0] |= write;
    memset(pulses + 8, 0x0c, idle_clocks);
    pulses[8 + idle_clocks] = write ? 0x80 : 0x98;
    pulses[9 + idle_clocks] = 0x48;
    pulses[10 + idle_clocks] = 0x18;
    sdp_shift_memory_control(pulses, 11 + idle_clocks);
    sdp_drive_pins(0);

    // The returned direction occupies the last clock in the address field.
    // The other clocks carry the request address shifted right by one bit.
    const uint32_t expected = (address >> 1) | ((uint32_t)write << (address_bits - 1));
    if (echo != expected)
        return 0;
    if (!write)
        *value = result;
    return 1;
}

static uint32_t sdp_shift_short_word_write(uint32_t address, uint32_t value)
{
    enum { update_triplets = 2, update_clocks = 3 * update_triplets, exit_triplet = 3 };
    sdp_shift_memory_control(sdp_word_write_setup, sizeof(sdp_word_write_setup));
    sdp_shift_memory_field(value, 0x6cd22499U, 32, 12, 72, 0);
    sdp_shift_memory_field(address, 0x24a5252dU, 30, 16, 32, 0);
    sdp_shift_memory_bits(sdp_word_write_wait, update_triplets, 0);
    sdp_shift_memory_control(sdp_word_write_wait + update_clocks,
                             sizeof(sdp_word_write_wait) - update_clocks);

    // Discard pending bus data, then sample the address echo through the first
    // exit triplet, whose TDI is high. The echo is validated by the caller.
    sdp_shift_memory_field(0, 0x0c6339ccU, 32, 12, 72, 0);
    const uint32_t echo = sdp_shift_memory_field(address | (1U << 30), 0x2d2d6529U,
                                                  31, 16, 32, 1);
    sdp_shift_memory_control(sdp_word_write_exit + exit_triplet,
                             sizeof(sdp_word_write_exit) - exit_triplet);
    return echo;
}

unsigned sdp_write_mem_words(const uint8_t *requests, unsigned count)
{
    unsigned completed = 0;
    for (; completed < count; ++completed, requests += 12) {
        note_target_transfer();
        const uint32_t address = sdp_load_be32(requests + 4);
        const uint32_t value = sdp_load_be32(requests + 8);
        const uint32_t echo = sdp_shift_short_word_write(address, value);
        sdp_drive_pins(0);
        // The first echo bit can still carry the previous TDO phase.
        if ((echo ^ (0x40000000U | address)) & ~1U)
            break;
    }
    return completed;
}

static inline __attribute__((always_inline)) void sdp_fastout_gpio_bits(
    uint32_t port, uint32_t driven, uint32_t value, unsigned bits)
{
    const uint32_t clock = SDP_CLOCK_MASK;
    const uint32_t data = SDP_DATA_MASK;
    const uint32_t released = driven & ~data;
    const uint32_t control_high = port | clock;

    uint32_t level = port | ((value & 1U) << SDP_DATA_PIN);
    uint32_t level_high = level | clock;
    // Schedule the next TDI level during the target phase.
    __asm__ volatile(
        "1: sw %[level], 0(%[out])\n"
        "sw %[driven], 0(%[dir])\n"
        "sw %[level_high], 0(%[out])\n"
        "sw %[port], 0(%[out])\n"
        "sw %[high], 0(%[out])\n"
        "sw %[port], 0(%[out])\n"
        "sw %[released], 0(%[dir])\n"
        "sw %[high], 0(%[out])\n"
        "srli %[value], %[value], 1\n"
        "andi %[level], %[value], 1\n"
        "slli %[level], %[level], %c[data_pin]\n"
        "or %[level], %[level], %[port]\n"
        "or %[level_high], %[level], %[clock]\n"
        "addi %[bits], %[bits], -1\n"
        "bnez %[bits], 1b\n"
        "sw %[port], 0(%[out])\n"
        : [level] "+&r"(level), [level_high] "+&r"(level_high),
          [value] "+&r"(value), [bits] "+&r"(bits)
        : [data_pin] "i"(SDP_DATA_PIN), [port] "r"(port), [clock] "r"(clock), [high] "r"(control_high),
          [out] "r"(&SDP_PORT_OUT), [dir] "r"(&SDP_DIRECTION_REG),
          [driven] "r"(sdp_direction_value(driven)), [released] "r"(sdp_direction_value(released))
        : "memory");

}

static inline __attribute__((always_inline)) void sdp_fastout_tail(
    uint32_t port, uint32_t driven, uint32_t value, unsigned start_write, unsigned wait_clocks)
{
    // Keep the longer boundary clock at the end of the 32-bit field.
    sdp_rotated_pulse(port, driven, value >> 31, 4, 0);
    sdp_rotated_pulse(port, driven, 0, 8, 0);
    sdp_rotated_pulse(port, driven, 2, 72, 0);
    sdp_rotated_pulse(port, driven, start_write, 8, 0);
    sdp_rotated_pulse(port, driven, 1, 8, 0);
    sdp_rotated_pulse(port, driven, 2, 76, 0);
    sdp_rotated_pulse(port, driven, 1, 8, 0);
    if (wait_clocks) {
        for (unsigned i = 1; i < wait_clocks; ++i)
            sdp_rotated_pulse(port, driven, 0, 12, 0);
        sdp_rotated_pulse(port, driven, 0, 100, 0);
        sdp_rotated_pulse(port, driven, 1, 12, 0);
        sdp_rotated_pulse(port, driven, 0, 12, 0);
        sdp_rotated_pulse(port, driven, 2, 80, 0);
    } else {
        sdp_rotated_pulse(port, driven, 0, 120, 0);
        sdp_rotated_pulse(port, driven, 0, 72, 0);
        sdp_rotated_pulse(port, driven, 0, 24, 0);
    }
}

static unsigned __attribute__((noinline, section(".highcode"))) sdp_fastout_shift(
    uint32_t port, uint32_t driven, uint32_t value, unsigned start_write,
    unsigned wait_clocks, unsigned repeat)
{
#if AICE_USE_PIOC
    const unsigned entry = repeat ? PIOC_REPEAT_WRITE_ENTRY : PIOC_WRITE_ENTRY;
    const enum SdpPiocStatus status = sdp_pioc_run(entry, value, NULL);
    if (status == SDP_PIOC_TIMEOUT)
        return 0;
    if (status == SDP_PIOC_DONE) {
        sdp_fastout_tail(port, driven, value, start_write, wait_clocks);
        return 1;
    }
#endif
    for (unsigned scan = 0; scan <= repeat; ++scan) {
        sdp_fastout_gpio_bits(port, driven, value, 31);
        sdp_fastout_tail(port, driven, value, start_write, wait_clocks);
    }
    return 1;
}

static void sdp_enter_bus_data_scan(uint32_t port, uint32_t driven)
{
    static const uint8_t setup[] = {
        0x09, 0x09, 0x08, 0x48, 0x04, 0x08, 0x21, 0x09, 0x04, 0x1c, 0x09,
        0x08, 0x1d, 0x04, 0x09, 0x54, 0x09, 0x44, 0x0d, 0x0c, 0x50,
    };
    SDP_PORT_OUT = port;
    for (unsigned i = 0; i < sizeof(setup); ++i)
        sdp_rotated_pulse(port, driven, setup[i] & 3U, setup[i] & ~3U, 0);
}

static unsigned __attribute__((noinline, section(".highcode"))) sdp_fastin_shift(
    uint32_t port, uint32_t driven, unsigned more, uint32_t *result)
{
    uint32_t value = 0;
#if AICE_USE_PIOC
    const enum SdpPiocStatus status = sdp_pioc_run(PIOC_READ_ENTRY, 0, &value);
    if (status == SDP_PIOC_TIMEOUT)
        return 0;
    value <<= 1; // Match the alignment of the GPIO loop after 31 samples.
    if (status == SDP_PIOC_UNAVAILABLE)
#endif
    for (unsigned bit = 0; bit < 31; ++bit) {
        sdp_rotated_pulse(port, driven, 0, 4, 0);
        sdp_rotated_pulse(port, driven, 0, 8, 0);
        const uint32_t tdo = sdp_rotated_pulse(port, driven, 2, 28, 1);
        value = (value >> 1) | (tdo << 31);
    }
    sdp_rotated_pulse(port, driven, 0, 4, 0);
    sdp_rotated_pulse(port, driven, 0, 8, 0);
    const uint32_t last_bit = sdp_rotated_pulse(port, driven, 2, 72, 1);
    *result = (value >> 1) | (last_bit << 31);
    sdp_rotated_pulse(port, driven, more, 8, 0);
    sdp_rotated_pulse(port, driven, 1, 8, 0);
    sdp_rotated_pulse(port, driven, 2, 76, 0);
    sdp_rotated_pulse(port, driven, 1, 8, 0);
    if (more) {
        for (unsigned i = 0; i < 10; ++i)
            sdp_rotated_pulse(port, driven, 0, 12, 0);
        sdp_rotated_pulse(port, driven, 0, 100, 0);
        sdp_rotated_pulse(port, driven, 1, 12, 0);
        sdp_rotated_pulse(port, driven, 0, 12, 0);
        sdp_rotated_pulse(port, driven, 2, 80, 0);
    } else {
        sdp_rotated_pulse(port, driven, 0, 40, 0);
    }
    return 1;
}

unsigned sdp_read_mem_batch(uint32_t sbar, uint8_t *data, unsigned count)
{
    uint32_t result;
    if (!sdp_edm_transfer(SDP_WRITE_MISC, EDM_MISC_SBAR, sbar, &result))
        return 0;

    note_target_transfer();
    const uint32_t port = SDP_PORT_OUT & ~((SDP_CLOCK_MASK) | (SDP_DATA_MASK));
    const uint32_t driven = sdp_direction() | (SDP_DATA_MASK);
    sdp_enter_bus_data_scan(port, driven);
    // The initial scan returns stale data while the first read is issued.
    if (!sdp_fastin_shift(port, driven, 1, &result))
        return 0;
    for (unsigned i = 0; i < count; ++i, data += 4) {
        uint32_t value;
        if (!sdp_fastin_shift(port, driven, i + 1 < count, &value))
            return 0;
        for (unsigned byte = 0; byte < 4; ++byte)
            data[byte] = (uint8_t)(value >> (24 - 8 * byte));
    }
    sdp_drive_pins(0);
    return 1;
}

unsigned sdp_write_mem_batch(uint32_t sbar, const uint8_t *data, unsigned count)
{
    uint32_t result;
    if (!sdp_edm_transfer(SDP_WRITE_MISC, EDM_MISC_SBAR, sbar, &result))
        return 0;

    note_target_transfer();
    const uint32_t port = SDP_PORT_OUT & ~((SDP_CLOCK_MASK) | (SDP_DATA_MASK));
    const uint32_t driven = sdp_direction() | (SDP_DATA_MASK);
    sdp_enter_bus_data_scan(port, driven);

    // Leave idle clocks for the bus cycle to settle between data scans.
    const unsigned write_wait = (sbar & 2U) ? 1 : 8;
    for (unsigned i = 0; i < count; ++i, data += 4) {
        const uint32_t value = ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
                               ((uint32_t)data[2] << 8) | data[3];
        // Fixed-address transfers use a second data scan after the first word.
        const unsigned repeat = i != 0 && (sbar & 2U);
        if (!sdp_fastout_shift(port, driven, value, 1, write_wait, repeat))
            return 0;
    }
    // Finish the pending write and leave the target's data scan.
    if (!sdp_fastout_shift(port, driven, 0, 0, write_wait, 0) ||
        !sdp_fastout_shift(port, driven, 0, 0, 0, 0))
        return 0;
    sdp_drive_pins(0);
    return 1;
}

unsigned sdp_edm_transfer(enum SdpEdmOperation operation, unsigned address,
                          uint32_t value, uint32_t *result)
{
    enum { misc_write_bit = 21, misc_read_bit = 142 };
    uint8_t pulses[sizeof(edm_ctl_profile)];
    uint32_t results[2];
    unsigned first_bit, second_bit, count;
    const unsigned write = operation == SDP_WRITE_MISC || operation == SDP_WRITE_EDMSR ||
                           operation == SDP_WRITE_DTR;
    unsigned valid;
    if (operation == SDP_READ_DTR || operation == SDP_WRITE_DTR) {
        memcpy(pulses, edm_dtr_profile, sizeof(edm_dtr_profile));
        if (write) {
            pulses[117] |= 1;
            pulses[224] |= 1;
            pulses[331] |= 1;
            for (unsigned i = 0; i < 32; ++i)
                pulses[21 + 3 * i] |= (value >> i) & 1U;
        }
        sdp_shift_edm(pulses, sizeof(edm_dtr_profile), write ? 21 : 23, 130, results);
        sdp_drive_pins(0);
        if (write) {
            const uint32_t written = results[0];
            sdp_exchange_edmsr(pulses, EDM_SW, 0, 0, results);
            valid = written == value && (results[1] & 2U);
        } else {
            // The first word is EDMSW. The second word is the core-to-host DTR.
            valid = 1;
        }
    } else if (operation == SDP_READ_EDMSR || operation == SDP_WRITE_EDMSR) {
        sdp_exchange_edmsr(pulses, address, write, value, results);
        if (write) {
            const uint32_t written = results[0];
            sdp_exchange_edmsr(pulses, address, 0, 0, results);
            // On BP26 EDM_CTL[3:0] accept commands but read back as zero.
            const uint32_t expected = address == EDM_CTL ? value & ~0x0fU : value;
            valid = written == value && results[0] == expected && results[1] == expected;
        } else {
            valid = address == EDM_SW || results[0] == results[1];
        }
    } else {
        if (operation == SDP_READ_MISC) {
            memcpy(pulses, edm_dbger_profile, sizeof(edm_dbger_profile));
            count = sizeof(edm_dbger_profile);
            first_bit = 23;
            second_bit = misc_read_bit;
        } else {
            memcpy(pulses, edm_cmdr_profile, sizeof(edm_cmdr_profile));
            count = sizeof(edm_cmdr_profile);
            first_bit = misc_write_bit;
            second_bit = misc_read_bit;
            if (address == EDM_MISC_DBGER && value == 0x1f)
                pulses[15] |= 1;
            for (unsigned i = 0; i < 32; ++i)
                pulses[misc_write_bit + 3 * i] |= (value >> i) & 1U;
        }
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned bit = (address >> i) & 1U;
            pulses[117 + 3 * i] = (pulses[117 + 3 * i] & ~1U) | bit;
            pulses[236 + 3 * i] = (pulses[236 + 3 * i] & ~1U) | bit;
        }
        sdp_shift_edm(pulses, count, first_bit, second_bit, results);
        sdp_drive_pins(0);

        // MISC writes shift out the data first and read the register after the update.
        if (write && address == EDM_MISC_DBGER)
            valid = results[0] == value && (results[1] & value) == 0;
        else if (write)
            valid = results[0] == value && results[1] == value;
        else
            valid = 1;
    }
    *result = results[1];
    return valid;
}

unsigned __attribute__((noinline)) sdp_program_dim(const volatile uint32_t instructions[4],
                                                        uint8_t *pulses, unsigned capacity)
{
    enum { first_data = 21, data_period = 107, last_data = first_data + 6 * data_period };
    if (capacity < sizeof(edm_dim_profile))
        return 0;
    uint32_t results[2];
    uint32_t words[4];
    for (unsigned i = 0; i < 4; ++i)
        words[i] = instructions[i];
    memcpy(pulses, edm_dim_profile, sizeof(edm_dim_profile));
    // The first instruction is sent once and the next three are sent in pairs.
    for (unsigned group = 0; group < 7; ++group) {
        const uint32_t word = words[(group + 1) / 2];
        uint8_t *data = pulses + first_data + data_period * group;
        for (unsigned i = 0; i < 32; ++i)
            data[3 * i] = (data[3 * i] & ~1U) | ((word >> i) & 1U);
    }
    sdp_shift_edm(pulses, sizeof(edm_dim_profile), first_data, last_data, results);
    sdp_drive_pins(0);
    return results[0] == words[0] && results[1] == words[3];
}

void sdp_execute_dim(void)
{
    uint8_t pulses[sizeof(edm_exec_profile)];
    uint32_t results[2];
    memcpy(pulses, edm_exec_profile, sizeof(pulses));
    sdp_shift_edm(pulses, sizeof(pulses), sizeof(pulses), sizeof(pulses), results);
    sdp_drive_pins(0);
}

/* The first cold stock scan has two ID reads in a single transaction. */
static void sdp_read_direct_ids(unsigned zero_clocks, unsigned extra_wait, unsigned turnaround,
                                uint32_t *first_id, uint32_t *second_id,
                                uint8_t *trace, unsigned trace_mode)
{
    enum { id_bits = 32, total_cycles = 166 + id_bits + 9 + id_bits + 2 };
    static const uint8_t between_ids[] = {1, 0, 3, 2, 1, 0, 2, 3, 1};
    uint8_t phases[total_cycles];
    uint8_t *samples = phases;
    unsigned count = sdp_pack_scan_setup(phases);
    const unsigned first = count;
    count += sdp_pack_id_clocks(phases + count);
    memcpy(phases + count, between_ids, sizeof(between_ids));
    count += sizeof(between_ids);
    const unsigned second = count;
    count += sdp_pack_id_clocks(phases + count);
    phases[count++] = 1;
    phases[count++] = 0;

    sdp_send_tight_preamble(0, 0, zero_clocks, 0, NULL);
    sdp_shift_tight(phases, samples, count, extra_wait, turnaround, trace, trace_mode);
    *first_id = 0;
    *second_id = 0;
    for (unsigned i = 0; i < id_bits; ++i) {
        *first_id |= (uint32_t)samples[first + i] << i;
        *second_id |= (uint32_t)samples[second + i] << i;
    }
}

/* Hold TCKC low while measuring the bias on released TMSC.
 * Return the samples after 1, 10, 100 and 1000 us in bits 0–3. */
static uint32_t sdp_sample_released_data(unsigned level, unsigned bias)
{
    static const uint16_t sample_intervals_us[] = {1, 9, 90, 900};
    sdp_data_write(level & 1U);
    sdp_set_direction(sdp_direction() | SDP_DATA_MASK);
    Delay_Us(10);
    sdp_set_direction(sdp_direction() & ~SDP_DATA_MASK);
    if (bias == 1)
        sdp_pullup(1);
    if (bias == 2)
        sdp_pulldown(SDP_DATA_MASK, 1);

    uint32_t samples = 0;
    for (unsigned i = 0; i < sizeof(sample_intervals_us) / sizeof(sample_intervals_us[0]); ++i) {
        Delay_Us(sample_intervals_us[i]);
        samples |= ((SDP_PORT_IN & SDP_DATA_MASK) != 0) << i;
    }
    sdp_pullup(0);
    sdp_pulldown((SDP_DATA_MASK), 0);
    return samples;
}

/* Exercise TCK before the scan, keeping the idle TMS level low. */
static void __attribute__((section(".highcode"))) sdp_clock_idle(unsigned count, unsigned asymmetrical)
{
    sdp_clock_write(0);
    sdp_data_write(0);
    sdp_set_direction(sdp_direction() | SDP_DATA_MASK);
    for (unsigned i = 0; i < count; ++i) {
        sdp_clock_write(1);
        if (asymmetrical)
            sdp_delay(14);
        sdp_clock_write(0);
    }
}

uint8_t sdp_run_diagnostic(unsigned mode, uint32_t ids[2])
{
    --mode;
    if (mode < 101)
        sdp_drive_pins(1);
    sdp_sample_early = mode & 1U;
    const unsigned fast = mode >= 16;
    sdp_delay_cycles = fast ? 0 : (mode & 4U) ? 10 : 100;
    if (mode >= 24 && mode < 26)
        sdp_pulldown(SDP_DATA_MASK, 1);
    else if (fast && mode < 26 && (mode & 4U))
        sdp_pullup(1);

    sdp_turnaround_cycles = 0;
    uint32_t first, second;
    uint8_t trace = 0;
    if (mode >= 134) {
        const unsigned variant = mode - 134;
        unsigned activation = SDP_FAST_ACTIVATION | SDP_SAMPLE_ACTIVATION |
            SDP_PROFILED_CLOCK | SDP_CLEAN_PREAMBLE_START | SDP_STOCK_PREAMBLE |
            SDP_ROTATE_READ_PHASE;
        if (variant & 1U)
            activation |= SDP_DIRECT_PREAMBLE;
        if (variant & 2U)
            activation |= SDP_ROTATE_READ_EARLY;
        if (variant & 4U)
            activation |= SDP_FAST_CLOCK_DRIVE;
        first = sdp_read_idcode_tight(1, 0, 1, activation, &trace);
        second = sdp_setup_readback;
    } else if (mode >= 128) {
        const unsigned variant = mode - 128;
        unsigned activation = SDP_FAST_ACTIVATION | SDP_SAMPLE_ACTIVATION |
            SDP_PROFILED_CLOCK | SDP_CLEAN_PREAMBLE_START | SDP_STOCK_PREAMBLE |
            SDP_TRACE_READBACK | SDP_PREPARE_NEXT_PHASE;
        if (variant >= 3)
            activation |= SDP_SHORT_SETUP;
        if (variant % 3 == 1)
            activation |= SDP_PHASE_PAD_ONE;
        if (variant % 3 == 2)
            activation |= SDP_PHASE_PAD_TWO;
        first = sdp_read_idcode_tight(1, 0, 1, activation, &trace);
        second = sdp_setup_readback;
    } else if (mode >= 124) {
        unsigned activation = SDP_FAST_ACTIVATION | SDP_SAMPLE_ACTIVATION |
            SDP_PROFILED_CLOCK | SDP_CLEAN_PREAMBLE_START | SDP_STOCK_PREAMBLE | SDP_TRACE_READBACK;
        if (mode & 1U)
            activation |= SDP_DIRECT_PREAMBLE;
        if (mode & 2U)
            activation |= SDP_RELEASE_ON_HIGH | SDP_PREPARE_NEXT_PHASE;
        first = sdp_read_idcode_tight(1, 0, 1, activation, &trace);
        second = sdp_setup_readback;
    } else if (mode >= 121) {
        unsigned activation = SDP_FAST_ACTIVATION | SDP_SAMPLE_ACTIVATION |
            SDP_PROFILED_CLOCK | SDP_CLEAN_PREAMBLE_START | SDP_TRACE_HANDOFF;
        if (mode == 122)
            activation |= SDP_READ_PULLDOWN;
        if (mode == 123)
            activation |= SDP_READ_PULLUP;
        first = sdp_read_idcode_tight(1, 0, 1, activation, &trace);
        second = sdp_setup_readback;
    } else if (mode >= 117) {
        const unsigned variant = mode - 117;
        unsigned activation = SDP_FAST_ACTIVATION | SDP_SAMPLE_ACTIVATION |
            SDP_PROFILED_CLOCK | SDP_CLEAN_PREAMBLE_START | SDP_TRACE_READBACK;
        if (variant == 1 || variant == 3)
            activation |= SDP_READ_PULLDOWN;
        if (variant == 2)
            activation |= SDP_READ_PULLUP;
        if (variant == 3)
            activation |= SDP_READ_LONG_SETTLE;
        first = sdp_read_idcode_tight(1, 0, 1, activation, &trace);
        second = sdp_setup_readback;
    } else if (mode >= 115) {
        unsigned activation = SDP_FAST_ACTIVATION | SDP_SAMPLE_ACTIVATION |
            SDP_PROFILED_CLOCK | SDP_CLEAN_PREAMBLE_START | SDP_SCAN_STANDARD_DR;
        if (mode == 116)
            activation |= SDP_RELEASE_ON_HIGH | SDP_PREPARE_NEXT_PHASE;
        uint8_t first_prefix, second_prefix;
        first = sdp_read_idcode_tight(1, 0, 1, activation, &first_prefix);
        second = sdp_read_idcode_tight(1, 0, 1, activation, &second_prefix);
        trace = first_prefix | (second_prefix << 3);
    } else if (mode >= 111) {
        const unsigned variant = mode - 111;
        const unsigned micro = variant >= 2;
        const unsigned select_edges = micro || (variant & 1U) ? 6 : 4;
        const unsigned tap_reset = variant & 1U;
        sdp_delay_cycles = 24;
        sdp_drive_pins(1);
        first = sdp_read_idcode_ftdi_variant(micro, tap_reset, 1, select_edges, tap_reset);
        second = sdp_read_idcode_ftdi_variant(micro, tap_reset, 1, select_edges, tap_reset);
    } else if (mode >= 101) {
        unsigned activation = SDP_FAST_ACTIVATION | SDP_EXTEND_RESPONSE_WINDOW;
        if (mode >= 102)
            activation |= SDP_SAMPLE_ACTIVATION;
        if (mode >= 103)
            activation |= SDP_PROFILED_CLOCK;
        if (mode >= 105)
            activation |= SDP_PREPARE_NEXT_PHASE;
        if (mode >= 107) {
            activation |= SDP_CLEAN_PREAMBLE_START;
            if (mode < 109)
                activation &= ~SDP_PREPARE_NEXT_PHASE;
        }
        if (mode == 104 || mode == 106 || mode == 108 || mode == 110)
            activation |= SDP_RELEASE_ON_HIGH;
        uint8_t first_prefix, second_prefix;
        first = sdp_read_idcode_tight(1, 0, 1, activation, &first_prefix);
        second = sdp_read_idcode_tight(1, 0, 1, activation, &second_prefix);
        trace = first_prefix | (second_prefix << 3);
    } else if (mode >= 99) {
        // Compare the same single-ID scan with and without the measured response window.
        const unsigned turnaround = mode == 100 ? SDP_EXTEND_RESPONSE_WINDOW : 0;
        first = sdp_read_idcode_tight(1, 0, 1, turnaround, NULL);
        second = sdp_read_idcode_tight(1, 0, 1, turnaround, NULL);
    } else if (mode >= 93) {
        static const uint8_t bias_modes[] = {0, 2, 16};
        const unsigned test = mode - 93;
        const unsigned trace_mode = 8U | bias_modes[test % 3] | (test >= 3 ? 4U : 0U);
        sdp_read_direct_ids(20, 0, 0, &first, &second, &trace, trace_mode);
    } else if (mode >= 85) {
        sdp_read_direct_ids(20, 0, 0, &first, &second, &trace, mode - 85);
    } else if (mode >= 77) {
        const unsigned test = mode - 77;
        const unsigned zero_clocks = (test & 4U) ? 19 : 20;
        const unsigned extra_wait = (test & 2U) ? 0 : 10;
        const unsigned turnaround = (test & 1U) ? SDP_RELEASE_ON_HIGH : 0;
        sdp_read_direct_ids(zero_clocks, extra_wait, turnaround, &first, &second, NULL, 0);
    } else if (mode >= 69) {
        const unsigned test = mode - 69;
        const unsigned extra_wait = (test & 4U) ? 10 : 0;
        first = sdp_read_idcode_tight(1, extra_wait, 1, test & 3U, NULL);
        second = sdp_read_idcode_tight(1, extra_wait, 1, test & 3U, NULL);
    } else if (mode >= 53) {
        const unsigned test = mode - 53;
        const unsigned extra_wait = (test & 3U) * 5;
        first = sdp_read_idcode_tight(!(test & 4U), extra_wait, test & 8U, 0, NULL);
        second = sdp_read_idcode_tight(!(test & 4U), extra_wait, test & 8U, 0, NULL);
    } else if (mode >= 45) {
        const unsigned test = mode - 45;
        const unsigned clocks = test & 1U ? 20000 : 2000;
        sdp_delay_cycles = 0;
        sdp_sample_early = 0;
        sdp_clock_idle(clocks, test & 2U);
        first = test & 4U ? sdp_read_idcode_ftdi(0, 0, 0) : sdp_read_idcode_calibration(1);
        sdp_clock_idle(clocks, test & 2U);
        second = test & 4U ? sdp_read_idcode_ftdi(0, 0, 0) : sdp_read_idcode_calibration(1);
    } else if (mode >= 35) {
        const unsigned test = mode - 35;
        sdp_delay_cycles = (test & 2U) || test >= 4 ? 10 : 100;
        sdp_sample_early = 0;
        const unsigned tap_reset = test >= 4 && test < 8;
        const unsigned tdi = test >= 6;
        first = sdp_read_idcode_ftdi(test & 1U, tap_reset, tdi);
        second = sdp_read_idcode_ftdi(test & 1U, tap_reset, tdi);
    } else if (mode >= 29) {
        /* Modes 30–35 vary the setup prefix and the TMS-to-TDO delay. */
        const unsigned test = mode - 29;
        sdp_delay_cycles = 0;
        sdp_turnaround_cycles = test >= 3 ? 4 : 0;
        sdp_sample_early = 0;
        for (unsigned i = 0; i < test % 3; ++i) {
            sdp_calibration_prefix(1);
            Delay_Us(100);
        }
        first = sdp_read_idcode_calibration(1);
        second = sdp_read_idcode_calibration(1);
    } else if (mode >= 26) {
        sdp_clock_write(0);
        first = sdp_sample_released_data(0, mode - 26);
        second = sdp_sample_released_data(1, mode - 26);
    } else if (mode >= 8) {
        first = sdp_read_idcode_calibration(!(mode & 2U));
        second = sdp_read_idcode_calibration(!(mode & 2U));
    } else {
        sdp_short_activate((mode & 2U) ? 10 : 8, (mode & 2U) ? 7 : 6);
        first = sdp_read_idcode();
        second = sdp_read_idcode();
    }
    sdp_release_pins();

    sdp_drive_pins(0);
    ids[0] = first;
    ids[1] = second;
    const unsigned valid_id = first == second && first != UINT32_MAX && (first & 1U);
    if ((mode >= 85 && mode < 99) || (mode >= 101 && mode < 111) || mode >= 115)
        return 0x80 | trace;
    return (mode >= 26 && mode < 29) || valid_id ? 0 : 1;
}
