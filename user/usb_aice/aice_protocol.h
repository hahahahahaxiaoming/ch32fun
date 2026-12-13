#ifndef AICE_PROTOCOL_H
#define AICE_PROTOCOL_H

#include <stdint.h>

enum { AICE_BULK_PACKET_SIZE = 64 };

void aice_reset(void);
// Called by the transport for at most one USB bulk packet, including empty packets.
void aice_receive(const uint8_t *data, unsigned length);
unsigned aice_receiving(void);
const uint8_t *aice_first_unhandled(void);
#if AICE_PROFILE
unsigned aice_profile_read(uint8_t *data);
#endif

unsigned aice_work_due(uint32_t now, unsigned configured);
void aice_service_timers(uint32_t now, unsigned poll_target);
void aice_idle_clock(void);

// The transport calls these with its interrupt masked. It must not reuse an
// IN buffer until the USB controller has finished sending it.
uint8_t *aice_reply(unsigned *length);
void aice_reply_sent(const uint8_t *reply);

#endif
