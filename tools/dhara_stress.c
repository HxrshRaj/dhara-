/*
 * dhara_stress - functional + concurrency test for /dev/dhara.
 *
 *   dhara_stress [-d dev] [-n packets]
 *
 * Phase 1 (single thread): ioctl ABI, -EINVAL on bad lengths, -EAGAIN on
 * O_NONBLOCK empty/full, poll() masks, FIFO order across the wrap point,
 * multi-packet read/write, and a reader that blocks until a writer
 * thread wakes it.
 *
 * Phase 2 (concurrent): 4 writer threads and 2 reader threads, each with
 * its own file descriptor, move N packets (default 100000) through the
 * device. Writers write batches of 1..4 packets (handling short writes);
 * reader 0 uses blocking read(), reader 1 uses poll() + O_NONBLOCK read().
 * Every packet's payload is recomputed from its id and compared byte for
 * byte; a seen[] map catches duplicates; the totals catch losses. The
 * driver's own counters (DHARA_IOC_GET_STATS) must agree.
 *
 * Exit status 0 only if every check passes.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "dhara_common.h"

#define WRITERS 4
#define READERS 2

static const char *dev = DHARA_DEFAULT_PATH;
static unsigned long total = 100000;
static int failures;

#define CHECK(cond, ...)                                              \
	do {                                                          \
		if (cond) {                                           \
			printf("  ok    " __VA_ARGS__);               \
		} else {                                              \
			printf("  FAIL  " __VA_ARGS__);               \
			failures++;                                   \
		}                                                     \
		printf("\n");                                         \
	} while (0)

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int xopen(int flags)
{
	int fd = open(dev, flags);

	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", dev, strerror(errno));
		exit(1);
	}
	return fd;
}

static void get_stats(int fd, struct dhara_stats *s)
{
	if (ioctl(fd, DHARA_IOC_GET_STATS, s) < 0) {
		perror("DHARA_IOC_GET_STATS");
		exit(1);
	}
}

/* ---------------- phase 1 ---------------- */

/* Raw syscalls for the deliberately invalid calls (bad lengths, NULL or
 * unmapped buffers), so glibc's fortify checks don't reject them before
 * they reach the driver. */
static ssize_t raw_read(int fd, void *buf, size_t len)
{
	return syscall(SYS_read, fd, buf, len);
}

static ssize_t raw_write(int fd, const void *buf, size_t len)
{
	return syscall(SYS_write, fd, buf, len);
}

static int wake_fd;
static void *delayed_writer(void *arg)
{
	struct dhara_packet p;

	(void)arg;
	usleep(200 * 1000);
	dhara_fill(&p, 4242);
	if (write(wake_fd, &p, sizeof(p)) != (ssize_t)sizeof(p))
		perror("delayed write");
	return NULL;
}

