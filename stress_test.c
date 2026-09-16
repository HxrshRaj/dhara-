/* Stress test for ringbuffer_t: multiple producer threads and multiple
 * consumer threads hammer one shared ring buffer concurrently. Verifies
 * that every packet pushed is popped exactly once, with its payload
 * intact (proving no torn/corrupted reads under concurrency). */
#include "ringbuffer.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#define TOTAL_PACKETS   100000u
#define PRODUCER_COUNT  4
#define CONSUMER_COUNT  2
#define RING_CAPACITY   64

static ringbuffer_t rb;

static atomic_uint_least64_t next_id = 0;      /* next id to assign to a pushed packet */
static atomic_uint_least64_t reserved_pops = 0; /* slots reserved for consumers to pop */
static atomic_uint_least64_t total_popped = 0;
static atomic_uint_least64_t corrupted_count = 0;
static atomic_uint_least64_t duplicate_count = 0;

static atomic_uchar seen[TOTAL_PACKETS];

/* Deterministic payload derived from the packet id, so a consumer can
 * recompute and verify it byte-for-byte (catches torn/corrupted reads). */
static void fill_payload(packet_t *pkt, uint64_t id) {
    pkt->id = id;
    for (size_t i = 0; i < PACKET_PAYLOAD_SIZE; i++) {
        pkt->payload[i] = (uint8_t)((id * 2654435761ULL + i * 40503ULL) & 0xFFu);
    }
}

static bool verify_payload(const packet_t *pkt) {
    for (size_t i = 0; i < PACKET_PAYLOAD_SIZE; i++) {
        uint8_t expected = (uint8_t)((pkt->id * 2654435761ULL + i * 40503ULL) & 0xFFu);
        if (pkt->payload[i] != expected) {
            return false;
        }
    }
    return true;
}

static void *producer_main(void *arg) {
    (void)arg;
    for (;;) {
        uint64_t id = atomic_fetch_add(&next_id, 1);
        if (id >= TOTAL_PACKETS) {
            break;
        }
        packet_t pkt;
        fill_payload(&pkt, id);
        ringbuffer_push(&rb, &pkt);
    }
    return NULL;
}

static void *consumer_main(void *arg) {
    (void)arg;
    for (;;) {
        /* Reserve the right to pop one packet. Once TOTAL_PACKETS have
         * been reserved across all consumers, stop -- otherwise a
         * consumer could block forever on a packet that will never
         * arrive. */
        uint64_t reservation = atomic_fetch_add(&reserved_pops, 1);
        if (reservation >= TOTAL_PACKETS) {
            break;
        }

        packet_t pkt;
        bool ok = ringbuffer_pop(&rb, &pkt);
        if (!ok) {
            break; /* buffer was shut down */
        }

        if (!verify_payload(&pkt)) {
            atomic_fetch_add(&corrupted_count, 1);
        }

        if (pkt.id < TOTAL_PACKETS) {
            uint8_t already = atomic_exchange(&seen[pkt.id], 1);
            if (already) {
                atomic_fetch_add(&duplicate_count, 1);
            }
        } else {
            atomic_fetch_add(&corrupted_count, 1);
        }

        atomic_fetch_add(&total_popped, 1);
    }
    return NULL;
}

int main(void) {
    if (ringbuffer_init(&rb, RING_CAPACITY) != 0) {
        fprintf(stderr, "ringbuffer_init failed\n");
        return 1;
    }

    pthread_t producers[PRODUCER_COUNT];
    pthread_t consumers[CONSUMER_COUNT];

    for (int i = 0; i < CONSUMER_COUNT; i++) {
        if (pthread_create(&consumers[i], NULL, consumer_main, NULL) != 0) {
            fprintf(stderr, "failed to create consumer %d\n", i);
            return 1;
        }
    }
    for (int i = 0; i < PRODUCER_COUNT; i++) {
        if (pthread_create(&producers[i], NULL, producer_main, NULL) != 0) {
            fprintf(stderr, "failed to create producer %d\n", i);
            return 1;
        }
    }

    for (int i = 0; i < PRODUCER_COUNT; i++) {
        pthread_join(producers[i], NULL);
    }
    for (int i = 0; i < CONSUMER_COUNT; i++) {
        pthread_join(consumers[i], NULL);
    }

    ringbuffer_destroy(&rb);

    uint64_t popped = atomic_load(&total_popped);
    uint64_t corrupted = atomic_load(&corrupted_count);
    uint64_t duplicates = atomic_load(&duplicate_count);

    uint64_t seen_count = 0;
    for (uint64_t i = 0; i < TOTAL_PACKETS; i++) {
        if (atomic_load(&seen[i])) {
            seen_count++;
        }
    }

    printf("packets pushed:   %u\n", TOTAL_PACKETS);
    printf("packets popped:   %llu\n", (unsigned long long)popped);
    printf("unique ids seen:  %llu\n", (unsigned long long)seen_count);
    printf("corrupted:        %llu\n", (unsigned long long)corrupted);
    printf("duplicates:       %llu\n", (unsigned long long)duplicates);

    bool ok = (popped == TOTAL_PACKETS) &&
              (seen_count == TOTAL_PACKETS) &&
              (corrupted == 0) &&
              (duplicates == 0);

    if (!ok) {
        fprintf(stderr, "STRESS TEST FAILED\n");
        return 1;
    }

    printf("STRESS TEST PASSED\n");
    return 0;
}
