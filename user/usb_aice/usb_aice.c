#include <string.h>
#include "fsusb.h"
#include "sdp_dim_profiles.h"
#include "../usb_bootloader/boot_config.h"

#ifndef AICE_ENABLE_DIAGNOSTICS
#define AICE_ENABLE_DIAGNOSTICS 0
#endif

/* USB setup request 0x5a reads the first bulk OUT packet since bus reset.
 * Byte 0 is the length. The remaining bytes are the payload. */
static uint8_t first_packet[65];
static uint8_t capture[65];
static uint8_t first_unhandled[65];

enum ControlReply {
    CTRL_IDLE, CTRL_HARDWARE, CTRL_FPGA, CTRL_FIRMWARE, CTRL_PIN_STATUS,
    CTRL_BATCH_INFO, CTRL_BATCH_BUF5, CTRL_ICE_STATE, CTRL_WRITE_ACK,
    CTRL_RESYNC, CTRL_CLOCK_SCAN, CTRL_SET_PIN_STATUS,
};

enum { AICE_CLOCK_PROFILE = 0x0a, AICE_CLOCK_AUTO = 0x10, AICE_TIMEOUT_MS = 500 };

/* DMA needs each row aligned. Control reads use six bytes and writes use two. */
static uint8_t control_replies[][8] __attribute__((aligned(4))) = {
    {0x50, 0, 0, 2, 0, 2}, // 1: hardware
    {0x50, 0, 0, 0, 0, 0}, // 2: FPGA
    {0x50, 0, 0, 0, 0, 0}, // 3: firmware
    {0x50, 0, 0xc0, 0, 0, 5}, // 4: hardware information
    {0x50, 0, 0, 2, 0, 1}, // 0x22: batch buffer information
    {0x50, 0, 0, 2, 0, 0}, // 0x3b: batch buffer 5 exposes zero words until implemented
    {0x50, 0, 0, 0, 0, 0x30 | AICE_CLOCK_PROFILE}, // 0: ICE state
    {0x51, 0},
};
static volatile uint8_t control_pending;
static volatile uint8_t pending_pin_status;
static const uint8_t sdp_probe_request[] = {0x80, 'S', 'D', 'P'};
static volatile uint8_t sdp_probe_mode;
static unsigned sdp_sample_early;
static unsigned sdp_delay_cycles;
static unsigned sdp_turnaround_cycles;
static uint8_t target_probe_reply[64] __attribute__((aligned(4)));
enum ProbeRequest {
    PROBE_IDLE, PROBE_ANDES_SDP, PROBE_AICE_SCAN, PROBE_READ_EDMSR, PROBE_READ_MISC,
    PROBE_WRITE_MISC, PROBE_WRITE_EDMSR, PROBE_READ_DTR, PROBE_READ_EDMSW_DTR,
    PROBE_EXECUTE_DIM, PROBE_WRITE_DTR, PROBE_WRITE_DTR_EDMSW,
    PROBE_MEMORY_WORDS, PROBE_FAST_READ, PROBE_FAST_WRITE,
};
static volatile enum ProbeRequest target_probe_pending;
static volatile uint8_t target_probe_length;
static volatile uint32_t edm_write_value;
static volatile uint32_t edm_dim_words[4];
static volatile uint8_t edm_address;
enum { FAST_HEADER_SIZE = 8, FAST_MAX_WORDS = 256, USB_BULK_PACKET_SIZE = 64 };
static uint8_t memory_requests[FAST_HEADER_SIZE + FAST_MAX_WORDS * 4];
static uint16_t memory_request_length;
static uint16_t memory_reply_size;
static uint16_t memory_reply_offset;
static volatile uint32_t memory_receive_tick;
static volatile uint8_t memory_receive_open;
static uint16_t fast_write_request_size;
static uint16_t fast_read_words_left;
static uint16_t fast_read_word_count;
static uint32_t bus_address;
static uint8_t bus_address_valid;

enum { EDM_LAST_BPC = 0x07, EDM_CFG = 0x28, EDM_SW = 0x30, EDM_CTL = 0x38,
       EDM_DIMBR = 0x50, EDM_TECR0 = 0x70 };
enum { EDM_MISC_DIMIR = 0, EDM_MISC_SBAR = 1, EDM_MISC_CMDR = 2,
       EDM_MISC_DBGER = 3, EDM_MISC_ACC_CTL = 4 };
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
#define MEMORY_PACK_IDLE_TICKS (4U * (FUNCONF_SYSTEM_CORE_CLOCK / 1000U))

static uint32_t read_be32(const uint8_t *data)
{
    return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
           ((uint32_t)data[2] << 8) | data[3];
}

static void write_be32(uint8_t *data, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        data[i] = (uint8_t)(value >> (24 - 8 * i));
}

/* PA2 is TCKC. PA3 is bidirectional TMSC. */
static inline __attribute__((always_inline)) void sdp_drive_pins(unsigned level)
{
    funDigitalWrite(PA2, level);
    funDigitalWrite(PA3, level);
    funPinMode(PA2, GPIO_ModeOut_PP_5mA);
    funPinMode(PA3, GPIO_ModeOut_PP_5mA);
}

static inline void sdp_release_pins(void)
{
    funPinMode(PA2, GPIO_ModeIN_Floating);
    funPinMode(PA3, GPIO_ModeIN_Floating);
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
    funDigitalWrite(PA2, 0);
    if (drive < 0) {
        R32_PA_DIR &= ~(1U << 3);
        sdp_delay(sdp_turnaround_cycles);
    } else {
        funDigitalWrite(PA3, (unsigned)drive & 1U);
        R32_PA_DIR |= 1U << 3;
    }
    sdp_delay(sdp_delay_cycles);
    unsigned early = funDigitalRead(PA3);
    funDigitalWrite(PA2, 1);
    sdp_delay(sdp_delay_cycles);
    return sdp_sample_early ? early : funDigitalRead(PA3);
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
        funDigitalWrite(PA3, level & 1U);
        sdp_delay(sdp_delay_cycles);
    }
    funDigitalWrite(PA2, 0);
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
    funDigitalWrite(PA2, 0);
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
    funDigitalWrite(PA2, 0);
    funDigitalWrite(PA3, 0);
    R32_PA_DIR |= 1U << 3;
    sdp_delay(sdp_delay_cycles);
    if (signal_with_clock_high) {
        funDigitalWrite(PA2, 1);
        sdp_delay(sdp_delay_cycles);
        funDigitalWrite(PA3, 1);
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
    const uint32_t clock = 1U << 2;
    const uint32_t data = 1U << 3;
    const uint32_t output = port | (value ? data : 0);
    if (sample)
        R32_PA_DIR = released;
    R32_PA_OUT = output;
    if (!sample)
        R32_PA_DIR = driven;
    __asm__ volatile(".rept 6\n\tnop\n\t.endr" ::: "memory");
    R32_PA_OUT = output | clock;
    __asm__ volatile(".rept 5\n\tnop\n\t.endr" ::: "memory");
    if (long_high)
        __asm__ volatile(".rept 13\n\tnop\n\t.endr" ::: "memory");
    return sample ? (R32_PA_PIN & data) != 0 : value;
}

