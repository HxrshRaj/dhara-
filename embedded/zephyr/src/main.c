/*
 * dhara on Zephyr: two producer threads and a timer ISR feed one ring;
 * two consumer threads drain it and verify every packet.
 *
 *   - producer threads push PKTS_PER_PRODUCER packets each, blocking
 *     (K_FOREVER) when the ring is full;
 *   - a k_timer fires every millisecond; its expiry function runs in
 *     interrupt context and pushes one packet with K_NO_WAIT, retrying on
 *     the next tick if the ring was full (an RX interrupt with nowhere to
 *     put the frame would drop it: we count those as "ISR ring-full");
 *   - consumers reserve a pop up front (as stress_test.c does) so none
 *     waits for a packet that never comes, recompute each payload from
 *     its id, and record it in a seen[] map under a k_mutex;
 *   - for ISR packets we measure ISR -> consumer latency in cycles.
 *
 * Prints "DHARA ZEPHYR PASSED" when 0 lost / corrupted / duplicated.
 */
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>

#include "dhara_ring.h"

#define RING_CAPACITY      16
#define PRODUCERS          2
#define CONSUMERS          2
#define PKTS_PER_PRODUCER  2000
#define THREAD_PKTS        (PRODUCERS * PKTS_PER_PRODUCER)
#define ISR_PKTS           500
#define TOTAL_PKTS         (THREAD_PKTS + ISR_PKTS)
#define STACK_SIZE         1024
#define BENCH_ITERS        10000

static struct dhara_pkt slots[RING_CAPACITY];
static struct dhara_ring ring;

static atomic_t next_thread_id = ATOMIC_INIT(0);
static atomic_t reserved_pops = ATOMIC_INIT(0);

/* consumer-side accounting, shared by both consumers */
K_MUTEX_DEFINE(acct_lock);
static uint8_t seen[TOTAL_PKTS];
static uint32_t popped, corrupted, duplicates, from_isr;
static uint32_t lat_min = UINT32_MAX, lat_max;
static uint64_t lat_sum;

/* ISR state (only touched by the timer ISR, then read after it stops) */
static uint32_t isr_sent, isr_full_retries;
static uint32_t isr_stamp[ISR_PKTS];
K_SEM_DEFINE(isr_done, 0, 1);

K_THREAD_STACK_ARRAY_DEFINE(prod_stacks, PRODUCERS, STACK_SIZE);
K_THREAD_STACK_ARRAY_DEFINE(cons_stacks, CONSUMERS, STACK_SIZE);
static struct k_thread prod_threads[PRODUCERS];
static struct k_thread cons_threads[CONSUMERS];

static void producer(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	struct dhara_pkt p;

	for (;;) {
		atomic_val_t id = atomic_inc(&next_thread_id);
		if (id >= THREAD_PKTS) {
			break;
		}
		dhara_fill(&p, (uint64_t)id);
		(void)dhara_ring_push(&ring, &p, K_FOREVER);
	}
}

static void rx_timer_isr(struct k_timer *t)
{
	struct dhara_pkt p;

	if (isr_sent >= ISR_PKTS) {
		k_timer_stop(t);
		k_sem_give(&isr_done);
		return;
	}
	dhara_fill(&p, THREAD_PKTS + isr_sent);
	isr_stamp[isr_sent] = k_cycle_get_32();
	if (dhara_ring_push(&ring, &p, K_NO_WAIT) == 0) {
		isr_sent++;
	} else {
		isr_full_retries++;
	}
}
K_TIMER_DEFINE(rx_timer, rx_timer_isr, NULL);

static void consumer(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	struct dhara_pkt p;

	for (;;) {
		if (atomic_inc(&reserved_pops) >= TOTAL_PKTS) {
			break;
		}
		if (dhara_ring_pop(&ring, &p, K_FOREVER) != 0) {
			break;
		}
		uint32_t now = k_cycle_get_32();
		bool ok = dhara_verify(&p) && p.id < TOTAL_PKTS;

		k_mutex_lock(&acct_lock, K_FOREVER);
		popped++;
		if (!ok) {
			corrupted++;
		} else if (seen[p.id]) {
			duplicates++;
		} else {
			seen[p.id] = 1;
			if (p.id >= THREAD_PKTS) {
				uint32_t lat = now - isr_stamp[p.id - THREAD_PKTS];
				from_isr++;
				lat_sum += lat;
				lat_min = MIN(lat_min, lat);
				lat_max = MAX(lat_max, lat);
			}
		}
		k_mutex_unlock(&acct_lock);
	}
}

