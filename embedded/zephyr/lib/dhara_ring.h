/*
 * dhara_ring.h - the dhara packet ring buffer ported to Zephyr RTOS.
 *
 * Same idea as ringbuffer.c (fixed slots of id + 32-byte payload, FIFO,
 * blocking producers/consumers) but built from Zephyr kernel objects so
 * it can also be fed from interrupt context:
 *
 *   - two counting semaphores replace the pthread condition variables:
 *     free_slots (starts at capacity) and used_slots (starts at 0).
 *     push takes free_slots and gives used_slots; pop does the reverse.
 *   - a k_spinlock guards head/tail. A k_mutex cannot be used here,
 *     because mutexes may not be taken in an ISR; the spinlock masks
 *     interrupts on this single-core target, which keeps the critical
 *     section (one 40-byte copy) short.
 *
 * From an ISR, push/pop must be called with K_NO_WAIT.
 */
#ifndef DHARA_RING_H
#define DHARA_RING_H

#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>

#define DHARA_PAYLOAD_SIZE 32

struct dhara_pkt {
	uint64_t id;
	uint8_t payload[DHARA_PAYLOAD_SIZE];
};

struct dhara_ring {
	struct dhara_pkt *slots;
	uint32_t capacity;
	uint32_t head; /* next slot to pop */
	uint32_t tail; /* next slot to push */
	struct k_spinlock lock;
	struct k_sem free_slots;
	struct k_sem used_slots;
};

/* 0 on success, -EINVAL if slots is NULL or capacity is 0. */
int dhara_ring_init(struct dhara_ring *r, struct dhara_pkt *slots,
		    uint32_t capacity);

/* Copy *pkt into the ring, waiting up to timeout for a free slot.
 * Returns 0, -EBUSY (full, K_NO_WAIT), -EAGAIN (timed out) or -EINVAL
 * (a blocking timeout from ISR context). */
int dhara_ring_push(struct dhara_ring *r, const struct dhara_pkt *pkt,
		    k_timeout_t timeout);

/* Pop the oldest packet into *out; same return codes as push. */
int dhara_ring_pop(struct dhara_ring *r, struct dhara_pkt *out,
		   k_timeout_t timeout);

/* Packets currently queued (a snapshot). */
uint32_t dhara_ring_count(struct dhara_ring *r);

/* Deterministic payload, identical to stress_test.c. */
void dhara_fill(struct dhara_pkt *p, uint64_t id);
bool dhara_verify(const struct dhara_pkt *p);

#endif /* DHARA_RING_H */