/* The stock capture uses shorter TCK periods during the 230 high bits. */
static void __attribute__((section(".highcode"))) sdp_send_tight_preamble(
    unsigned signal_with_clock_high, unsigned high_clocks, unsigned zero_clocks,
    unsigned activation, uint8_t *samples)
{
    const uint32_t clock = 1U << 2;
    const uint32_t data = 1U << 3;
    const uint32_t port = R32_PA_OUT & ~(clock | data);
    R32_PA_OUT = port;
    R32_PA_DIR |= data;
    sdp_tight_pad();
    if (signal_with_clock_high) {
        R32_PA_OUT = port | clock;
        sdp_tight_pad();
        R32_PA_OUT = port | clock | data;
        sdp_tight_pad();
    }

    if (high_clocks)
        R32_PA_OUT = port | data;
    for (unsigned i = 0; i < high_clocks; ++i) {
        __asm__ volatile(".rept 5\n\tnop\n\t.endr" ::: "memory");
        R32_PA_OUT = port | clock | data;
        __asm__ volatile(".rept 5\n\tnop\n\t.endr" ::: "memory");
        R32_PA_CLR = clock;
    }
    R32_PA_OUT = port;
    for (unsigned i = 0; i < zero_clocks; ++i) {
        sdp_tight_pad();
        R32_PA_OUT = port | clock;
        sdp_tight_pad();
        R32_PA_CLR = clock;
    }

    if (activation & SDP_FAST_ACTIVATION) {
        const unsigned sample = (activation & SDP_SAMPLE_ACTIVATION) != 0;
        const uint32_t driven = R32_PA_DIR;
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
        R32_PA_CLR = clock;
        *samples = early | (middle << 1) | (late << 2);
        return;
    }

    for (unsigned i = 0; i < sizeof(calibration_preamble) - 1; ++i) {
        const uint32_t bit = port | ((uint32_t)(calibration_preamble[i] - '0') << 3);
        R32_PA_OUT = bit;
        sdp_tight_pad();
        R32_PA_OUT = bit | clock;
        sdp_tight_pad();
        R32_PA_CLR = clock;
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
    uint8_t trace = (R32_PA_PIN & data) != 0;
    if (!(trace_mode & 1U))
        R32_PA_CLR = clock;
    R32_PA_DIR = released;
    if (trace_mode & 1U)
        R32_PA_CLR = clock;
    trace |= ((R32_PA_DIR & data) != 0) << 1;
    trace |= ((R32_PA_PIN & data) != 0) << 2;
    if (trace_mode & 2U)
        R32_PA_PD_DRV |= data;
    else if (trace_mode & 16U)
        R32_PA_PU |= data;
    Delay_Us((trace_mode & 4U) ? 10 : 1);
    trace |= ((R32_PA_PIN & data) != 0) << 3;
    R32_PA_OUT = output | clock;
    sdp_tight_pad();
    trace |= ((R32_PA_PIN & data) != 0) << 4;
    if (trace_mode & 2U)
        R32_PA_PD_DRV &= ~data;
    else if (trace_mode & 16U)
        R32_PA_PU &= ~data;
    return trace;
}

/* Emit the three phases without returning to flash between clocks. */
static void sdp_shift_tight(
    const uint8_t *phases, uint8_t *samples, unsigned count, unsigned extra_wait,
    unsigned turnaround, uint8_t *trace, unsigned trace_mode)
{
    const uint32_t clock = 1U << 2;
    const uint32_t data = 1U << 3;
    const uint32_t port = R32_PA_OUT & ~(clock | data);
    const uint32_t released = R32_PA_DIR & ~data;
    const uint32_t driven = released | data;

    for (unsigned i = 0; i < count; ++i) {
        const uint32_t first = port | ((uint32_t)(phases[i] & 1U) << 3);
        const uint32_t second = port | ((uint32_t)(phases[i] & 2U) << 2);

        R32_PA_OUT = first;
        R32_PA_DIR = driven;
        sdp_tight_pad();
        R32_PA_OUT = first | clock;
        const unsigned response_window =
            (turnaround & SDP_EXTEND_RESPONSE_WINDOW) && i >= 122 && i <= 128;
        uint32_t edge = response_window ? SysTick->CNTL : 0;
        sdp_tight_pad();

        R32_PA_OUT = second;
        sdp_tight_pad();
        if (response_window && i >= 125)
            sdp_wait_from_edge(edge, i == 126 ? 75 : 50);
        R32_PA_OUT = second | clock;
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
            R32_PA_DIR = released;
            sdp_tight_pad();
            R32_PA_CLR = clock;
        } else {
            R32_PA_CLR = clock;
            R32_PA_DIR = released;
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
            samples[i] = (R32_PA_PIN & data) != 0;
        R32_PA_OUT = second | clock;
        sdp_tight_pad();
        if (!(turnaround & SDP_SAMPLE_BEFORE_RISE))
            samples[i] = (R32_PA_PIN & data) != 0;
    }
    R32_PA_CLR = clock;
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
    const uint32_t level = port | ((bit & 1U) << 3);
    R32_PA_OUT = level;
    __asm__ volatile(".rept %c0\n\tnop\n\t.endr" :: "i"(low) : "memory");
    R32_PA_OUT = level | (1U << 2);
    __asm__ volatile(".rept 5\n\tnop\n\t.endr" ::: "memory");
    sdp_hold_clock_high(high);
    R32_PA_OUT = level;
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
    const uint32_t port = R32_PA_OUT & ~((1U << 2) | (1U << 3));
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
        : [output] "r"(&R32_PA_OUT), [low_data] "r"(port),
          [high_data] "r"(port | (1U << 3)), [low_data_clock] "r"(port | (1U << 2)),
          [high_data_clock] "r"(port | (1U << 2) | (1U << 3))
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
        : [output] "r"(&R32_PA_OUT), [low_data] "r"(port),
          [high_data] "r"(port | (1U << 3)), [low_data_clock] "r"(port | (1U << 2)),
          [high_data_clock] "r"(port | (1U << 2) | (1U << 3))
        : "t0", "t1", "t2", "memory");
    sdp_empty_finish_cycle(port, 0, 29, 10, 10);
    sdp_empty_finish_cycle(port, 0, 29, 10, 10);
    sdp_empty_finish_cycle(port, 3, 33, 10, 10);
    sdp_empty_finish_cycle(port, 6, 79, 10, 33);
    R32_PA_OUT = port;
}

#undef AICE_EMPTY_PULSE_ASM

static unsigned __attribute__((noinline)) sdp_trace_handoff(unsigned turnaround)
{
    const uint32_t clock = 1U << 2;
    const uint32_t data = 1U << 3;
    uint32_t trace = (R32_PA_DIR & data) != 0;
    trace |= ((R32_PA_PIN & data) != 0) << 1;
    if (turnaround & SDP_READ_PULLDOWN)
        R32_PA_PD_DRV |= data;
    if (turnaround & SDP_READ_PULLUP)
        R32_PA_PU |= data;
    trace |= ((R32_PA_PD_DRV & data) != 0) << 2;
    trace |= ((R32_PA_PU & data) != 0) << 3;

    const uint32_t low_start = SysTick->CNTL;
    sdp_wait_from_edge(low_start, 100);
    trace |= ((R32_PA_PIN & data) != 0) << 4;
    sdp_wait_from_edge(low_start, 800);
    trace |= ((R32_PA_PIN & data) != 0) << 5;
    R32_PA_SET = clock;
    const uint32_t high_start = SysTick->CNTL;
    trace |= ((R32_PA_PIN & data) != 0) << 6;
    sdp_wait_from_edge(high_start, 100);
    trace |= ((R32_PA_PIN & data) != 0) << 7;
    sdp_wait_from_edge(high_start, 800);
    const unsigned sample = (R32_PA_PIN & data) != 0;
    trace |= sample << 8;
    trace |= ((R32_PA_DIR & data) != 0) << 9;
    R32_PA_CLR = clock;
    R32_PA_PD_DRV &= ~data;
    R32_PA_PU &= ~data;
    sdp_setup_readback = trace;
    return sample;
}