static uint32_t cyc_to_ns(uint64_t cyc)
{
	return (uint32_t)k_cyc_to_ns_floor64(cyc);
}

/* Uncontended cost of one push + one pop from thread context. */
static void bench(void)
{
	struct dhara_pkt p, q;

	dhara_fill(&p, 7);
	uint32_t start = k_cycle_get_32();
	for (int i = 0; i < BENCH_ITERS; i++) {
		dhara_ring_push(&ring, &p, K_NO_WAIT);
		dhara_ring_pop(&ring, &q, K_NO_WAIT);
	}
	uint32_t cyc = k_cycle_get_32() - start;
	printk("bench: %d x (push+pop) uncontended: %u cycles total, %u cycles/pair (%u ns at %u Hz)\n",
	       BENCH_ITERS, cyc, cyc / BENCH_ITERS,
	       cyc_to_ns(cyc / BENCH_ITERS), sys_clock_hw_cycles_per_sec());
}

int main(void)
{
	printk("dhara zephyr port: board %s, ring %d slots of %u bytes\n",
	       CONFIG_BOARD, RING_CAPACITY, (unsigned)sizeof(struct dhara_pkt));

	if (dhara_ring_init(&ring, slots, RING_CAPACITY) != 0) {
		printk("DHARA ZEPHYR FAILED: init\n");
		return 0;
	}
	bench();

	printk("run: %d producer threads x %d + timer ISR x %d, %d consumer threads\n",
	       PRODUCERS, PKTS_PER_PRODUCER, ISR_PKTS, CONSUMERS);

	int64_t t0 = k_uptime_get();
	uint32_t c0 = k_cycle_get_32();

	for (int i = 0; i < CONSUMERS; i++) {
		k_thread_create(&cons_threads[i], cons_stacks[i], STACK_SIZE,
				consumer, NULL, NULL, NULL, K_PRIO_PREEMPT(5), 0,
				K_NO_WAIT);
	}
	for (int i = 0; i < PRODUCERS; i++) {
		k_thread_create(&prod_threads[i], prod_stacks[i], STACK_SIZE,
				producer, NULL, NULL, NULL, K_PRIO_PREEMPT(6), 0,
				K_NO_WAIT);
	}
	k_timer_start(&rx_timer, K_MSEC(1), K_MSEC(1));

	for (int i = 0; i < PRODUCERS; i++) {
		k_thread_join(&prod_threads[i], K_FOREVER);
	}
	k_sem_take(&isr_done, K_FOREVER);
	for (int i = 0; i < CONSUMERS; i++) {
		k_thread_join(&cons_threads[i], K_FOREVER);
	}

	uint32_t cyc = k_cycle_get_32() - c0;
	int64_t ms = k_uptime_get() - t0;
	uint32_t uniq = 0;
	for (int i = 0; i < TOTAL_PKTS; i++) {
		uniq += seen[i];
	}

	printk("packets pushed:   %d (threads %d, ISR %u)\n", TOTAL_PKTS,
	       THREAD_PKTS, isr_sent);
	printk("packets popped:   %u\n", popped);
	printk("unique ids seen:  %u\n", uniq);
	printk("corrupted:        %u\n", corrupted);
	printk("duplicates:       %u\n", duplicates);
	printk("lost:             %u\n", TOTAL_PKTS - uniq);
	printk("ISR ring-full retries: %u\n", isr_full_retries);
	if (from_isr) {
		printk("ISR->consumer latency (cycles): min %u avg %u max %u  (ns: min %u avg %u max %u)\n",
		       lat_min, (uint32_t)(lat_sum / from_isr), lat_max,
		       cyc_to_ns(lat_min), cyc_to_ns(lat_sum / from_isr),
		       cyc_to_ns(lat_max));
	}
	printk("elapsed: %u ms uptime, %u cycles\n", (uint32_t)ms, cyc);

	bool ok = popped == TOTAL_PKTS && uniq == TOTAL_PKTS &&
		  corrupted == 0 && duplicates == 0 && isr_sent == ISR_PKTS;
	printk(ok ? "DHARA ZEPHYR PASSED\n" : "DHARA ZEPHYR FAILED\n");
	return 0;
}
