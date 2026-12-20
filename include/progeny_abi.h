/* SPDX-License-Identifier: GPL-2.0 OR MIT */
/*
 * Layout of the read-only snapshot page that progeny exports through
 * mmap() on /proc/progeny/snapshot. Shared by the kernel module (C) and the
 * userspace tools (C++), so it uses only fixed-width types.
 *
 * Concurrency: the kernel republishes the snapshot every snap_ms
 * milliseconds under a sequence counter. A reader copies the snapshot and
 * retries if seq was odd (write in progress) or changed while copying.
 */
#ifndef PROGENY_ABI_H
#define PROGENY_ABI_H

#ifdef __KERNEL__
#include <linux/types.h>
typedef u32 pg_u32;
typedef u64 pg_u64;
typedef s32 pg_s32;
#else
#include <stdint.h>
typedef uint32_t pg_u32;
typedef uint64_t pg_u64;
typedef int32_t pg_s32;
#endif

#define PG_MAGIC	0x50524f47u	/* "PROG" */
#define PG_ABI_VERSION	1
#define PG_NTYPES	4		/* fork, vfork, thread, kthread */
#define PG_NB		512		/* latency buckets, 8 per power of two */
#define PG_NSLOTS	64
#define PG_COMM_LEN	16

struct pg_snap_entry {
	pg_s32 id;			/* TGID in procs[], PID in threads[] */
	pg_s32 tgid;
	pg_u64 count, err, fail;
	pg_u32 by_type[PG_NTYPES];
	char comm[PG_COMM_LEN];
};					/* 64 bytes */

struct pg_snapshot {
	pg_u32 seq;			/* odd while the kernel is writing */
	pg_u32 magic;
	pg_u32 version;
	pg_u32 ncpu;
	pg_u32 mode;			/* 0 global table, 1 per-CPU tables */
	pg_u32 nprocs, nthreads;	/* valid entries in procs[] and threads[] */
	pg_u32 pad;
	pg_u64 gen_ns;			/* ktime_get_ns() when published */
	pg_u64 snap_cost_ns;		/* time the kernel spent building it */
	pg_u64 ok[PG_NTYPES], fail[PG_NTYPES];
	pg_u64 missed, evicted;
	pg_u64 handler_ns, handler_calls;
	pg_u64 hist[PG_NTYPES][PG_NB];	/* latency histogram, summed over CPUs */
	struct pg_snap_entry procs[PG_NSLOTS];
	struct pg_snap_entry threads[PG_NSLOTS];
};

/* Lower edge, in ns, of latency bucket b (matches the kernel's bucketing). */
static inline pg_u64 pg_bucket_ns(int b)
{
	if (b < 8)
		return (pg_u64)b;
	return (pg_u64)(8 + (b & 7)) << ((b >> 3) - 3);
}

#endif