static inline __attribute__((always_inline)) void sdp_shift_profiled(
    const uint8_t *phases, const uint32_t *profiles, uint8_t *samples,
    unsigned count, unsigned turnaround)
{
    const uint32_t clock = 1U << 2;
    const uint32_t data = 1U << 3;
    const uint32_t port = R32_PA_OUT & ~(clock | data);
    const uint32_t driven = R32_PA_DIR | data;
    const uint32_t released = driven & ~data;
    const unsigned release_high = turnaround & SDP_RELEASE_ON_HIGH;
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t first = port | ((uint32_t)(phases[i] & 1U) << 3);
        const uint32_t second = port | ((uint32_t)(phases[i] & 2U) << 2);
        const uint32_t high = profiles[i];
        const unsigned second_high = (high >> 8) & 255U;
        R32_PA_OUT = first;
        R32_PA_DIR = driven;
        __asm__ volatile(".rept 5\n\tnop\n\t.endr" ::: "memory");
        R32_PA_OUT = first | clock;
        sdp_hold_clock_high((high & 255U) + 4U);

        R32_PA_OUT = second;
        __asm__ volatile(".rept 8\n\tnop\n\t.endr" ::: "memory");
        R32_PA_OUT = second | clock;
        sdp_hold_clock_high(second_high + 4U);

        if (release_high)
            R32_PA_DIR = released;
        R32_PA_CLR = clock;
        if (!release_high)
            R32_PA_DIR = released;
        if ((turnaround & SDP_TRACE_HANDOFF) && i == 125) {
            samples[i] = sdp_trace_handoff(turnaround);
            continue;
        }
        const unsigned test_bias = (turnaround & (SDP_READ_PULLDOWN | SDP_READ_PULLUP)) &&
            !(turnaround & SDP_TRACE_HANDOFF) &&
            ((i >= 125 && i < 157) || (i >= 166 && i < 198));
        if (test_bias) {
            if (turnaround & SDP_READ_PULLDOWN)
                R32_PA_PD_DRV |= data;
            else
                R32_PA_PU |= data;
            if (turnaround & SDP_READ_LONG_SETTLE)
                sdp_wait_from_edge(SysTick->CNTL, 100);
        }
        if (second_high >= 29)
            __asm__ volatile(".rept 11\n\tnop\n\t.endr" ::: "memory");
        __asm__ volatile(".rept 9\n\tnop\n\t.endr" ::: "memory");
        R32_PA_OUT = second | clock;
        sdp_hold_clock_high(high >> 16);
        const uint32_t observed = R32_PA_PIN;
        R32_PA_CLR = clock;
        if (test_bias) {
            if (turnaround & SDP_READ_PULLDOWN)
                R32_PA_PD_DRV &= ~data;
            else
                R32_PA_PU &= ~data;
        }
        samples[i] = (observed & data) != 0;
    }
}

static inline __attribute__((always_inline)) void sdp_shift_prepared(
    const uint8_t *phases, const uint32_t *profiles, uint8_t *samples,
    unsigned count, unsigned release_high, uint32_t port, uint32_t driven)
{
    const uint32_t clock = 1U << 2;
    const uint32_t data = 1U << 3;
    const uint32_t released = driven & ~data;
    uint32_t first = port | ((uint32_t)(phases[0] & 1U) << 3);
    R32_PA_OUT = first;
    __asm__ volatile(".rept 4\n\tnop\n\t.endr" ::: "memory");
    R32_PA_OUT = first | clock;

    for (unsigned i = 0; i < count; ++i) {
        const uint32_t high = profiles[i];
        const unsigned first_high = high & 255U;
        if (first_high > 18U)
            sdp_hold_clock_high(first_high - 7U);

        const uint32_t second = port | ((uint32_t)(phases[i] & 2U) << 2);
        R32_PA_OUT = second;
        __asm__ volatile(".rept 8\n\tnop\n\t.endr" ::: "memory");
        R32_PA_OUT = second | clock;
        if (release_high)
            R32_PA_DIR = released;
        const unsigned second_high = (high >> 8) & 255U;
        sdp_hold_clock_high(second_high);
        R32_PA_CLR = clock;
        if (!release_high)
            R32_PA_DIR = released;

        // Prepare both levels for the following cycle while waiting for TDO.
        const unsigned more = i + 1 < count;
        first = more ? port | ((uint32_t)(phases[i + 1] & 1U) << 3) : port;
        uint32_t next_rise = first | (more ? clock : 0);
        __asm__ volatile("" : "+r"(first), "+r"(next_rise) :: "memory");
        if (second_high >= 29U)
            __asm__ volatile(".rept 8\n\tnop\n\t.endr" ::: "memory");
        R32_PA_OUT = second | clock;
        sdp_hold_clock_high((high >> 16) + 5U);
        const uint32_t observed = R32_PA_PIN;
        R32_PA_OUT = first;
        R32_PA_DIR = driven;
        samples[i] = (observed & data) != 0;
        __asm__ volatile(".rept 4\n\tnop\n\t.endr" ::: "memory");
        R32_PA_OUT = next_rise;
    }
}

static inline __attribute__((always_inline)) unsigned sdp_rotated_pulse(
    uint32_t port, uint32_t driven, unsigned value, unsigned high)
{
    const uint32_t clock = 1U << 2;
    const uint32_t data = 1U << 3;
    const uint32_t level = port | ((value & 1U) << 3);
    if (value < 2)
        R32_PA_OUT = level;
    R32_PA_DIR = value < 2 ? driven : (driven & ~data);
    __asm__ volatile(".rept 4\n\tnop\n\t.endr" ::: "memory");
    R32_PA_SET = clock;
    sdp_hold_clock_high(high);
    const uint32_t sample = R32_PA_PIN;
    R32_PA_CLR = clock;
    return (sample & data) != 0;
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
    const uint32_t port = R32_PA_OUT & ~((1U << 2) | (1U << 3));
    const uint32_t driven = R32_PA_DIR | (1U << 3);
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
        const unsigned a = sdp_rotated_pulse(port, driven, first, high & 255U);
        const unsigned b = sdp_rotated_pulse(port, driven, second, (high >> 8) & 255U);
        const unsigned c = sdp_rotated_pulse(port, driven, third, high >> 16);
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
static const uint8_t sdp_read_mem_word_profile[] __attribute__((section(".rodata.aice_edm"))) = {
    0x09, 0x09, 0x08, 0x4c, 0x04, 0x08, 0x20, 0x08, 0x04, 0x1c, 0x09, 0x08, 0x1d, 0x04, 0x09, 0x54,
    0x09, 0x44, 0x0d, 0x0c, 0x50, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x08,
    0x1a, 0x08, 0x04, 0x1a, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a,
    0x08, 0x04, 0x1a, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08,
    0x04, 0x1a, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04,
    0x1a, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a,
    0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1e, 0x04,
    0x08, 0x1e, 0x08, 0x08, 0x4a, 0x04, 0x08, 0x22, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x08, 0x08,
    0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x22,
    0x08, 0x08, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x22, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08,
    0x04, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x04, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08,
    0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x04, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x22,
    0x08, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08,
    0x04, 0x1e, 0x09, 0x05, 0x4e, 0x09, 0x28, 0x0c, 0x0c, 0x08, 0x0c, 0x0c, 0x0c, 0x0c, 0x08, 0x0c,
    0x0c, 0xc4, 0x0d, 0x0c, 0x50, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08,
    0x1a, 0x08, 0x04, 0x1a, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a,
    0x08, 0x04, 0x1a, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08,
    0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04,
    0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e,
    0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04,
    0x08, 0x1e, 0x08, 0x08, 0x4a, 0x08, 0x08, 0x22, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08,
    0x22, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22,
    0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x04, 0x22, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08,
    0x04, 0x22, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x04,
    0x22, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x22,
    0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x22, 0x08,
    0x08, 0x1e, 0x04, 0x09, 0x4d, 0x0d, 0x2c, 0x0c, 0x0c, 0x08, 0x0c, 0x0c, 0x0c, 0x0c, 0x08, 0x08,
    0x0c, 0x90,
};

// Stock SDP word write. The three address fields use the same word address.
// Only the first field has the write bit set.
static const uint8_t sdp_write_mem_word_profile[] __attribute__((section(".rodata.aice_edm"))) = {
    0x09, 0x09, 0x08, 0x48, 0x04, 0x08, 0x20, 0x08, 0x04, 0x1c, 0x09, 0x08, 0x1d, 0x04, 0x09, 0x54,
    0x09, 0x44, 0x0d, 0x0c, 0x50, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04,
    0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a,
    0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x08,
    0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x04,
    0x1a, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a,
    0x08, 0x08, 0x1a, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1e, 0x04,
    0x08, 0x1e, 0x08, 0x08, 0x4a, 0x08, 0x08, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x04,
    0x22, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x22, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x04, 0x22,
    0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x04, 0x1e, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08,
    0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x04,
    0x1e, 0x04, 0x08, 0x1e, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x04, 0x1e,
    0x04, 0x08, 0x1e, 0x08, 0x04, 0x22, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x04, 0x22, 0x09,
    0x04, 0x1e, 0x09, 0x05, 0x4e, 0x09, 0xe0, 0x09, 0x08, 0x4c, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a,
    0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04,
    0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04,
    0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e,
    0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04,
    0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08,
    0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x4a, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x22,
    0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08,
    0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x04,
    0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x04, 0x22,
    0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x04, 0x22, 0x08,
    0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x04,
    0x1e, 0x04, 0x08, 0x1e, 0x05, 0x08, 0x22, 0x08, 0x05, 0x52, 0x09, 0x94, 0x0d, 0x0c, 0x50, 0x04,
    0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08,
    0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1e,
    0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1e, 0x08,
    0x08, 0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08,
    0x1a, 0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x1a,
    0x08, 0x04, 0x1a, 0x04, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x08, 0x1a, 0x08, 0x08, 0x4a, 0x04,
    0x08, 0x22, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08,
    0x22, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22,
    0x08, 0x04, 0x1e, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x08,
    0x08, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08,
    0x22, 0x08, 0x04, 0x1e, 0x04, 0x08, 0x1e, 0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22,
    0x08, 0x04, 0x22, 0x08, 0x08, 0x1e, 0x04, 0x08, 0x22, 0x09, 0x04, 0x22, 0x08, 0x05, 0x4e, 0x09,
    0x78, 0x48, 0x18,
};

static void __attribute__((noinline, section(".highcode"))) sdp_shift_edm(
    const uint8_t *pulses, unsigned count, unsigned first_bit, unsigned second_bit,
    uint32_t results[2])
{
    const uint32_t port = R32_PA_OUT & ~((1U << 2) | (1U << 3));
    const uint32_t driven = R32_PA_DIR | (1U << 3);
    uint32_t first = 0;
    uint32_t second = 0;
    R32_PA_OUT = port;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t pulse = pulses[i];
        const uint32_t bit = sdp_rotated_pulse(port, driven, pulse & 3U, pulse & ~3U);
        if (i - first_bit < 96 && (i - first_bit) % 3 == 0)
            first = (first >> 1) | (bit << 31);
        if (i - second_bit < 96 && (i - second_bit) % 3 == 0)
            second = (second >> 1) | (bit << 31);
    }
    results[0] = first;
    results[1] = second;
}