static void phase1(void)
{
	int fd = xopen(O_RDWR | O_NONBLOCK);
	struct dhara_stats s;
	struct dhara_packet p, *buf;
	struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLOUT };
	__u32 cap = 0;
	ssize_t r;
	int ok;

	printf("phase 1: functional checks on %s\n", dev);

	CHECK(ioctl(fd, DHARA_IOC_GET_CAPACITY, &cap) == 0 && cap > 0,
	      "GET_CAPACITY = %u", cap);
	CHECK(ioctl(fd, DHARA_IOC_RESET) == 0, "RESET");
	get_stats(fd, &s);
	CHECK(s.count == 0 && s.packets_written == 0 && s.capacity == cap,
	      "stats zeroed after reset (count=%u written=%llu)", s.count,
	      (unsigned long long)s.packets_written);
	CHECK(ioctl(fd, _IO(DHARA_IOC_MAGIC, 99)) < 0 && errno == ENOTTY,
	      "unknown ioctl -> ENOTTY");

	r = read(fd, &p, sizeof(p));
	CHECK(r < 0 && errno == EAGAIN, "O_NONBLOCK read on empty -> EAGAIN");
	r = raw_read(fd, &p, sizeof(p) - 1);
	CHECK(r < 0 && errno == EINVAL, "read of %zu bytes -> EINVAL", sizeof(p) - 1);
	r = raw_write(fd, &p, sizeof(p) + 3);
	CHECK(r < 0 && errno == EINVAL, "write of %zu bytes -> EINVAL", sizeof(p) + 3);
	r = raw_read(fd, NULL, sizeof(p));
	CHECK(r < 0 && errno == EAGAIN, "read on empty checks emptiness before the buffer");

	poll(&pfd, 1, 0);
	CHECK(!(pfd.revents & POLLIN) && (pfd.revents & POLLOUT),
	      "poll on empty: POLLOUT only (revents=0x%x)", pfd.revents);

	/* fill with single-packet writes */
	unsigned filled = 0;
	for (unsigned i = 0; i < cap; i++) {
		dhara_fill(&p, i);
		if (write(fd, &p, sizeof(p)) == (ssize_t)sizeof(p))
			filled++;
	}
	CHECK(filled == cap, "filled %u/%u slots", filled, cap);
	dhara_fill(&p, cap);
	r = write(fd, &p, sizeof(p));
	CHECK(r < 0 && errno == EAGAIN, "O_NONBLOCK write on full -> EAGAIN");
	r = raw_write(fd, NULL, sizeof(p));
	CHECK(r < 0 && errno == EAGAIN, "write on full checks fullness before the buffer");
	pfd.revents = 0;
	poll(&pfd, 1, 0);
	CHECK((pfd.revents & POLLIN) && !(pfd.revents & POLLOUT),
	      "poll on full: POLLIN only (revents=0x%x)", pfd.revents);

	/* bad user pointer must not consume anything */
	r = raw_read(fd, (void *)8, sizeof(p));
	CHECK(r < 0 && errno == EFAULT, "read into bad pointer -> EFAULT");
	get_stats(fd, &s);
	CHECK(s.count == cap, "EFAULT consumed nothing (count=%u)", s.count);

	/* drain in one multi-packet read, check FIFO order */
	buf = calloc(cap * 2u, sizeof(*buf));
	r = read(fd, buf, cap * 2u * sizeof(*buf));
	ok = (r == (ssize_t)(cap * sizeof(*buf)));
	for (unsigned i = 0; ok && i < cap; i++)
		ok = (buf[i].id == i) && dhara_verify(&buf[i]);
	CHECK(ok, "bulk read returned %zd bytes, ids 0..%u in order", r, cap - 1);

	/* move head off zero, then push a full ring across the wrap point */
	unsigned shift = cap / 3 + 1;
	for (unsigned i = 0; i < shift; i++) {
		dhara_fill(&p, 1000 + i);
		r = write(fd, &p, sizeof(p));
	}
	for (unsigned i = 0; i < shift; i++)
		r = read(fd, &p, sizeof(p));
	for (unsigned i = 0; i < cap; i++)
		dhara_fill(&buf[i], 5000 + i);
	r = write(fd, buf, cap * sizeof(*buf));
	CHECK(r == (ssize_t)(cap * sizeof(*buf)), "bulk write of %u packets across wrap", cap);
	memset(buf, 0, cap * sizeof(*buf));
	r = read(fd, buf, cap * sizeof(*buf));
	ok = (r == (ssize_t)(cap * sizeof(*buf)));
	for (unsigned i = 0; ok && i < cap; i++)
		ok = (buf[i].id == 5000 + i) && dhara_verify(&buf[i]);
	CHECK(ok, "bulk read across wrap: %u packets in order, payloads intact", cap);
	free(buf);

	/* blocking reader is woken by a writer in another thread */
	int bfd = xopen(O_RDWR);
	pthread_t t;
	wake_fd = bfd;
	double t0 = now_s();
	pthread_create(&t, NULL, delayed_writer, NULL);
	r = read(bfd, &p, sizeof(p));
	double dt = now_s() - t0;
	pthread_join(t, NULL);
	CHECK(r == (ssize_t)sizeof(p) && p.id == 4242 && dt >= 0.15,
	      "blocking read slept %.0f ms until the writer woke it", dt * 1000);
	close(bfd);

	get_stats(fd, &s);
	CHECK(s.packets_written == s.packets_read && s.count == 0,
	      "stats: written=%llu read=%llu count=%u",
	      (unsigned long long)s.packets_written,
	      (unsigned long long)s.packets_read, s.count);
	CHECK(s.read_eagain >= 2 && s.write_eagain >= 2 && s.read_waits >= 1,
	      "stats: read_eagain=%llu write_eagain=%llu read_waits=%llu",
	      (unsigned long long)s.read_eagain,
	      (unsigned long long)s.write_eagain,
	      (unsigned long long)s.read_waits);
	CHECK(s.high_watermark == cap, "stats: high_watermark=%u", s.high_watermark);
	close(fd);
}

/* ---------------- phase 2 ---------------- */

static atomic_ulong next_id;
static atomic_ulong reserved;
static atomic_ulong popped;
static atomic_ulong corrupted;
static atomic_ulong duplicates;
static atomic_ulong short_writes;
static atomic_ulong poll_eagain;
static atomic_uchar *seen;

static void *writer_main(void *arg)
{
	int fd = xopen(O_WRONLY);
	unsigned seed = (unsigned)(uintptr_t)arg * 7919u + 1;
	struct dhara_packet batch[4];

	for (;;) {
		unsigned want = 1 + rand_r(&seed) % 4;
		unsigned long first = atomic_fetch_add(&next_id, want);
		if (first >= total)
			break;
		if (first + want > total)
			want = (unsigned)(total - first);
		for (unsigned i = 0; i < want; i++)
			dhara_fill(&batch[i], first + i);

		size_t off = 0, len = want * sizeof(batch[0]);
		while (off < len) {
			ssize_t r = write(fd, (char *)batch + off, len - off);
			if (r < 0) {
				if (errno == EINTR)
					continue;
				perror("writer");
				exit(1);
			}
			if ((size_t)r < len - off)
				atomic_fetch_add(&short_writes, 1);
			off += (size_t)r;
		}
	}
	close(fd);
	return NULL;
}

