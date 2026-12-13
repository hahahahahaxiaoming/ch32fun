#include <string.h>
#include "ch32fun.h"
#include "aice_protocol.h"
#include "sdp.h"

static uint8_t first_unhandled[AICE_BULK_PACKET_SIZE + 1];

enum ControlReply {
    CTRL_IDLE, CTRL_HARDWARE, CTRL_FPGA, CTRL_FIRMWARE, CTRL_PIN_STATUS,
    CTRL_BATCH_INFO, CTRL_BATCH_BUF5, CTRL_ICE_STATE, CTRL_WRITE_ACK,
    CTRL_RESYNC, CTRL_CLOCK_SCAN, CTRL_SET_PIN_STATUS, CTRL_CUSTOM_DELAY, CTRL_SRST,
    CTRL_WRITE_ERROR,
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
static uint8_t legacy_reset_script;
static uint8_t control_write_error[4] __attribute__((aligned(4))) = {0xff, 0};
static volatile uint8_t pending_pin_status;
static const uint8_t sdp_probe_request[] = {0x80, 'S', 'D', 'P'};
static volatile uint8_t sdp_probe_mode;
static uint8_t target_probe_reply[AICE_BULK_PACKET_SIZE] __attribute__((aligned(4)));
enum ProbeRequest {
    PROBE_IDLE, PROBE_ANDES_SDP, PROBE_AICE_SCAN, PROBE_READ_EDMSR, PROBE_READ_MISC,
    PROBE_WRITE_MISC, PROBE_WRITE_EDMSR, PROBE_READ_DTR, PROBE_READ_EDMSW_DTR,
    PROBE_EXECUTE_DIM, PROBE_PROGRAM_DIM, PROBE_TRIGGER_DIM, PROBE_WRITE_DTR, PROBE_WRITE_DTR_EDMSW,
    PROBE_READ_MEMORY_WORD, PROBE_MEMORY_WORDS, PROBE_FAST_READ, PROBE_FAST_WRITE,
};
static volatile enum ProbeRequest target_probe_pending;
static volatile uint8_t target_probe_length;
static volatile uint32_t edm_write_value;
static volatile uint32_t single_word_address;
static volatile uint32_t edm_dim_words[4];
static volatile uint8_t edm_address;
enum { FAST_HEADER_SIZE = 8, FAST_MAX_WORDS = 256 };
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

#define LEGACY_DELAY_MS 50U
#define MEMORY_PACK_IDLE_TICKS (4U * (FUNCONF_SYSTEM_CORE_CLOCK / 1000U))

#if AICE_PROFILE
static uint32_t profile[8];

unsigned aice_profile_read(uint8_t *data)
{
    memcpy(data, profile, sizeof(profile));
    return sizeof(profile);
}
#endif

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


static uint32_t scan_target(unsigned restart)
{
    const uint32_t id = sdp_scan(restart);
    if (!id)
        bus_address_valid = 0;
    return id;
}

static unsigned ensure_target(void)
{
    return sdp_connected() || scan_target(0);
}

static uint8_t probe_read_mem_word(uint32_t word_address, uint8_t *reply)
{
    if (!ensure_target())
        return 0;
    const uint32_t value = sdp_read_mem_word(word_address);
    write_be32(reply, 0x26000000U);
    write_be32(reply + 4, value);
    return 8;
}

static unsigned is_memory_access(uint8_t command)
{
    const unsigned read_command = command & ~0x08U;
    return read_command >= 0x24 && read_command <= 0x26;
}

static uint8_t probe_mem_narrow(const uint8_t *request, uint32_t address, uint8_t *reply)
{
    const unsigned write = (request[0] & 0x08U) != 0;
    const unsigned width = (request[0] & 1U) ? 16 : 8;
    uint32_t value = write ? read_be32(request + 8) : 0;
    const unsigned ok = ensure_target() && sdp_transfer_mem_narrow(address, width, write, &value);
    write_be32(reply, (uint32_t)(ok ? request[0] : 0xff) << 24);
    if (!write)
        write_be32(reply + 4, ok ? value : 0);
    return write ? 4 : 8;
}

static unsigned memory_request_size(const uint8_t *data, unsigned remaining)
{
    if (remaining < 8 || (data[1] | data[2]) != 0)
        return 0;
    if (data[0] == 0x28 && data[3] == EDM_MISC_SBAR)
        return 8;
    if (data[3] != 0 || !is_memory_access(data[0]))
        return 0;
    const unsigned read_command = data[0] & ~0x08U;
    const unsigned max_address_byte = 0x100U >> (read_command - 0x24);
    if (data[4] >= max_address_byte)
        return 0;
    if ((data[0] & 0x08U) == 0)
        return 8;
    return remaining >= 12 ? 12 : 0;
}

static unsigned valid_memory_requests(const uint8_t *data, unsigned length)
{
    for (unsigned offset = 0; offset < length;) {
        const unsigned size = memory_request_size(data + offset, length - offset);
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
        if (request[0] == 0x2e) {
            unsigned words = 1;
            while (offset + (words + 1) * 12 <= memory_request_length &&
                   request[words * 12] == 0x2e)
                ++words;
            if (!ensure_target())
                break;
            const unsigned completed = sdp_write_mem_words(request, words);
            for (unsigned i = 0; i < completed; ++i) {
                write_be32(memory_requests + reply_length, 0x2e000000U);
                reply_length += 4;
            }
            if (completed != words) {
                write_be32(memory_requests + reply_length, 0xff000000U);
                reply_length += 4;
                break;
            }
            offset += words * 12;
            continue;
        }
        if (request[0] == 0x26) {
            count = probe_read_mem_word(address, reply);
            offset += 8;
        } else if (is_memory_access(request[0])) {
            count = probe_mem_narrow(request, address, reply);
            offset += (request[0] & 0x08U) ? 12 : 8;
        } else {
            count = probe_edm(PROBE_WRITE_MISC, EDM_MISC_SBAR, address, reply);
            offset += 8;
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

static uint8_t probe_fast_memory_read(void)
{
    unsigned length = 0;
    const unsigned fixed_address = bus_address & 2U;
    if (fast_read_words_left == fast_read_word_count) {
        if (!fast_memory_address_valid(fast_read_word_count, 0) || !ensure_target() ||
            (!fixed_address && !sdp_read_mem_batch(bus_address, memory_requests, fast_read_word_count))) {
            fast_read_words_left = 0;
            write_be32(target_probe_reply, 0xff000000U);
            return 4;
        }
        if (!fixed_address)
            bus_address += fast_read_word_count * 4U;
        write_be32(target_probe_reply, 0x27000000U | ((fast_read_word_count - 1U) << 8));
        length = 4;
    }

    unsigned words = (sizeof(target_probe_reply) - length) / 4;
    if (words > fast_read_words_left)
        words = fast_read_words_left;
    if (fixed_address) {
        // A FIFO read must return one word for each explicit bus access.
#if AICE_PROFILE
        const uint32_t start = SysTick->CNTL;
#endif
        for (unsigned i = 0; i < words; ++i) {
            const uint32_t value = sdp_read_mem_word(bus_address >> 2);
            write_be32(target_probe_reply + length + 4 * i, value);
        }
#if AICE_PROFILE
        profile[0] += words;
        profile[1] += SysTick->CNTL - start;
#endif
    } else {
        const unsigned offset = (fast_read_word_count - fast_read_words_left) * 4;
        memcpy(target_probe_reply + length, memory_requests + offset, 4 * words);
    }
    fast_read_words_left -= words;
    return (uint8_t)(length + 4 * words);
}

static uint8_t probe_fast_memory_write(void)
{
    const unsigned word_count = (memory_request_length - FAST_HEADER_SIZE) / 4;
    uint32_t response = 0xff000000U;
    if (fast_memory_address_valid(word_count, 1) && ensure_target() &&
        sdp_write_mem_batch(bus_address, memory_requests + FAST_HEADER_SIZE, word_count)) {
        if (!(bus_address & 2U))
            bus_address += word_count * 4U;
        response = 0x2f000000U | ((word_count - 1U) << 8);
    }
    write_be32(target_probe_reply, response);
    return 4;
}

static uint8_t probe_edm(enum ProbeRequest request, unsigned address, uint32_t value, uint8_t *reply)
{
    if (!ensure_target())
        return 0;

    // Latch SBAR until the host starts a fast USB memory command.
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


    enum SdpEdmOperation operation;
    uint8_t command;
    switch (request) {
    case PROBE_READ_MISC: operation = SDP_READ_MISC; command = 0x20; break;
    case PROBE_WRITE_MISC: operation = SDP_WRITE_MISC; command = 0x28; break;
    case PROBE_READ_EDMSR: operation = SDP_READ_EDMSR; command = 0x21; break;
    case PROBE_WRITE_EDMSR: operation = SDP_WRITE_EDMSR; command = 0x29; break;
    case PROBE_READ_DTR: operation = SDP_READ_DTR; command = 0x22; break;
    case PROBE_WRITE_DTR:
    case PROBE_WRITE_DTR_EDMSW: operation = SDP_WRITE_DTR; command = 0x2a; break;
    default: return 0;
    }

    // The older burner reinitializes EDM_CTL while the core remains halted.
    // Keep debug exception routing enabled when it selects V3 EDM mode.
    if (legacy_reset_script && operation == SDP_WRITE_EDMSR && address == EDM_CTL && value == 0x40U)
        value |= 0x80000000U;
    uint32_t result;
    const unsigned valid = sdp_edm_transfer(operation, address, value, &result);
    const unsigned write = operation == SDP_WRITE_MISC || operation == SDP_WRITE_EDMSR ||
        operation == SDP_WRITE_DTR;
    reply[0] = valid ? command : 0xff;
    memset(reply + 1, 0, 3);
    if (request == PROBE_WRITE_DTR_EDMSW) {
        write_be32(reply + 4, 0x21000000U);
        write_be32(reply + 8, result);
        return 12;
    }
    if (!write)
        write_be32(reply + 4, result);
    return write ? 4 : 8;
}

static void probe_program_dim(uint8_t *reply)
{
    // The memory request buffer is idle while executing a DIM command.
    const unsigned ready = ensure_target() &&
        sdp_program_dim(edm_dim_words, memory_requests, sizeof(memory_requests));
    write_be32(reply, ready ? 0x2b000300U : 0xff000300U);
}

static unsigned reset_target(void)
{
    uint32_t result;
    bus_address_valid = 0;
    if (!ensure_target())
        return 0;
    const unsigned asserted = sdp_edm_transfer(SDP_WRITE_MISC, EDM_MISC_CMDR, 4, &result);
    Delay_Ms(LEGACY_DELAY_MS);
    const unsigned released = sdp_edm_transfer(SDP_WRITE_MISC, EDM_MISC_CMDR, 0, &result);
    return asserted && released;
}

static uint8_t probe_execute_dim(void)
{
    uint8_t *reply = target_probe_reply;
    memset(reply, 0, 20);
    probe_program_dim(reply);
    if (reply[0] != 0x2b)
        return 20;
    if (probe_edm(PROBE_WRITE_MISC, EDM_MISC_DBGER, 2, reply + 4) != 4 || reply[4] != 0x28)
        return 20;
    sdp_execute_dim();
    reply[8] = 0xff;
    if (probe_edm(PROBE_READ_MISC, EDM_MISC_DBGER, 0, reply + 12) == 8 && (reply[19] & 2U))
        reply[8] = 0x3e;
    return 20;
}

void aice_reset(void)
{
#if AICE_PROFILE
    memset(profile, 0, sizeof(profile));
#endif
    first_unhandled[0] = 0;
    control_pending = CTRL_IDLE;
    legacy_reset_script = 0;
    control_replies[CTRL_PIN_STATUS - 1][5] = 0x05;
    target_probe_pending = PROBE_IDLE;
    target_probe_length = 0;
    memory_receive_open = 0;
    fast_write_request_size = 0;
    fast_read_words_left = 0;
    bus_address = 0;
    bus_address_valid = 0;
    sdp_reset();
}

const uint8_t *aice_first_unhandled(void)
{
    return first_unhandled;
}

unsigned aice_receiving(void)
{
    return memory_receive_open || fast_write_request_size;
}

static void queue_fast_write_packet(const uint8_t *data, unsigned length)
{
    const unsigned remaining = fast_write_request_size - memory_request_length;
    if (length > remaining || (length < AICE_BULK_PACKET_SIZE && length != remaining)) {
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
        if (length > AICE_BULK_PACKET_SIZE)
            length = AICE_BULK_PACKET_SIZE;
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
    if (length < AICE_BULK_PACKET_SIZE)
        finish_memory_pack();
    else {
        memory_receive_tick = SysTick->CNTL;
        memory_receive_open = 1;
    }
}


void aice_receive(const uint8_t *data, unsigned len)
{
    if (memory_receive_open) {
        queue_memory_pack_packet(data, len);
        return;
    }
    if (!len)
        return;
    if (fast_write_request_size) {
        queue_fast_write_packet(data, len);
        return;
    }

    if (len == 3 && data[0] == 0 && data[1] == 0x0f && data[2] == 0) {
        if (target_probe_pending == PROBE_IDLE && !target_probe_length)
            target_probe_pending = PROBE_AICE_SCAN;
        return;
    }

    if (is_memory_access(data[0]) ||
        (len > 8 && memcmp(data, "\x28\x00\x00\x01", 4) == 0)) {
        if (target_probe_pending == PROBE_IDLE && !target_probe_length) {
            if (data[0] == 0x26 && len == 8 && memory_request_size(data, len)) {
                single_word_address = read_be32(data + 4);
                target_probe_pending = PROBE_READ_MEMORY_WORD;
            } else {
                memory_request_length = 0;
                queue_memory_pack_packet(data, (unsigned)len);
            }
        }
        return;
    }

    if (len >= FAST_HEADER_SIZE && (data[0] == 0x27 || data[0] == 0x2f) &&
        (data[1] | data[3]) == 0 && read_be32(data + 4) == 0) {
        if (target_probe_pending == PROBE_IDLE && !target_probe_length) {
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
    } else if (len == 20 && memcmp(data, "\x2b\x00\x03\x00", 4) == 0) {
        edm_request = PROBE_PROGRAM_DIM;
    } else if (len == 8 && memcmp(data, "\x3e\x00\x00\x00\x00\x00\x00\x00", 8) == 0) {
        edm_request = PROBE_TRIGGER_DIM;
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
        if (target_probe_pending == PROBE_IDLE && !target_probe_length) {
            edm_address = data[3];
            if (len == 8 || edm_request == PROBE_WRITE_DTR_EDMSW)
                edm_write_value = read_be32(data + 4);
            else if (edm_request == PROBE_EXECUTE_DIM || edm_request == PROBE_PROGRAM_DIM)
                for (unsigned i = 0; i < 4; ++i)
                    edm_dim_words[i] = read_be32(data + 4 + 4 * i);
            target_probe_pending = edm_request;
        }
        return;
    }

    if (AICE_ENABLE_DIAGNOSTICS && len == sizeof(sdp_probe_request) + 1 &&
        memcmp(data, sdp_probe_request, sizeof(sdp_probe_request)) == 0 &&
        data[4] >= 1 && data[4] <= 142) {
        if (target_probe_pending == PROBE_IDLE && !target_probe_length) {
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
        } else if (data[2] == 0x01 && value == 0x01) {
            reply = CTRL_SRST;
        } else if (data[2] == 0x0d && value == 0x00010000U) {
            // ICEman 4.2.2 uses this CUSTOM_DELAY request for its reset script's delay 50.
            reply = CTRL_CUSTOM_DELAY;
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
    case PROBE_ANDES_SDP: {
        if (!AICE_ENABLE_DIAGNOSTICS)
            return 0;
        uint32_t ids[2];
        target_probe_reply[0] = 0x80;
        target_probe_reply[1] = sdp_run_diagnostic(sdp_probe_mode, ids);
        for (unsigned i = 0; i < 4; ++i) {
            target_probe_reply[2 + i] = (uint8_t)(ids[0] >> (8 * i));
            target_probe_reply[6 + i] = (uint8_t)(ids[1] >> (8 * i));
        }
        return 10;
    }
    case PROBE_AICE_SCAN: {
        const uint32_t id = scan_target(0);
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
    case PROBE_PROGRAM_DIM:
        probe_program_dim(target_probe_reply);
        return 4;
    case PROBE_TRIGGER_DIM: {
        const unsigned connected = ensure_target();
        if (connected)
            sdp_execute_dim();
        write_be32(target_probe_reply, connected ? 0x3e000000U : 0xff000000U);
        return 4;
    }
    case PROBE_READ_MEMORY_WORD:
        return probe_read_mem_word(single_word_address, target_probe_reply);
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


unsigned aice_work_due(uint32_t now, unsigned configured)
{
    return control_pending || target_probe_pending != PROBE_IDLE || target_probe_length ||
        (configured && sdp_poll_due(now)) || sdp_led_due(now) ||
        (memory_receive_open && now - memory_receive_tick >= MEMORY_PACK_IDLE_TICKS);
}

void aice_service_timers(uint32_t now, unsigned poll_target)
{
    // A host may end a word pack with a full USB packet and no zero-length packet.
    if (memory_receive_open && now - memory_receive_tick >= MEMORY_PACK_IDLE_TICKS)
        finish_memory_pack();
    if (sdp_led_due(now))
        sdp_update_led(now);
    if (poll_target && sdp_poll_due(now)) {
        if (sdp_connected()) {
            // Read the EDM configuration without resetting an active debug link.
            if (!sdp_check_connection())
                bus_address_valid = 0;
        } else {
            scan_target(0);
        }
    }
}

void aice_idle_clock(void)
{
    sdp_idle_clock_burst();
}

uint8_t *aice_reply(unsigned *length)
{
    if (control_pending && !target_probe_length && target_probe_pending != PROBE_FAST_READ &&
        !(target_probe_pending == PROBE_MEMORY_WORDS && memory_reply_offset)) {
        if (control_pending == CTRL_CUSTOM_DELAY) {
            // The host performs the delay after the control acknowledgement.
            legacy_reset_script = 1;
            control_pending = CTRL_WRITE_ACK;
        } else if (control_pending == CTRL_SRST) {
            control_pending = reset_target() ? CTRL_WRITE_ACK : CTRL_WRITE_ERROR;
        } else if (control_pending == CTRL_RESYNC || control_pending == CTRL_CLOCK_SCAN) {
            scan_target(control_pending == CTRL_RESYNC);
            control_pending = CTRL_WRITE_ACK;
        } else if (control_pending == CTRL_SET_PIN_STATUS) {
            // Keep the DBGI routing flag for ICEman. SDP uses only TCKC and TMSC.
            control_replies[CTRL_PIN_STATUS - 1][5] = pending_pin_status;
            control_pending = CTRL_WRITE_ACK;
        }
        if (control_pending == CTRL_WRITE_ERROR) {
            *length = 2;
            return control_write_error;
        }
        *length = control_pending == CTRL_WRITE_ACK ? 2 : 6;
        return control_replies[control_pending - 1];
    }

    if (!target_probe_length && target_probe_pending != PROBE_IDLE) {
#if AICE_PROFILE
        const enum ProbeRequest request = target_probe_pending;
        const unsigned slot = request == PROBE_FAST_WRITE ? 2 :
            request == PROBE_FAST_READ ? 4 : 6;
        const uint32_t start = SysTick->CNTL;
#endif
        target_probe_length = execute_target_probe();
#if AICE_PROFILE
        ++profile[slot];
        profile[slot + 1] += SysTick->CNTL - start;
#endif
        const unsigned more = (target_probe_pending == PROBE_FAST_READ && fast_read_words_left) ||
            (target_probe_pending == PROBE_MEMORY_WORDS && memory_reply_offset < memory_reply_size);
        if (!more)
            target_probe_pending = PROBE_IDLE;
    }
    if (target_probe_length) {
        *length = target_probe_length;
        return target_probe_reply;
    }
    *length = 0;
    return NULL;
}

void aice_reply_sent(const uint8_t *reply)
{
    if (reply == target_probe_reply)
        target_probe_length = 0;
    else
        control_pending = CTRL_IDLE;
}