static uint8_t __attribute__((noinline, section(".highcode"))) sdp_send_stock_preamble(
    uint32_t port, uint32_t driven, unsigned direct)
{
    const uint32_t clock = 1U << 2;
    const uint32_t data = 1U << 3;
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
        "ori t1, \\level, 4\n"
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
        : [out] "r"(&R32_PA_OUT), [dir] "r"(&R32_PA_DIR), [pin] "r"(&R32_PA_PIN),
          [zero_low] "r"(port), [zero_high] "r"(port | clock),
          [one_low] "r"(port | data), [one_high] "r"(port | clock | data),
          [driven] "r"(driven), [released] "r"(released), [direct] "r"(direct)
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
            R32_PA_PD_DRV |= 1U << 2;
        const uint32_t port = R32_PA_OUT & ~((1U << 2) | (1U << 3));
        const uint32_t driven = R32_PA_DIR;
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

// Stock AICE idles with TMSC low and repeats six unequal TCK pulses.
static void __attribute__((section(".highcode"))) sdp_idle_clock_burst(void)
{
    __asm__ volatile(
        ".macro idle_pulse high\n"
        "sw %[clock], 0(%[set])\n"
        ".rept \\high\n"
        "nop\n"
        ".endr\n"
        "sw %[clock], 0(%[clear])\n"
        ".rept 6\n"
        "nop\n"
        ".endr\n"
        ".endm\n"
        "sw %[clock], 0(%[clear])\n"
        ".rept 6\n"
        "nop\n"
        ".endr\n"
        "idle_pulse 4\n"
        "idle_pulse 18\n"
        "idle_pulse 18\n"
        "idle_pulse 26\n"
        "idle_pulse 87\n"
        // Keep TCK high while main checks for USB work and polls the timer.
        "sw %[clock], 0(%[set])\n"
        ".rept 202\n"
        "nop\n"
        ".endr\n"
        ".purgem idle_pulse\n"
        :
        : [clock] "r"(1U << 2), [set] "r"(&R32_PA_SET), [clear] "r"(&R32_PA_CLR)
        : "memory");
}

static inline __attribute__((always_inline)) void sdp_fixed_clock(unsigned high, unsigned low)
{
    R32_PA_SET = 1U << 2;
    __asm__ volatile(".rept %c0\n\tnop\n\t.endr" :: "i"(high) : "memory");
    R32_PA_CLR = 1U << 2;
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
            funDigitalWrite(PA2, 1);
            sdp_hold_clock_high(70);
            funDigitalWrite(PA2, 0);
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
        "sw %[clock], 0(%[set])\n"
        ".rept 9\n"
        "nop\n"
        ".endr\n"
        "sw %[clock], 0(%[clear])\n"
        ".rept 5\n"
        "nop\n"
        ".endr\n"
        ".endr\n"
        "addi t0, t0, -1\n"
        "bnez t0, 1b\n"
        :
        : [clock] "r"(1U << 2), [set] "r"(&R32_PA_SET), [clear] "r"(&R32_PA_CLR)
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
            funDigitalWrite(PA2, 1);
            sdp_wait_from_edge(tail_start, 1508);
            funDigitalWrite(PA2, 0);
            __asm__ volatile(".rept 5\n\tnop\n\t.endr" ::: "memory");
            funDigitalWrite(PA2, 1);
            sdp_wait_from_edge(tail_start, edges[i]);
        } else if (i == 3) {
            funDigitalWrite(PA2, 0);
            sdp_empty_tail_fast_clocks();
            sdp_wait_from_edge(tail_start, edges[i]);
        } else if (i == 5) {
            sdp_fixed_clock(8, 6);
            sdp_fixed_clock(8, 6);
            sdp_wait_from_edge(tail_start, edges[i]);
        } else {
            sdp_empty_clocks_until(tail_start, edges[i], 2);
        }
        funDigitalWrite(PA3, (i & 1U) == 0);
    }
    funDigitalWrite(PA2, 1);
    sdp_wait_from_edge(SysTick->CNTL, 26100);
}

static uint32_t scan_bp26(void)
{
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
    if (!connected)
        bus_address_valid = 0;
    if (!connected || !was_connected) {
        transfer_led_state = TRANSFER_LED_IDLE;
        funDigitalWrite(BOOT_LED_PIN, !connected);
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
        funDigitalWrite(BOOT_LED_PIN, 1);
    }
}

static void update_transfer_led(uint32_t now)
{
    if (transfer_led_state == TRANSFER_LED_IDLE)
        return;

    if (now - last_transfer_tick >= TRANSFER_LED_IDLE_TIMEOUT) {
        transfer_led_state = TRANSFER_LED_IDLE;
        funDigitalWrite(BOOT_LED_PIN, 0);
    } else if (now - transfer_led_tick >= TRANSFER_LED_HALF_PERIOD) {
        transfer_led_tick = now;
        transfer_led_state = transfer_led_state == TRANSFER_LED_ON ? TRANSFER_LED_OFF : TRANSFER_LED_ON;
        funDigitalWrite(BOOT_LED_PIN, transfer_led_state == TRANSFER_LED_ON);
    }
}

