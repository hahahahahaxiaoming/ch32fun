#ifndef ANDES_SDP_H
#define ANDES_SDP_H

#include <stdint.h>

enum { EDM_LAST_BPC = 0x07, EDM_CFG = 0x28, EDM_SW = 0x30, EDM_CTL = 0x38,
       EDM_DIMBR = 0x50, EDM_TECR0 = 0x70 };
enum { EDM_MISC_DIMIR = 0, EDM_MISC_SBAR = 1, EDM_MISC_CMDR = 2,
       EDM_MISC_DBGER = 3, EDM_MISC_ACC_CTL = 4 };

enum SdpEdmOperation {
    SDP_READ_MISC, SDP_WRITE_MISC, SDP_READ_EDMSR, SDP_WRITE_EDMSR,
    SDP_READ_DTR, SDP_WRITE_DTR,
};

void sdp_init(void);
void sdp_reset(void);
uint32_t sdp_scan(unsigned restart);
unsigned sdp_connected(void);
unsigned sdp_poll_due(uint32_t now);
unsigned sdp_check_connection(void);
void sdp_idle_clock_burst(void);
unsigned sdp_led_due(uint32_t now);
void sdp_update_led(uint32_t now);

uint32_t sdp_read_mem_word(uint32_t word_address);
unsigned sdp_transfer_mem_narrow(uint32_t address, unsigned width, unsigned write,
                                 uint32_t *value);
unsigned sdp_read_mem_batch(uint32_t sbar, uint8_t *data, unsigned count);
unsigned sdp_write_mem_words(const uint8_t *requests, unsigned count);
unsigned sdp_write_mem_batch(uint32_t sbar, const uint8_t *data, unsigned count);
unsigned sdp_edm_transfer(enum SdpEdmOperation operation, unsigned address,
                          uint32_t value, uint32_t *result);
unsigned sdp_program_dim(const volatile uint32_t instructions[4], uint8_t *pulses, unsigned capacity);
void sdp_execute_dim(void);
uint8_t sdp_run_diagnostic(unsigned mode, uint32_t ids[2]);

#endif
