#ifndef RINGBUFFER_H
#define RINGBUFFER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <pthread.h>

/* Fixed-size "packet" stored in the ring, modeled loosely on a NIC
 * descriptor: an id (sequence number) plus a fixed-size payload. */
#define PACKET_PAYLOAD_SIZE 32

typedef struct {
    uint64_t id;
    uint8_t payload[PACKET_PAYLOAD_SIZE];
} packet_t;

typedef struct {
    packet_t *slots;
    size_t capacity;   /* number of slots */
    size_t head;       /* next slot to pop */
    size_t tail;       /* next slot to push */
    size_t count;      /* number of occupied slots */

    pthread_mutex_t lock;
    pthread_cond_t not_full;
    pthread_cond_t not_empty;

    bool shutdown;      /* set by ringbuffer_destroy to unblock waiters */
} ringbuffer_t;

/* Initializes rb with the given capacity (must be > 0). Returns 0 on
 * success, -1 on allocation failure. */
int ringbuffer_init(ringbuffer_t *rb, size_t capacity);

/* Releases resources held by rb. Wakes any threads blocked in
 * ringbuffer_push/ringbuffer_pop so they return false. Not safe to call
 * concurrently with push/pop other than the wakeup itself; join producer
 * and consumer threads before calling this. */
void ringbuffer_destroy(ringbuffer_t *rb);

/* Blocking push: waits until a slot is free (or the buffer is shut down),
 * then copies *pkt into the ring. Returns true on success, false if the
 * buffer was shut down while waiting. */
bool ringbuffer_push(ringbuffer_t *rb, const packet_t *pkt);

/* Blocking pop: waits until a packet is available (or the buffer is shut
 * down and drained), then copies it into *out. Returns true on success,
 * false if the buffer was shut down and empty. */
bool ringbuffer_pop(ringbuffer_t *rb, packet_t *out);

#endif /* RINGBUFFER_H */
