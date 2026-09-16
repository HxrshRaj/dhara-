#include "ringbuffer.h"

#include <stdlib.h>
#include <string.h>

int ringbuffer_init(ringbuffer_t *rb, size_t capacity) {
    if (capacity == 0) {
        return -1;
    }

    rb->slots = calloc(capacity, sizeof(packet_t));
    if (rb->slots == NULL) {
        return -1;
    }

    rb->capacity = capacity;
    rb->head = 0;
    rb->tail = 0;
    rb->count = 0;
    rb->shutdown = false;

    if (pthread_mutex_init(&rb->lock, NULL) != 0) {
        free(rb->slots);
        return -1;
    }
    if (pthread_cond_init(&rb->not_full, NULL) != 0) {
        pthread_mutex_destroy(&rb->lock);
        free(rb->slots);
        return -1;
    }
    if (pthread_cond_init(&rb->not_empty, NULL) != 0) {
        pthread_cond_destroy(&rb->not_full);
        pthread_mutex_destroy(&rb->lock);
        free(rb->slots);
        return -1;
    }

    return 0;
}

void ringbuffer_destroy(ringbuffer_t *rb) {
    pthread_mutex_lock(&rb->lock);
    rb->shutdown = true;
    pthread_cond_broadcast(&rb->not_full);
    pthread_cond_broadcast(&rb->not_empty);
    pthread_mutex_unlock(&rb->lock);

    pthread_mutex_destroy(&rb->lock);
    pthread_cond_destroy(&rb->not_full);
    pthread_cond_destroy(&rb->not_empty);
    free(rb->slots);
    rb->slots = NULL;
}

bool ringbuffer_push(ringbuffer_t *rb, const packet_t *pkt) {
    pthread_mutex_lock(&rb->lock);

    while (rb->count == rb->capacity && !rb->shutdown) {
        pthread_cond_wait(&rb->not_full, &rb->lock);
    }

    if (rb->shutdown) {
        pthread_mutex_unlock(&rb->lock);
        return false;
    }

    rb->slots[rb->tail] = *pkt;
    rb->tail = (rb->tail + 1) % rb->capacity;
    rb->count++;

    pthread_cond_signal(&rb->not_empty);
    pthread_mutex_unlock(&rb->lock);
    return true;
}

bool ringbuffer_pop(ringbuffer_t *rb, packet_t *out) {
    pthread_mutex_lock(&rb->lock);

    while (rb->count == 0 && !rb->shutdown) {
        pthread_cond_wait(&rb->not_empty, &rb->lock);
    }

    if (rb->count == 0 && rb->shutdown) {
        pthread_mutex_unlock(&rb->lock);
        return false;
    }

    *out = rb->slots[rb->head];
    rb->head = (rb->head + 1) % rb->capacity;
    rb->count--;

    pthread_cond_signal(&rb->not_full);
    pthread_mutex_unlock(&rb->lock);
    return true;
}