static void account(const struct dhara_packet *p)
{
	if (!dhara_verify(p) || p->id >= total) {
		atomic_fetch_add(&corrupted, 1);
	} else if (atomic_exchange(&seen[p->id], 1)) {
		atomic_fetch_add(&duplicates, 1);
	}
	atomic_fetch_add(&popped, 1);
}

static void *reader_main(void *arg)
{
	int use_poll = (int)(uintptr_t)arg;
	int fd = xopen(use_poll ? (O_RDONLY | O_NONBLOCK) : O_RDONLY);
	struct dhara_packet p;

	for (;;) {
		/* reserve one packet so no reader waits for one that never comes */
		if (atomic_fetch_add(&reserved, 1) >= total)
			break;
		for (;;) {
			if (use_poll) {
				struct pollfd pfd = { .fd = fd, .events = POLLIN };
				if (poll(&pfd, 1, 5000) <= 0) {
					fprintf(stderr, "poll timed out\n");
					exit(1);
				}
			}
			ssize_t r = read(fd, &p, sizeof(p));
			if (r == (ssize_t)sizeof(p))
				break;
			if (r < 0 && errno == EAGAIN) {
				/* the other reader won the race for that packet */
				atomic_fetch_add(&poll_eagain, 1);
				continue;
			}
			if (r < 0 && errno == EINTR)
				continue;
			perror("reader");
			exit(1);
		}
		account(&p);
	}
	close(fd);
	return NULL;
}

static void phase2(void)
{
	pthread_t w[WRITERS], r[READERS];
	struct dhara_stats s;
	int fd = xopen(O_RDWR);

	printf("phase 2: %d writers + %d readers, %lu packets\n", WRITERS,
	       READERS, total);
	ioctl(fd, DHARA_IOC_RESET);
	seen = calloc(total, 1);

	double t0 = now_s();
	for (int i = 0; i < READERS; i++)
		pthread_create(&r[i], NULL, reader_main, (void *)(uintptr_t)i);
	for (int i = 0; i < WRITERS; i++)
		pthread_create(&w[i], NULL, writer_main, (void *)(uintptr_t)i);
	for (int i = 0; i < WRITERS; i++)
		pthread_join(w[i], NULL);
	for (int i = 0; i < READERS; i++)
		pthread_join(r[i], NULL);
	double dt = now_s() - t0;

	unsigned long uniq = 0;
	for (unsigned long i = 0; i < total; i++)
		uniq += seen[i];
	unsigned long lost = total - uniq;

	get_stats(fd, &s);
	printf("  packets pushed:   %lu\n", total);
	printf("  packets popped:   %lu\n", (unsigned long)popped);
	printf("  unique ids seen:  %lu\n", uniq);
	printf("  corrupted:        %lu\n", (unsigned long)corrupted);
	printf("  duplicates:       %lu\n", (unsigned long)duplicates);
	printf("  lost:             %lu\n", lost);
	printf("  short writes:     %lu\n", (unsigned long)short_writes);
	printf("  poll/EAGAIN races:%lu\n", (unsigned long)poll_eagain);
	printf("  driver: written=%llu read=%llu write_waits=%llu read_waits=%llu hwm=%u\n",
	       (unsigned long long)s.packets_written,
	       (unsigned long long)s.packets_read,
	       (unsigned long long)s.write_waits,
	       (unsigned long long)s.read_waits, s.high_watermark);
	printf("  elapsed: %.3f s  (%.0f packets/s)\n", dt, total / dt);

	CHECK(popped == total && uniq == total && lost == 0, "0 lost");
	CHECK(corrupted == 0, "0 corrupted");
	CHECK(duplicates == 0, "0 duplicated");
	CHECK(s.packets_written == total && s.packets_read == total && s.count == 0,
	      "driver counters agree");
	free(seen);
	close(fd);
}

int main(int argc, char **argv)
{
	int opt;

	while ((opt = getopt(argc, argv, "d:n:")) != -1) {
		if (opt == 'd')
			dev = optarg;
		else if (opt == 'n')
			total = strtoul(optarg, NULL, 0);
		else {
			fprintf(stderr, "usage: %s [-d dev] [-n packets]\n", argv[0]);
			return 2;
		}
	}
	setvbuf(stdout, NULL, _IOLBF, 0);

	phase1();
	phase2();

	if (failures) {
		printf("DHARA STRESS FAILED (%d checks)\n", failures);
		return 1;
	}
	printf("DHARA STRESS PASSED\n");
	return 0;
}
