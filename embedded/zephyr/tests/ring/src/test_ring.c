/* ztest unit tests for the Zephyr port of the dhara ring. */
#include <errno.h>
#include <zephyr/irq_offload.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "dhara_ring.h"

#define CAP 8

static struct dhara_pkt slots[CAP];
static struct dhara_ring ring;

static void *setup(void)
{
	return NULL;
}

static void before(void *f)
{
	ARG_UNUSED(f);
	zassert_ok(dhara_ring_init(&ring, slots, CAP));
}

ZTEST(dhara_ring, test_init_rejects_bad_args)
{
	struct dhara_ring r;

	zassert_equal(dhara_ring_init(&r, slots, 0), -EINVAL);
	zassert_equal(dhara_ring_init(&r, NULL, CAP), -EINVAL);
	zassert_equal(dhara_ring_count(&ring), 0);
}

ZTEST(dhara_ring, test_fifo_and_payload)
{
	struct dhara_pkt p;

	for (int i = 0; i < CAP; i++) {
		dhara_fill(&p, 100 + i);
		zassert_ok(dhara_ring_push(&ring, &p, K_NO_WAIT));
	}
	zassert_equal(dhara_ring_count(&ring), CAP);
	for (int i = 0; i < CAP; i++) {
		zassert_ok(dhara_ring_pop(&ring, &p, K_NO_WAIT));
		zassert_equal(p.id, 100 + i, "out of order at %d", i);
		zassert_true(dhara_verify(&p));
	}
}

ZTEST(dhara_ring, test_full_and_empty_nonblocking)
{
	struct dhara_pkt p;

	zassert_equal(dhara_ring_pop(&ring, &p, K_NO_WAIT), -EBUSY);
	dhara_fill(&p, 1);
	for (int i = 0; i < CAP; i++) {
		zassert_ok(dhara_ring_push(&ring, &p, K_NO_WAIT));
	}
	zassert_equal(dhara_ring_push(&ring, &p, K_NO_WAIT), -EBUSY);
}

ZTEST(dhara_ring, test_timeouts)
{
	struct dhara_pkt p;
	int64_t t0 = k_uptime_get();

	zassert_equal(dhara_ring_pop(&ring, &p, K_MSEC(20)), -EAGAIN);
	zassert_true(k_uptime_get() - t0 >= 20, "returned too early");
}

ZTEST(dhara_ring, test_wraparound)
{
	struct dhara_pkt p;
	uint64_t next_in = 0, next_out = 0;

	/* 5 rounds of push 5 / pop 5 on an 8-slot ring: indices wrap. */
	for (int round = 0; round < 5; round++) {
		for (int i = 0; i < 5; i++) {
			dhara_fill(&p, next_in++);
			zassert_ok(dhara_ring_push(&ring, &p, K_NO_WAIT));
		}
		for (int i = 0; i < 5; i++) {
			zassert_ok(dhara_ring_pop(&ring, &p, K_NO_WAIT));
			zassert_equal(p.id, next_out++);
			zassert_true(dhara_verify(&p));
		}
	}
	zassert_equal(dhara_ring_count(&ring), 0);
}

static int isr_nowait_ret, isr_forever_ret;

static void isr_push(const void *arg)
{
	struct dhara_pkt p;

	ARG_UNUSED(arg);
	dhara_fill(&p, 77);
	isr_nowait_ret = dhara_ring_push(&ring, &p, K_NO_WAIT);
	isr_forever_ret = dhara_ring_push(&ring, &p, K_FOREVER);
}

ZTEST(dhara_ring, test_push_from_isr)
{
	struct dhara_pkt p;

	irq_offload(isr_push, NULL);
	zassert_ok(isr_nowait_ret, "K_NO_WAIT push from ISR failed");
	zassert_equal(isr_forever_ret, -EINVAL, "blocking push from ISR allowed");
	zassert_ok(dhara_ring_pop(&ring, &p, K_NO_WAIT));
	zassert_equal(p.id, 77);
}

static K_THREAD_STACK_DEFINE(helper_stack, 1024);
static struct k_thread helper;

static void delayed_push(void *a, void *b, void *c)
{
	struct dhara_pkt p;

	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	k_msleep(30);
	dhara_fill(&p, 555);
	dhara_ring_push(&ring, &p, K_FOREVER);
}

ZTEST(dhara_ring, test_blocking_pop_wakes)
{
	struct dhara_pkt p;
	int64_t t0 = k_uptime_get();

	k_thread_create(&helper, helper_stack, K_THREAD_STACK_SIZEOF(helper_stack),
			delayed_push, NULL, NULL, NULL, K_PRIO_PREEMPT(5), 0,
			K_NO_WAIT);
	zassert_ok(dhara_ring_pop(&ring, &p, K_FOREVER));
	zassert_equal(p.id, 555);
	zassert_true(k_uptime_get() - t0 >= 30);
	k_thread_join(&helper, K_FOREVER);
}

ZTEST_SUITE(dhara_ring, NULL, setup, before, NULL, NULL);
