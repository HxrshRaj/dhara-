#include "dhara_ring.h"

#include <errno.h>
#include <string.h>

int dhara_ring_init(struct dhara_ring *r, struct dhara_pkt *slots,
		    uint32_t capacity)
{
	if (r == NULL || slots == NULL || capacity == 0) {
		return -EINVAL;
	}
	memset(r, 0, sizeof(*r));
	r->slots = slots;
	r->capacity = capacity;
	k_sem_init(&r->free_slots, capacity, capacity);
	k_sem_init(&r->used_slots, 0, capacity);
	return 0;
}

static bool bad_isr_timeout(k_timeout_t timeout)
{
	return k_is_in_isr() && !K_TIMEOUT_EQ(timeout, K_NO_WAIT);
}

int dhara_ring_push(struct dhara_ring *r, const struct dhara_pkt *pkt,
		    k_timeout_t timeout)
{
	if (bad_isr_timeout(timeout)) {
		return -EINVAL;
	}

	/* Reserve a slot. Once this succeeds the slot is ours: the
	 * semaphore count never exceeds the number of free slots. */
	int ret = k_sem_take(&r->free_slots, timeout);
	if (ret != 0) {
		return ret;
	}

	k_spinlock_key_t key = k_spin_lock(&r->lock);
	r->slots[r->tail] = *pkt;
	r->tail = (r->tail + 1) % r->capacity;
	k_spin_unlock(&r->lock, key);

	/* Publish only after the copy is complete. */
	k_sem_give(&r->used_slots);
	return 0;
}

int dhara_ring_pop(struct dhara_ring *r, struct dhara_pkt *out,
		   k_timeout_t timeout)
{
	if (bad_isr_timeout(timeout)) {
		return -EINVAL;
	}

	int ret = k_sem_take(&r->used_slots, timeout);
	if (ret != 0) {
		return ret;
	}

	k_spinlock_key_t key = k_spin_lock(&r->lock);
	*out = r->slots[r->head];
	r->head = (r->head + 1) % r->capacity;
	k_spin_unlock(&r->lock, key);

	k_sem_give(&r->free_slots);
	return 0;
}

uint32_t dhara_ring_count(struct dhara_ring *r)
{
	return k_sem_count_get(&r->used_slots);
}

void dhara_fill(struct dhara_pkt *p, uint64_t id)
{
	p->id = id;
	for (uint32_t i = 0; i < DHARA_PAYLOAD_SIZE; i++) {
		p->payload[i] = (uint8_t)((id * 2654435761ULL + i * 40503ULL) & 0xFFu);
	}
}

bool dhara_verify(const struct dhara_pkt *p)
{
	for (uint32_t i = 0; i < DHARA_PAYLOAD_SIZE; i++) {
		if (p->payload[i] != (uint8_t)((p->id * 2654435761ULL + i * 40503ULL) & 0xFFu)) {
			return false;
		}
	}
	return true;
}
