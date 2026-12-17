/*
 * dhara_ctl - command-line control tool for /dev/dhara.
 *
 *   dhara_ctl [-d dev] stats              print DHARA_IOC_GET_STATS
 *   dhara_ctl [-d dev] capacity           print DHARA_IOC_GET_CAPACITY
 *   dhara_ctl [-d dev] reset              DHARA_IOC_RESET
 *   dhara_ctl [-d dev] write N [FIRST_ID] write N packets (ids FIRST_ID..)
 *   dhara_ctl [-d dev] read N             read N packets, verify payloads
 *
 * write/read open the device with O_NONBLOCK and stop early (reporting
 * how far they got) when the ring is full/empty, so they never hang.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "dhara_common.h"

static void usage(void)
{
	fprintf(stderr,
		"usage: dhara_ctl [-d dev] stats|capacity|reset\n"
		"       dhara_ctl [-d dev] write N [FIRST_ID]\n"
		"       dhara_ctl [-d dev] read N\n");
	exit(2);
}

static int open_dev(const char *path, int flags)
{
	int fd = open(path, flags);

	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		exit(1);
	}
	return fd;
}

static int cmd_stats(int fd)
{
	struct dhara_stats s;

	if (ioctl(fd, DHARA_IOC_GET_STATS, &s) < 0) {
		perror("DHARA_IOC_GET_STATS");
		return 1;
	}
	printf("capacity:        %" PRIu32 "\n", s.capacity);
	printf("count:           %" PRIu32 "\n", s.count);
	printf("high_watermark:  %" PRIu32 "\n", s.high_watermark);
	printf("open_count:      %" PRIu32 "\n", s.open_count);
	printf("packets_written: %llu\n", (unsigned long long)s.packets_written);
	printf("packets_read:    %llu\n", (unsigned long long)s.packets_read);
	printf("write_waits:     %llu\n", (unsigned long long)s.write_waits);
	printf("read_waits:      %llu\n", (unsigned long long)s.read_waits);
	printf("write_eagain:    %llu\n", (unsigned long long)s.write_eagain);
	printf("read_eagain:     %llu\n", (unsigned long long)s.read_eagain);
	return 0;
}

static int cmd_write(int fd, unsigned long n, uint64_t first)
{
	struct dhara_packet p;
	unsigned long done = 0;

	for (; done < n; done++) {
		dhara_fill(&p, first + done);
		ssize_t r = write(fd, &p, sizeof(p));
		if (r < 0) {
			if (errno == EAGAIN) {
				printf("ring full after %lu packets\n", done);
				return 0;
			}
			perror("write");
			return 1;
		}
	}
	printf("wrote %lu packets\n", done);
	return 0;
}

static int cmd_read(int fd, unsigned long n)
{
	struct dhara_packet p;
	unsigned long done = 0, bad = 0;

	for (; done < n; done++) {
		ssize_t r = read(fd, &p, sizeof(p));
		if (r < 0) {
			if (errno == EAGAIN) {
				printf("ring empty after %lu packets\n", done);
				break;
			}
			perror("read");
			return 1;
		}
		if (!dhara_verify(&p))
			bad++;
		printf("id=%llu %s\n", (unsigned long long)p.id,
		       dhara_verify(&p) ? "ok" : "CORRUPT");
	}
	printf("read %lu packets, %lu corrupt\n", done, bad);
	return bad ? 1 : 0;
}

int main(int argc, char **argv)
{
	const char *path = DHARA_DEFAULT_PATH;
	int i = 1;

	if (argc > 2 && strcmp(argv[1], "-d") == 0) {
		path = argv[2];
		i = 3;
	}
	if (i >= argc)
		usage();

	const char *cmd = argv[i];

	if (strcmp(cmd, "stats") == 0)
		return cmd_stats(open_dev(path, O_RDONLY));
	if (strcmp(cmd, "capacity") == 0) {
		__u32 cap;
		if (ioctl(open_dev(path, O_RDONLY), DHARA_IOC_GET_CAPACITY, &cap) < 0) {
			perror("DHARA_IOC_GET_CAPACITY");
			return 1;
		}
		printf("%u\n", cap);
		return 0;
	}
	if (strcmp(cmd, "reset") == 0) {
		if (ioctl(open_dev(path, O_RDWR), DHARA_IOC_RESET) < 0) {
			perror("DHARA_IOC_RESET");
			return 1;
		}
		printf("reset\n");
		return 0;
	}
	if (strcmp(cmd, "write") == 0 && i + 1 < argc) {
		uint64_t first = (i + 2 < argc) ? strtoull(argv[i + 2], NULL, 0) : 0;
		return cmd_write(open_dev(path, O_WRONLY | O_NONBLOCK),
				 strtoul(argv[i + 1], NULL, 0), first);
	}
	if (strcmp(cmd, "read") == 0 && i + 1 < argc)
		return cmd_read(open_dev(path, O_RDONLY | O_NONBLOCK),
				strtoul(argv[i + 1], NULL, 0));
	usage();
	return 2;
}