static uint8_t probe_read_mem_word(uint32_t word_address, uint8_t *reply)
{
    if (target_poll_interval != SDP_CONNECTED_POLL_TICKS && scan_bp26() == 0)
        return 0;
    note_target_transfer();

    enum { first_address_bit = 117, second_address_bit = 325, read_data_bit = 231 };
    uint8_t pulses[sizeof(sdp_read_mem_word_profile)];
    uint32_t results[2];
    memcpy(pulses, sdp_read_mem_word_profile, sizeof(pulses));
    for (unsigned i = 0; i < 30; ++i) {
        const unsigned bit = (word_address >> i) & 1U;
        pulses[first_address_bit + 3 * i] |= bit;
        pulses[second_address_bit + 3 * i] |= bit;
    }
    sdp_shift_edm(pulses, sizeof(pulses), read_data_bit, sizeof(pulses), results);
    sdp_drive_pins(0);
    last_target_poll = SysTick->CNTL;
    write_be32(reply, 0x26000000U);
    write_be32(reply + 4, results[0]);
    return 8;
}

static uint8_t probe_write_mem_word(uint32_t word_address, uint32_t value, uint8_t *reply)
{
    if (target_poll_interval != SDP_CONNECTED_POLL_TICKS && scan_bp26() == 0)
        return 0;
    note_target_transfer();

    enum { data_bit = 21, first_address_bit = 117, second_address_bit = 314,
           third_address_bit = 511, address_echo_bit = 510 };
    uint8_t pulses[sizeof(sdp_write_mem_word_profile)];
    uint32_t results[2];
    memcpy(pulses, sdp_write_mem_word_profile, sizeof(pulses));
    for (unsigned i = 0; i < 32; ++i)
        pulses[data_bit + 3 * i] |= (value >> i) & 1U;
    for (unsigned i = 0; i < 30; ++i) {
        const unsigned bit = (word_address >> i) & 1U;
        pulses[first_address_bit + 3 * i] |= bit;
        pulses[second_address_bit + 3 * i] |= bit;
        pulses[third_address_bit + 3 * i] |= bit;
    }
    sdp_shift_edm(pulses, sizeof(pulses), sizeof(pulses), address_echo_bit, results);
    sdp_drive_pins(0);
    last_target_poll = SysTick->CNTL;
    // The first echo bit can still carry the previous TDO phase.
    const uint32_t expected = 0x40000000U | word_address;
    write_be32(reply, ((results[1] ^ expected) & ~1U) ? 0xff000000U : 0x2e000000U);
    return 4;
}

static unsigned memory_word_request_size(const uint8_t *data, unsigned remaining)
{
    if (remaining < 8 || (data[1] | data[2]) != 0)
        return 0;
    if (data[0] == 0x28 && data[3] == EDM_MISC_SBAR)
        return 8;
    if (data[3] != 0 || data[4] >= 0x40)
        return 0;
    if (data[0] == 0x26)
        return 8;
    return data[0] == 0x2e && remaining >= 12 ? 12 : 0;
}

static unsigned valid_memory_requests(const uint8_t *data, unsigned length)
{
    for (unsigned offset = 0; offset < length;) {
        const unsigned size = memory_word_request_size(data + offset, length - offset);
        if (!size)
            return 0;
        offset += size;
    }
    return 1;
}

static uint8_t probe_edm(enum ProbeRequest request, unsigned address, uint32_t value, uint8_t *reply);

static unsigned execute_memory_words(void)
{
    unsigned reply_length = 0;
    for (unsigned offset = 0; offset < memory_request_length;) {
        const uint8_t *request = memory_requests + offset;
        uint8_t reply[8];
        const uint32_t address = read_be32(request + 4);
        uint8_t count;
        if (request[0] == 0x26) {
            count = probe_read_mem_word(address, reply);
            offset += 8;
        } else if (request[0] == 0x28) {
            count = probe_edm(PROBE_WRITE_MISC, EDM_MISC_SBAR, address, reply);
            offset += 8;
        } else {
            count = probe_write_mem_word(address, read_be32(request + 8), reply);
            offset += 12;
        }
        if (!count)
            break;
        // Each reply is no larger than the request just executed.
        memcpy(memory_requests + reply_length, reply, count);
        reply_length += count;
        if (reply[0] == 0xff)
            break;
    }
    return reply_length;
}

static uint8_t probe_memory_words(void)
{
    if (!memory_reply_size)
        memory_reply_size = (uint16_t)execute_memory_words();

    unsigned length = memory_reply_size - memory_reply_offset;
    if (length > sizeof(target_probe_reply))
        length = sizeof(target_probe_reply);
    memcpy(target_probe_reply, memory_requests + memory_reply_offset, length);
    memory_reply_offset += length;
    return (uint8_t)length;
}

static unsigned fast_memory_address_valid(unsigned count, unsigned write)
{
    // SBAR bit 0 selects write, bit 1 holds the address for FIFO transfers.
    return bus_address_valid && (bus_address & 1U) == write &&
           ((bus_address & 2U) || (bus_address & ~3U) <= UINT32_MAX - (count - 1U) * 4U);
}

static void advance_bus_address(void)
{
    if (!(bus_address & 2U))
        bus_address += 4;
}

static uint8_t probe_fast_memory_read(void)
{
    unsigned length = 0;
    if (fast_read_words_left == fast_read_word_count) {
        if (!fast_memory_address_valid(fast_read_word_count, 0)) {
            fast_read_words_left = 0;
            write_be32(target_probe_reply, 0xff000000U);
            return 4;
        }
        write_be32(target_probe_reply, 0x27000000U | ((fast_read_word_count - 1U) << 8));
        length = 4;
    }

    uint8_t word_reply[8];
    while (fast_read_words_left && length < sizeof(target_probe_reply)) {
        if (!probe_read_mem_word(bus_address >> 2, word_reply)) {
            fast_read_words_left = 0;
            write_be32(target_probe_reply, 0xff000000U);
            return 4;
        }
        memcpy(target_probe_reply + length, word_reply + 4, 4);
        length += 4;
        --fast_read_words_left;
        advance_bus_address();
    }
    return (uint8_t)length;
}

static uint8_t probe_fast_memory_write(void)
{
    const unsigned word_count = (memory_request_length - FAST_HEADER_SIZE) / 4;
    uint8_t reply[4];
    unsigned command = 0xff;
    if (fast_memory_address_valid(word_count, 1)) {
        for (unsigned offset = FAST_HEADER_SIZE; offset < memory_request_length; offset += 4) {
            if (!probe_write_mem_word(bus_address >> 2, read_be32(memory_requests + offset), reply) ||
                reply[0] != 0x2e)
                goto finished;
            advance_bus_address();
        }
        command = 0x2f;
    }
finished:
    write_be32(target_probe_reply, command << 24);
    return 4;
}

