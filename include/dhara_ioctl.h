/* SPDX-License-Identifier: GPL-2.0 OR MIT */
/*
 * dhara_ioctl.h - ABI shared between the dhara kernel module
 * (kernel/dhara_drv.c) and its user-space tools (tools/).
 *
 * The device moves fixed-size records, one per ring slot, laid out
 * exactly like packet_t in ringbuffer.h: a 64-bit sequence id followed
 * by a 32-byte payload (40 bytes, no padding). read(2) and write(2)
 * lengths must be a non-zero multiple of DHARA_PACKET_SIZE.
 */
#ifndef DHARA_IOCTL_H
#define DHARA_IOCTL_H

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <sys/ioctl.h>
#include <linux/types.h>
#endif

#define DHARA_PAYLOAD_SIZE 32

struct dhara_packet {
	__u64 id;
	__u8 payload[DHARA_PAYLOAD_SIZE];
};

#define DHARA_PACKET_SIZE ((unsigned int)sizeof(struct dhara_packet))

/* Snapshot of the driver's counters, returned by DHARA_IOC_GET_STATS. */
struct dhara_stats {
	__u64 packets_written;  /* packets accepted by write() */
	__u64 packets_read;     /* packets returned by read() */
	__u64 write_waits;      /* times a writer slept because the ring was full */
	__u64 read_waits;       /* times a reader slept because the ring was empty */
	__u64 write_eagain;     /* O_NONBLOCK writes refused with -EAGAIN */
	__u64 read_eagain;      /* O_NONBLOCK reads refused with -EAGAIN */
	__u32 capacity;         /* ring size in packets */
	__u32 count;            /* packets currently queued */
	__u32 high_watermark;   /* largest count seen since load/reset */
	__u32 open_count;       /* file descriptors currently open */
};

#define DHARA_IOC_MAGIC 'D'

/* Copy the current counters into a struct dhara_stats. */
#define DHARA_IOC_GET_STATS    _IOR(DHARA_IOC_MAGIC, 1, struct dhara_stats)
/* Drop every queued packet and zero all counters (not open_count). */
#define DHARA_IOC_RESET        _IO(DHARA_IOC_MAGIC, 2)
/* Ring capacity in packets, as a __u32. */
#define DHARA_IOC_GET_CAPACITY _IOR(DHARA_IOC_MAGIC, 3, __u32)

#endif /* DHARA_IOCTL_H */
