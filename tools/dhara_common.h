/* Helpers shared by the /dev/dhara user-space tools. */
#ifndef DHARA_COMMON_H
#define DHARA_COMMON_H

#include <stdbool.h>
#include <stdint.h>

#include "../include/dhara_ioctl.h"

#define DHARA_DEFAULT_PATH "/dev/dhara"

/* Same deterministic payload as stress_test.c, so a reader can recompute
 * it from the id and catch torn or corrupted packets byte for byte. */
static inline void dhara_fill(struct dhara_packet *p, uint64_t id)
{
	p->id = id;
	for (unsigned i = 0; i < DHARA_PAYLOAD_SIZE; i++)
		p->payload[i] = (uint8_t)((id * 2654435761ULL + i * 40503ULL) & 0xFFu);
}

static inline bool dhara_verify(const struct dhara_packet *p)
{
	for (unsigned i = 0; i < DHARA_PAYLOAD_SIZE; i++)
		if (p->payload[i] != (uint8_t)((p->id * 2654435761ULL + i * 40503ULL) & 0xFFu))
			return false;
	return true;
}

#endif /* DHARA_COMMON_H */