static uint8_t probe_edm(enum ProbeRequest request, unsigned address, uint32_t value, uint8_t *reply)
{
    if (target_poll_interval != SDP_CONNECTED_POLL_TICKS && scan_bp26() == 0)
        return 0;

    // Fast USB commands use the latched SBAR address with individual SDP word transfers.
    if (address == EDM_MISC_SBAR) {
        if (request == PROBE_WRITE_MISC) {
            bus_address = value;
            bus_address_valid = 1;
            write_be32(reply, 0x28000000U);
            return 4;
        }
        if (request == PROBE_READ_MISC) {
            write_be32(reply, 0x20000000U);
            write_be32(reply + 4, bus_address);
            return 8;
        }
    }

    enum { misc_write_bit = 21, misc_read_bit = 142 };
    uint8_t pulses[sizeof(edm_ctl_profile)];
    uint32_t results[2];
    unsigned first_bit, second_bit, count;
    uint8_t command;
    const unsigned write = request == PROBE_WRITE_MISC || request == PROBE_WRITE_EDMSR ||
                           request == PROBE_WRITE_DTR ||
                           request == PROBE_WRITE_DTR_EDMSW;
    unsigned valid;
    if (request == PROBE_READ_DTR || request == PROBE_WRITE_DTR || request == PROBE_WRITE_DTR_EDMSW) {
        command = write ? 0x2a : 0x22;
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
    } else if (request == PROBE_READ_EDMSR || request == PROBE_WRITE_EDMSR) {
        command = write ? 0x29 : 0x21;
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
        if (request == PROBE_READ_MISC) {
            memcpy(pulses, edm_dbger_profile, sizeof(edm_dbger_profile));
            count = sizeof(edm_dbger_profile);
            first_bit = 23;
            second_bit = misc_read_bit;
            command = 0x20;
        } else {
            memcpy(pulses, edm_cmdr_profile, sizeof(edm_cmdr_profile));
            count = sizeof(edm_cmdr_profile);
            first_bit = misc_write_bit;
            second_bit = misc_read_bit;
            command = 0x28;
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
    last_target_poll = SysTick->CNTL;
    reply[0] = valid ? command : 0xff;
    memset(reply + 1, 0, 3);
    if (request == PROBE_WRITE_DTR_EDMSW) {
        write_be32(reply + 4, 0x21000000U);
        write_be32(reply + 8, results[1]);
        return 12;
    }
    if (!write)
        write_be32(reply + 4, results[1]);
    return write ? 4 : 8;
}

static unsigned __attribute__((noinline)) sdp_program_dim(void)
{
    enum { first_data = 21, data_period = 107, last_data = first_data + 6 * data_period };
    uint8_t pulses[sizeof(edm_dim_profile)];
    uint32_t results[2];
    uint32_t words[4];
    for (unsigned i = 0; i < 4; ++i)
        words[i] = edm_dim_words[i];
    memcpy(pulses, edm_dim_profile, sizeof(pulses));
    // The first instruction is sent once and the next three are sent in pairs.
    for (unsigned group = 0; group < 7; ++group) {
        const uint32_t word = words[(group + 1) / 2];
        uint8_t *data = pulses + first_data + data_period * group;
        for (unsigned i = 0; i < 32; ++i)
            data[3 * i] = (data[3 * i] & ~1U) | ((word >> i) & 1U);
    }
    sdp_shift_edm(pulses, sizeof(pulses), first_data, last_data, results);
    sdp_drive_pins(0);
    return results[0] == words[0] && results[1] == words[3];
}

static uint8_t probe_execute_dim(void)
{
    uint8_t *reply = target_probe_reply;
    memset(reply, 0, 20);
    reply[0] = 0xff;
    reply[2] = 3;
    if ((target_poll_interval != SDP_CONNECTED_POLL_TICKS && scan_bp26() == 0) ||
        !sdp_program_dim())
        return 20;
    reply[0] = 0x2b;
    if (probe_edm(PROBE_WRITE_MISC, EDM_MISC_DBGER, 2, reply + 4) != 4 || reply[4] != 0x28)
        return 20;
    uint8_t pulses[sizeof(edm_exec_profile)];
    uint32_t results[2];
    memcpy(pulses, edm_exec_profile, sizeof(pulses));
    sdp_shift_edm(pulses, sizeof(pulses), sizeof(pulses), sizeof(pulses), results);
    sdp_drive_pins(0);
    reply[8] = 0xff;
    if (probe_edm(PROBE_READ_MISC, EDM_MISC_DBGER, 0, reply + 12) == 8 && (reply[19] & 2U))
        reply[8] = 0x3e;
    return 20;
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
    funDigitalWrite(PA3, level & 1U);
    R32_PA_DIR |= 1U << 3;
    Delay_Us(10);
    R32_PA_DIR &= ~(1U << 3);
    if (bias == 1)
        R32_PA_PU |= 1U << 3;
    if (bias == 2)
        R32_PA_PD_DRV |= 1U << 3;

    uint32_t samples = 0;
    for (unsigned i = 0; i < sizeof(sample_intervals_us) / sizeof(sample_intervals_us[0]); ++i) {
        Delay_Us(sample_intervals_us[i]);
        samples |= funDigitalRead(PA3) << i;
    }
    R32_PA_PU &= ~(1U << 3);
    R32_PA_PD_DRV &= ~(1U << 3);
    return samples;
}

/* Exercise TCK before the scan, keeping the idle TMS level low. */
static void __attribute__((section(".highcode"))) sdp_clock_idle(unsigned count, unsigned asymmetrical)
{
    funDigitalWrite(PA2, 0);
    funDigitalWrite(PA3, 0);
    R32_PA_DIR |= 1U << 3;
    for (unsigned i = 0; i < count; ++i) {
        funDigitalWrite(PA2, 1);
        if (asymmetrical)
            sdp_delay(14);
        funDigitalWrite(PA2, 0);
    }
}

static void probe_andes_sdp(void)
{
    unsigned mode = sdp_probe_mode - 1;
    if (mode < 101)
        sdp_drive_pins(1);
    sdp_sample_early = mode & 1U;
    const unsigned fast = mode >= 16;
    sdp_delay_cycles = fast ? 0 : (mode & 4U) ? 10 : 100;
    if (mode >= 24 && mode < 26)
        R32_PA_PD_DRV |= 1U << 3;
    else if (fast && mode < 26 && (mode & 4U))
        R32_PA_PU |= 1U << 3;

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
        funDigitalWrite(PA2, 0);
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

    target_probe_reply[0] = 0x80;
    const unsigned valid_id = first == second && first != UINT32_MAX && (first & 1U);
    if ((mode >= 85 && mode < 99) || (mode >= 101 && mode < 111) || mode >= 115)
        target_probe_reply[1] = 0x80 | trace;
    else
        target_probe_reply[1] = (mode >= 26 && mode < 29) || valid_id ? 0 : 1;
    for (unsigned i = 0; i < 4; ++i) {
        target_probe_reply[2 + i] = (uint8_t)(first >> (8 * i));
        target_probe_reply[6 + i] = (uint8_t)(second >> (8 * i));
    }
}
static const uint8_t enter_boot_request[] = {0x80, 'B', 'O', 'O', 'T', 1};
static uint8_t enter_boot_reply[] __attribute__((aligned(4))) = {0x80, 0};
enum BootState { BOOT_IDLE, BOOT_REQUESTED, BOOT_REPLY_SENT, BOOT_ACKED };
static volatile enum BootState boot_state;

void aice_usb_reset(void)
{
    first_packet[0] = 0;
    first_unhandled[0] = 0;
    control_pending = CTRL_IDLE;
    control_replies[CTRL_PIN_STATUS - 1][5] = 0x05;
    boot_state = BOOT_IDLE;
    target_probe_pending = PROBE_IDLE;
    target_probe_length = 0;
    memory_receive_open = 0;
    fast_write_request_size = 0;
    fast_read_words_left = 0;
    bus_address = 0;
    bus_address_valid = 0;
    transfer_led_state = TRANSFER_LED_IDLE;
    sdp_release_pins();
    funDigitalWrite(BOOT_LED_PIN, 1);
    target_poll_interval = 0;
}

int HandleSetupCustom(struct _USBState *ctx, int code)
{
    if ((code != 0x5a && code != 0x5b) || ctx->USBFS_SetupReqType != 0xc0 || ctx->USBFS_IndexValue != 0)
        return 0;

    const uint8_t *packet = code == 0x5a ? first_packet : first_unhandled;
    unsigned length = packet[0] + 1U;
    memcpy(capture, packet, length);
    ctx->pCtrlPayloadPtr = capture;
    return ctx->USBFS_SetupReqLen < length ? ctx->USBFS_SetupReqLen : length;
}

static void queue_fast_write_packet(const uint8_t *data, unsigned length)
{
    const unsigned remaining = fast_write_request_size - memory_request_length;
    if (length > remaining || (length < USB_BULK_PACKET_SIZE && length != remaining)) {
        fast_write_request_size = 0;
        write_be32(target_probe_reply, 0xff000000U);
        target_probe_length = 4;
        return;
    }
    memcpy(memory_requests + memory_request_length, data, length);
    memory_request_length += length;
    if (memory_request_length == fast_write_request_size) {
        fast_write_request_size = 0;
        target_probe_pending = PROBE_FAST_WRITE;
    }
}

static void remember_unhandled(const uint8_t *data, unsigned length)
{
    if (first_unhandled[0] == 0) {
        if (length > USB_BULK_PACKET_SIZE)
            length = USB_BULK_PACKET_SIZE;
        memcpy(first_unhandled + 1, data, length);
        first_unhandled[0] = (uint8_t)length;
    }
}

static void finish_memory_pack(void)
{
    memory_receive_open = 0;
    if (valid_memory_requests(memory_requests, memory_request_length)) {
        memory_reply_offset = memory_reply_size = 0;
        target_probe_pending = PROBE_MEMORY_WORDS;
    } else {
        remember_unhandled(memory_requests, memory_request_length);
        write_be32(target_probe_reply, 0xff000000U);
        target_probe_length = 4;
    }
}

static void queue_memory_pack_packet(const uint8_t *data, unsigned length)
{
    if (memory_request_length + length > sizeof(memory_requests)) {
        memory_receive_open = 0;
        remember_unhandled(memory_requests, memory_request_length);
        write_be32(target_probe_reply, 0xff000000U);
        target_probe_length = 4;
        return;
    }
    memcpy(memory_requests + memory_request_length, data, length);
    memory_request_length += length;
    if (length < USB_BULK_PACKET_SIZE)
        finish_memory_pack();
    else {
        memory_receive_tick = SysTick->CNTL;
        memory_receive_open = 1;
    }
}

void HandleDataOut(struct _USBState *ctx, int ep, uint8_t *data, int len)
{
    (void)ctx;
    if (ep != 2)
        return;
    if (!(USBFS->INT_ST & RB_UIS_TOG_OK)) {
        UEP_CTRL_RX(2) ^= USBFS_UEP_R_TOG;
        return;
    }
    if (len < 0 || len > USB_BULK_PACKET_SIZE)
        return;
    if (memory_receive_open) {
        queue_memory_pack_packet(data, (unsigned)len);
        return;
    }
    if (len == 0)
        return;
    if (first_packet[0] == 0) {
        memcpy(first_packet + 1, data, (unsigned)len);
        first_packet[0] = (uint8_t)len;
    }

    if (fast_write_request_size) {
        queue_fast_write_packet(data, (unsigned)len);
        return;
    }

    if (len == sizeof(enter_boot_request) &&
        memcmp(data, enter_boot_request, sizeof(enter_boot_request)) == 0) {
        if (boot_state == BOOT_IDLE)
            boot_state = BOOT_REQUESTED;
        return;
    }

    if (len == 3 && data[0] == 0 && data[1] == 0x0f && data[2] == 0) {
        if (boot_state == BOOT_IDLE && target_probe_pending == PROBE_IDLE && !target_probe_length)
            target_probe_pending = PROBE_AICE_SCAN;
        return;
    }

    if (data[0] == 0x26 || data[0] == 0x2e ||
        (len > 8 && memcmp(data, "\x28\x00\x00\x01", 4) == 0)) {
        if (boot_state == BOOT_IDLE && target_probe_pending == PROBE_IDLE && !target_probe_length) {
            memory_request_length = 0;
            queue_memory_pack_packet(data, (unsigned)len);
        }
        return;
    }

    if (len >= FAST_HEADER_SIZE && (data[0] == 0x27 || data[0] == 0x2f) &&
        (data[1] | data[3]) == 0 && read_be32(data + 4) == 0) {
        if (boot_state == BOOT_IDLE && target_probe_pending == PROBE_IDLE && !target_probe_length) {
            const unsigned word_count = (unsigned)data[2] + 1;
            if (data[0] == 0x27 && len == FAST_HEADER_SIZE) {
                fast_read_words_left = fast_read_word_count = (uint16_t)word_count;
                target_probe_pending = PROBE_FAST_READ;
            } else if (data[0] == 0x2f) {
                memory_request_length = 0;
                fast_write_request_size = FAST_HEADER_SIZE + word_count * 4;
                queue_fast_write_packet(data, (unsigned)len);
            }
        }
        return;
    }

    enum ProbeRequest edm_request = PROBE_IDLE;
    if (len == 40 && memcmp(data, "\x2b\x00\x03\x00", 4) == 0 &&
        memcmp(data + 20, "\x28\x00\x00\x03\x00\x00\x00\x02"
                          "\x3e\x00\x00\x00\x00\x00\x00\x00"
                          "\x20\x00\x00\x03", 20) == 0) {
        edm_request = PROBE_EXECUTE_DIM;
    } else if (len == 4 && data[1] == 0 && data[2] == 0) {
        if (data[0] == 0x21 && (data[3] <= EDM_LAST_BPC || data[3] == EDM_CFG || data[3] == EDM_SW ||
                                 data[3] == EDM_CTL || data[3] == EDM_DIMBR || data[3] == EDM_TECR0))
            edm_request = PROBE_READ_EDMSR;
        else if (data[0] == 0x20 && data[3] <= EDM_MISC_ACC_CTL && data[3] != EDM_MISC_CMDR)
            edm_request = PROBE_READ_MISC;
        else if (data[0] == 0x22 && data[3] == 0)
            edm_request = PROBE_READ_DTR;
    } else if (len == 8 && memcmp(data, "\x21\x00\x00\x30\x22\x00\x00\x00", 8) == 0) {
        edm_request = PROBE_READ_EDMSW_DTR;
    } else if (len == 8 && memcmp(data, "\x28\x00\x00\x01", 4) == 0) {
        edm_request = PROBE_WRITE_MISC;
    } else if (len == 8 && memcmp(data, "\x28\x00\x00", 3) == 0 &&
               (data[4] | data[5] | data[6]) == 0) {
        if ((data[3] == EDM_MISC_CMDR && (data[7] == 0 || data[7] == 4 || data[7] == 5)) ||
            (data[3] == EDM_MISC_DBGER && data[7] > 0 && data[7] <= 0x1f) ||
            (data[3] == EDM_MISC_DIMIR && data[7] == 0) ||
            (data[3] == EDM_MISC_ACC_CTL && data[7] <= 2))
            edm_request = PROBE_WRITE_MISC;
    } else if (len == 8 && memcmp(data, "\x29\x00\x00", 3) == 0 &&
               (data[3] <= EDM_LAST_BPC || data[3] == EDM_CTL || data[3] == EDM_DIMBR)) {
        edm_request = PROBE_WRITE_EDMSR;
    } else if (len == 8 && memcmp(data, "\x2a\x00\x00\x00", 4) == 0) {
        edm_request = PROBE_WRITE_DTR;
    } else if (len == 12 && memcmp(data, "\x2a\x00\x00\x00", 4) == 0 &&
               memcmp(data + 8, "\x21\x00\x00\x30", 4) == 0) {
        edm_request = PROBE_WRITE_DTR_EDMSW;
    }
    if (edm_request != PROBE_IDLE) {
        if (boot_state == BOOT_IDLE && target_probe_pending == PROBE_IDLE && !target_probe_length) {
            edm_address = data[3];
            if (len == 8 || edm_request == PROBE_WRITE_DTR_EDMSW)
                edm_write_value = read_be32(data + 4);
            else if (edm_request == PROBE_EXECUTE_DIM)
                for (unsigned i = 0; i < 4; ++i)
                    edm_dim_words[i] = read_be32(data + 4 + 4 * i);
            target_probe_pending = edm_request;
        }
        return;
    }

    if (AICE_ENABLE_DIAGNOSTICS && len == sizeof(sdp_probe_request) + 1 &&
        memcmp(data, sdp_probe_request, sizeof(sdp_probe_request)) == 0 &&
        data[4] >= 1 && data[4] <= 142) {
        if (boot_state == BOOT_IDLE && target_probe_pending == PROBE_IDLE && !target_probe_length) {
            sdp_probe_mode = data[4];
            target_probe_pending = PROBE_ANDES_SDP;
        }
        return;
    }
    if (len == 3 && data[0] == 0x50 && data[1] == 0) {
        uint8_t reply = CTRL_IDLE;
        if (data[2] == 0)
            reply = CTRL_ICE_STATE;
        else if (data[2] >= 1 && data[2] <= 4)
            reply = data[2];
        else if (data[2] == 0x22)
            reply = CTRL_BATCH_INFO;
        else if (data[2] == 0x3b)
            reply = CTRL_BATCH_BUF5;
        if (reply != CTRL_IDLE) {
            if (control_pending == CTRL_IDLE)
                control_pending = reply;
            return;
        }
    }

    if (len == 7 && data[0] == 0x51 && data[1] == 0) {
        const uint32_t value = read_be32(data + 3);
        uint8_t reply = CTRL_IDLE;
        if (data[2] == 0x01 && value == 0x02) {
            // AICE TRST: reinitialize the two-wire debug link before acknowledging.
            reply = CTRL_RESYNC;
        } else if (data[2] == 0 && value == AICE_CLOCK_AUTO) {
            reply = CTRL_CLOCK_SCAN;
        } else if ((data[2] == 0 && value == AICE_CLOCK_PROFILE) ||
                   (data[2] == 0x07 && value == AICE_TIMEOUT_MS)) {
            // The probe has one validated SDP profile. Its transactions complete within 500 ms.
            reply = CTRL_WRITE_ACK;
        } else if (data[2] == 0x04 && (value & ~4U) == 0xc0000001U) {
            reply = CTRL_SET_PIN_STATUS;
        } else if (data[2] == 0x02 && value == 1) {
            // There is no latched timeout in the current transport.
            reply = CTRL_WRITE_ACK;
        }
        if (reply != CTRL_IDLE) {
            if (control_pending == CTRL_IDLE) {
                if (reply == CTRL_SET_PIN_STATUS)
                    pending_pin_status = (uint8_t)value;
                control_pending = reply;
            }
            return;
        }
    }

    remember_unhandled(data, (unsigned)len);
}

static uint8_t execute_target_probe(void)
{
    switch (target_probe_pending) {
    case PROBE_ANDES_SDP:
        if (!AICE_ENABLE_DIAGNOSTICS)
            return 0;
        probe_andes_sdp();
        last_target_poll = SysTick->CNTL;
        sdp_drive_pins(0);
        return 10;
    case PROBE_AICE_SCAN: {
        const uint32_t id = scan_bp26();
        // The count is encoded as count minus one, or 0xff for an empty chain.
        target_probe_reply[0] = 0;
        target_probe_reply[1] = id ? 0 : 0xff;
        write_be32(target_probe_reply + 2, id);
        return 6;
    }
    case PROBE_READ_EDMSW_DTR:
        return probe_edm(PROBE_READ_EDMSR, EDM_SW, 0, target_probe_reply) &&
               probe_edm(PROBE_READ_DTR, 0, 0, target_probe_reply + 8) ? 16 : 0;
    case PROBE_EXECUTE_DIM:
        return probe_execute_dim();
    case PROBE_MEMORY_WORDS:
        return probe_memory_words();
    case PROBE_FAST_READ:
        return probe_fast_memory_read();
    case PROBE_FAST_WRITE:
        return probe_fast_memory_write();
    default:
        return probe_edm(target_probe_pending, edm_address, edm_write_value, target_probe_reply);
    }
}

int main(void)
{
    SystemInit();
    R16_PIN_ALTERNATE &= ~RB_PIN_DEBUG_EN;
    sdp_release_pins();
    funDigitalWrite(BOOT_LED_PIN, 1);
    funPinMode(BOOT_LED_PIN, GPIO_ModeOut_PP_5mA);
    USBFSSetup();
    for (;;) {
        const uint32_t now = SysTick->CNTL;
        const unsigned transfer_led_due = transfer_led_state != TRANSFER_LED_IDLE &&
            (now - transfer_led_tick >= TRANSFER_LED_HALF_PERIOD ||
             now - last_transfer_tick >= TRANSFER_LED_IDLE_TIMEOUT);
        const unsigned poll_due = USBFSCTX.USBFS_DevConfig &&
            now - last_target_poll >= target_poll_interval;
        const unsigned memory_pack_due = memory_receive_open &&
            now - memory_receive_tick >= MEMORY_PACK_IDLE_TICKS;
        if (!control_pending && !target_probe_pending && !target_probe_length &&
            boot_state == BOOT_IDLE && !poll_due && !transfer_led_due && !memory_pack_due) {
            if (USBFSCTX.USBFS_DevConfig)
                sdp_idle_clock_burst();
            continue;
        }
        NVIC_DisableIRQ(USB_IRQn);
        // Hosts can end a word pack with a full USB packet and no zero-length packet.
        if (memory_pack_due && memory_receive_open &&
            SysTick->CNTL - memory_receive_tick >= MEMORY_PACK_IDLE_TICKS)
            finish_memory_pack();
        if (transfer_led_due)
            update_transfer_led(now);
        if (boot_state == BOOT_ACKED) {
            USBFSReset();
            __disable_irq();
            R8_GLOB_RESET_KEEP = BOOT_REQUEST_MARKER;
            SYS_SAFE_ACCESS(R8_RST_WDOG_CTRL |= RB_SOFTWARE_RESET;);
            for (;;) {}
        }
        if (USBFSCTX.USBFS_DevConfig) {
            if (boot_state == BOOT_REQUESTED &&
                USBFS_SendEndpointNEW(3, enter_boot_reply, sizeof(enter_boot_reply), 0) == 0)
                boot_state = BOOT_REPLY_SENT;
            else if (boot_state == BOOT_IDLE && control_pending && !target_probe_length &&
                     target_probe_pending != PROBE_FAST_READ &&
                     !(target_probe_pending == PROBE_MEMORY_WORDS && memory_reply_offset) &&
                     !USBFSCTX.endpoints[3].busy) {
                if (control_pending == CTRL_RESYNC || control_pending == CTRL_CLOCK_SCAN) {
                    if (control_pending == CTRL_RESYNC)
                        target_poll_interval = 0;
                    scan_bp26();
                    control_pending = CTRL_WRITE_ACK;
                } else if (control_pending == CTRL_SET_PIN_STATUS) {
                    // Store the AICE DBGI routing flag. The SDP target has only TCKC and TMSC.
                    control_replies[CTRL_PIN_STATUS - 1][5] = pending_pin_status;
                    control_pending = CTRL_WRITE_ACK;
                }
                const int length = control_pending == CTRL_WRITE_ACK ? 2 : 6;
                if (USBFS_SendEndpointNEW(3, control_replies[control_pending - 1], length, 0) == 0)
                    control_pending = CTRL_IDLE;
            } else if (boot_state == BOOT_IDLE && !USBFSCTX.endpoints[3].busy) {
                if (!target_probe_length && target_probe_pending != PROBE_IDLE) {
                    target_probe_length = execute_target_probe();
                    const unsigned more = (target_probe_pending == PROBE_FAST_READ && fast_read_words_left) ||
                        (target_probe_pending == PROBE_MEMORY_WORDS && memory_reply_offset < memory_reply_size);
                    if (!more)
                        target_probe_pending = PROBE_IDLE;
                }
                if (target_probe_length) {
                    if (USBFS_SendEndpointNEW(3, target_probe_reply, target_probe_length, 0) == 0)
                        target_probe_length = 0;
                } else if (target_probe_pending == PROBE_IDLE && poll_due &&
                         (uint32_t)(SysTick->CNTL - last_target_poll) >= target_poll_interval)
                    scan_bp26();
            }
        }
        NVIC_EnableIRQ(USB_IRQn);
    }
}
int HandleInRequest(struct _USBState *ctx, int ep, uint8_t *data, int len)
{
    (void)ctx;
    if (ep == 3 && boot_state == BOOT_REPLY_SENT)
        boot_state = BOOT_ACKED;
    (void)data;
    (void)len;
    return 0;
}
