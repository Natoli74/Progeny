// SPDX-License-Identifier: GPL-2.0
/*
 * progeny: process-creation profiler.
 *
 * A kretprobe on kernel_clone() sees every fork, vfork, clone and clone3 that
 * reaches the kernel's process-creation path. For each call progeny records:
 *
 *   - what kind of creation it was (fork, vfork, thread, kernel thread),
 *     taken from the clone flags on entry
 *   - how long kernel_clone() took, in a per-CPU log-linear histogram
 *   - which process made it and which thread inside that process made it,
 *     each tracked in a fixed 64-entry Space-Saving table (Metwally,
 *     Agrawal, El Abbadi, 2005)
 *
 * Memory is fixed at load time and does not grow with the number of
 * processes. Two locking modes exist so they can be benchmarked against
 * each other:
 *
 *   mode=0  one global table pair under one spinlock (the v1 design)
 *   mode=1  one table pair per CPU, each with its own lock; tables are merged
 *           when /proc/progeny/top or /proc/progeny/threads is read
 *
 * Merging keeps the Space-Saving guarantee. For a key absent from a full
 * per-CPU table, that CPU's minimum count is an upper bound on what the key
 * really made there, so it is added to both COUNT and ERR. Summed over CPUs
 * the error stays at most sum(N_cpu / 64) = N / 64, and the true count still
 * lies in [COUNT - ERR, COUNT].
 *
 * Interface (all under /proc/progeny):
 *   stats    totals per creation type, missed, evictions, probe cost, memory
 *   top      processes ranked by creations
 *   threads  threads ranked by creations they made
 *   latency  kernel_clone() latency percentiles per creation type
 *   snapshot mmap()-able, read-only page with all of the above, republished
 *            every snap_ms ms under a sequence counter (layout in
 *            include/progeny_abi.h); readers pay no system call per sample
 *   ctl      write "reset" (root only)
 */
#include <linux/module.h>
#include <linux/kprobes.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/percpu.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/uaccess.h>
#include <linux/ktime.h>
#include <linux/log2.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <linux/mm.h>

#include "../include/progeny_abi.h"

#define NSLOTS		PG_NSLOTS
#define NB		PG_NB

enum pg_type { PG_FORK, PG_VFORK, PG_THREAD, PG_KTHREAD };
static const char *const pg_type_name[PG_NTYPES] = { "fork", "vfork", "thread", "kthread" };

static int mode = 1;
module_param(mode, int, 0444);
MODULE_PARM_DESC(mode, "0 = one global table under one lock, 1 = per-CPU tables merged on read");

static int snap_ms = 100;
module_param(snap_ms, int, 0444);
MODULE_PARM_DESC(snap_ms, "how often the mmap snapshot is republished, in ms (0 = never)");

static int maxactive = 256;
module_param(maxactive, int, 0444);
MODULE_PARM_DESC(maxactive, "kernel_clone() calls that can be in flight at once before returns are missed");

/* One Space-Saving slot. id is a TGID (process table) or PID (thread table). */
struct ss_entry {
	u64 start;		/* start time, so a reused PID is a new key */
	u64 count, err, fail;
	u32 by_type[PG_NTYPES];	/* creations by type since this slot was assigned */
	pid_t id, tgid;
	char comm[TASK_COMM_LEN];
};

struct ss_table {
	struct ss_entry e[NSLOTS];
	u32 used;
	u64 evicted;
};

/* Everything one CPU writes. In mode 0 only the global instance is used. */
struct pg_cpu {
	spinlock_t lock;		/* guards procs and threads */
	struct ss_table procs, threads;
	u64 ok[PG_NTYPES], fail[PG_NTYPES];
	u64 hist[PG_NTYPES][NB];	/* kernel_clone() latency, ns */
	u64 cost_ns, cost_calls;	/* time spent in the return handler */
};

static struct pg_cpu __percpu *pcpu;
static struct pg_cpu *global;		/* mode 0 */

/* Per-call state carried from the entry handler to the return handler. */
struct pg_inst {
	u64 t0;
	u8 type;
};

static inline int lat_bucket(u64 ns)
{
	int l;

	if (ns < 8)
		return ns;
	l = ilog2(ns);
	return min((l << 3) | (int)((ns >> (l - 3)) & 7), NB - 1);
}

/* Lower edge of a bucket, in ns. */
static inline u64 bucket_ns(int b)
{
	int l = b >> 3;

	if (b < 8)
		return b;
	return (u64)(8 + (b & 7)) << (l - 3);
}

static void ss_update(struct ss_table *t, pid_t id, pid_t tgid, u64 start,
		      const char *comm, int type, bool ok)
{
	struct ss_entry *e = NULL, *min = &t->e[0];
	u32 i;

	for (i = 0; i < t->used; i++) {
		if (t->e[i].id == id && t->e[i].start == start) {
			e = &t->e[i];
			break;
		}
		if (t->e[i].count < min->count)
			min = &t->e[i];
	}
	if (!e) {
		if (t->used < NSLOTS) {
			e = &t->e[t->used++];
			memset(e, 0, sizeof(*e));
		} else {	/* replace the minimum; new owner inherits its count */
			e = min;
			e->err = e->count;
			e->fail = 0;
			memset(e->by_type, 0, sizeof(e->by_type));
			t->evicted++;
		}
		e->id = id;
		e->tgid = tgid;
		e->start = start;
		strscpy(e->comm, comm, sizeof(e->comm));
	}
	e->count++;
	e->by_type[type]++;
	if (!ok)
		e->fail++;
}

static int entry_handler(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct kernel_clone_args *args =
		(struct kernel_clone_args *)regs_get_kernel_argument(regs, 0);
	struct pg_inst *in = (struct pg_inst *)ri->data;
	u64 flags = args ? args->flags : 0;

	if (current->flags & PF_KTHREAD)
		in->type = PG_KTHREAD;
	else if (flags & CLONE_THREAD)
		in->type = PG_THREAD;
	else if (flags & CLONE_VFORK)
		in->type = PG_VFORK;
	else
		in->type = PG_FORK;
	in->t0 = ktime_get_ns();
	return 0;
}

static int ret_handler(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct pg_inst *in = (struct pg_inst *)ri->data;
	u64 t1 = ktime_get_ns();
	int ret = (int)regs_return_value(regs);	/* pid_t is 32-bit; see v1 sign bug */
	bool ok = ret > 0;
	int type = in->type;
	struct pg_cpu *c = mode ? this_cpu_ptr(pcpu) : global;
	unsigned long flags;

	/* Lock-free per-CPU counters: preemption is off inside kprobe handlers. */
	this_cpu_inc(pcpu->hist[type][lat_bucket(t1 - in->t0)]);
	if (ok)
		this_cpu_inc(pcpu->ok[type]);
	else
		this_cpu_inc(pcpu->fail[type]);

	spin_lock_irqsave(&c->lock, flags);
	ss_update(&c->procs, current->tgid, current->tgid,
		  current->group_leader->start_time, current->group_leader->comm, type, ok);
	ss_update(&c->threads, current->pid, current->tgid,
		  current->start_time, current->comm, type, ok);
	spin_unlock_irqrestore(&c->lock, flags);

	this_cpu_add(pcpu->cost_ns, ktime_get_ns() - t1);
	this_cpu_inc(pcpu->cost_calls);
	return 0;
}

static struct kretprobe pg_probe = {
	.kp.symbol_name = "kernel_clone",
	.entry_handler = entry_handler,
	.handler = ret_handler,
	.data_size = sizeof(struct pg_inst),
};

/* ---- reading ------------------------------------------------------------ */

/* Merge one table into an output array of up to cap entries (union by key). */
struct merged {
	struct ss_entry *e;
	u32 n, cap;
	u64 total_min;		/* sum of minima of full tables seen so far */
};

static int cmp_count_desc(const void *a, const void *b)
{
	const struct ss_entry *x = a, *y = b;

	return x->count < y->count ? 1 : x->count > y->count ? -1 : 0;
}

/*
 * Build the merged view of one table kind across all sources. Keys absent
 * from a full source table get that table's minimum added to COUNT and ERR.
 */
static int merge_tables(struct merged *m, bool threads)
{
	int cpu, nsrc = mode ? num_possible_cpus() : 1;
	struct ss_table *snap;
	u64 *mins;
	int s, i, j;

	snap = kvmalloc_array(nsrc, sizeof(*snap), GFP_KERNEL);
	mins = kcalloc(nsrc, sizeof(*mins), GFP_KERNEL);
	if (!snap || !mins) {
		kvfree(snap);
		kfree(mins);
		return -ENOMEM;
	}

	/* Copy each source under its own lock, then merge with no locks held. */
	s = 0;
	if (mode) {
		for_each_possible_cpu(cpu) {
			struct pg_cpu *c = per_cpu_ptr(pcpu, cpu);
			unsigned long fl;

			spin_lock_irqsave(&c->lock, fl);
			snap[s++] = threads ? c->threads : c->procs;
			spin_unlock_irqrestore(&c->lock, fl);
		}
	} else {
		unsigned long fl;

		spin_lock_irqsave(&global->lock, fl);
		snap[s++] = threads ? global->threads : global->procs;
		spin_unlock_irqrestore(&global->lock, fl);
	}

	for (s = 0; s < nsrc; s++) {
		struct ss_table *t = &snap[s];

		if (t->used == NSLOTS) {
			u64 mn = t->e[0].count;

			for (i = 1; i < NSLOTS; i++)
				mn = min(mn, t->e[i].count);
			mins[s] = mn;
		}
		for (i = 0; i < t->used; i++) {
			struct ss_entry *src = &t->e[i];

			for (j = 0; j < m->n; j++)
				if (m->e[j].id == src->id && m->e[j].start == src->start)
					break;
			if (j == m->n) {
				m->e[m->n] = *src;
				m->e[m->n].count = 0;
				m->e[m->n].err = 0;
				m->e[m->n].fail = 0;
				memset(m->e[m->n].by_type, 0, sizeof(src->by_type));
				m->n++;
			}
			m->e[j].count += src->count;
			m->e[j].err += src->err;
			m->e[j].fail += src->fail;
			for (int k = 0; k < PG_NTYPES; k++)
				m->e[j].by_type[k] += src->by_type[k];
		}
	}

	/* Upper-bound correction for keys missing from full source tables. */
	for (j = 0; j < m->n; j++) {
		for (s = 0; s < nsrc; s++) {
			struct ss_table *t = &snap[s];
			bool present = false;

			if (!mins[s])
				continue;
			for (i = 0; i < t->used; i++)
				if (t->e[i].id == m->e[j].id && t->e[i].start == m->e[j].start) {
					present = true;
					break;
				}
			if (!present) {
				m->e[j].count += mins[s];
				m->e[j].err += mins[s];
			}
		}
	}

	sort(m->e, m->n, sizeof(m->e[0]), cmp_count_desc, NULL);
	kvfree(snap);
	kfree(mins);
	return 0;
}

static void sum_counters(u64 *ok, u64 *fail, u64 *evicted, u64 *cost_ns, u64 *cost_calls)
{
	int cpu, t;

	memset(ok, 0, sizeof(u64) * PG_NTYPES);
	memset(fail, 0, sizeof(u64) * PG_NTYPES);
	*evicted = *cost_ns = *cost_calls = 0;
	for_each_possible_cpu(cpu) {
		struct pg_cpu *c = per_cpu_ptr(pcpu, cpu);

		for (t = 0; t < PG_NTYPES; t++) {
			ok[t] += READ_ONCE(c->ok[t]);
			fail[t] += READ_ONCE(c->fail[t]);
		}
		*cost_ns += READ_ONCE(c->cost_ns);
		*cost_calls += READ_ONCE(c->cost_calls);
		if (mode)
			*evicted += READ_ONCE(c->procs.evicted);
	}
	if (!mode)
		*evicted = READ_ONCE(global->procs.evicted);
}

static size_t table_bytes(void)
{
	return (size_t)(mode ? num_possible_cpus() : 1) * 2 * sizeof(struct ss_table);
}

static int top_show(struct seq_file *sf, bool threads)
{
	u64 ok[PG_NTYPES], fail[PG_NTYPES], evicted, cns, ccalls, tok = 0, tfail = 0;
	struct merged m = { 0 };
	int nsrc = mode ? num_possible_cpus() : 1, i, t, ret;

	m.cap = nsrc * NSLOTS;
	m.e = kvmalloc_array(m.cap, sizeof(*m.e), GFP_KERNEL);
	if (!m.e)
		return -ENOMEM;
	ret = merge_tables(&m, threads);
	if (ret) {
		kvfree(m.e);
		return ret;
	}
	sum_counters(ok, fail, &evicted, &cns, &ccalls);
	for (t = 0; t < PG_NTYPES; t++) {
		tok += ok[t];
		tfail += fail[t];
	}
	/* First line uses the same keys as v1 so existing tools can parse it. */
	seq_printf(sf, "total_ok %llu total_fail %llu evicted %llu missed %d mode %d table_bytes %zu\n",
		   tok, tfail, evicted, pg_probe.nmissed, mode, table_bytes());
	if (threads)
		seq_printf(sf, "%-8s %-8s %-16s %8s %8s %8s %10s %8s %8s\n", "PID", "TGID", "COMM",
			   "FORK", "VFORK", "THREAD", "COUNT", "ERR", "FAIL");
	else
		seq_printf(sf, "%-8s %-16s %8s %8s %8s %10s %8s %8s\n", "TGID", "COMM",
			   "FORK", "VFORK", "THREAD", "COUNT", "ERR", "FAIL");
	for (i = 0; i < m.n && i < NSLOTS; i++) {
		struct ss_entry *e = &m.e[i];

		if (threads)
			seq_printf(sf, "%-8d %-8d %-16s %8u %8u %8u %10llu %8llu %8llu\n", e->id, e->tgid,
				   e->comm, e->by_type[PG_FORK], e->by_type[PG_VFORK],
				   e->by_type[PG_THREAD], e->count, e->err, e->fail);
		else
			seq_printf(sf, "%-8d %-16s %8u %8u %8u %10llu %8llu %8llu\n", e->id, e->comm,
				   e->by_type[PG_FORK], e->by_type[PG_VFORK],
				   e->by_type[PG_THREAD], e->count, e->err, e->fail);
	}
	kvfree(m.e);
	return 0;
}

static int procs_show(struct seq_file *sf, void *v) { return top_show(sf, false); }
static int threads_show(struct seq_file *sf, void *v) { return top_show(sf, true); }

static int stats_show(struct seq_file *sf, void *v)
{
	u64 ok[PG_NTYPES], fail[PG_NTYPES], evicted, cns, ccalls;
	int t;

	sum_counters(ok, fail, &evicted, &cns, &ccalls);
	seq_printf(sf, "mode %d\ncpus %u\nnslots %d\nmissed %d\nmaxactive %d\nevicted %llu\n",
		   mode, num_possible_cpus(), NSLOTS, pg_probe.nmissed, pg_probe.maxactive, evicted);
	for (t = 0; t < PG_NTYPES; t++)
		seq_printf(sf, "%s_ok %llu\n%s_fail %llu\n", pg_type_name[t], ok[t],
			   pg_type_name[t], fail[t]);
	seq_printf(sf, "handler_calls %llu\nhandler_ns_total %llu\nhandler_ns_avg %llu\n",
		   ccalls, cns, ccalls ? div64_u64(cns, ccalls) : 0);
	seq_printf(sf, "table_bytes %zu\nhist_bytes %zu\n", table_bytes(),
		   (size_t)num_possible_cpus() * sizeof(((struct pg_cpu *)0)->hist));
	return 0;
}

static int latency_show(struct seq_file *sf, void *v)
{
	static const int pm[] = { 500, 900, 990, 999 };	/* per mille */
	u64 *h;
	int cpu, t, b, p;

	h = kcalloc(NB, sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;
	seq_printf(sf, "%-8s %12s %10s %10s %10s %10s\n", "TYPE", "COUNT",
		   "P50_NS", "P90_NS", "P99_NS", "P999_NS");
	for (t = 0; t < PG_NTYPES; t++) {
		u64 n = 0, acc = 0;

		memset(h, 0, NB * sizeof(*h));
		for_each_possible_cpu(cpu)
			for (b = 0; b < NB; b++)
				h[b] += READ_ONCE(per_cpu_ptr(pcpu, cpu)->hist[t][b]);
		for (b = 0; b < NB; b++)
			n += h[b];
		seq_printf(sf, "%-8s %12llu", pg_type_name[t], n);
		for (p = 0, b = 0; p < ARRAY_SIZE(pm); p++) {
			u64 want = n ? div64_u64(n * pm[p] + 999, 1000) : 0;

			while (b < NB && acc + h[b] < want)
				acc += h[b++];
			/* report the bucket's upper edge, so percentiles never understate */
			seq_printf(sf, " %10llu", n ? bucket_ns(min(b + 1, NB - 1)) : 0);
		}
		seq_putc(sf, '\n');
	}
	kfree(h);
	return 0;
}

static void reset_all(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct pg_cpu *c = per_cpu_ptr(pcpu, cpu);
		unsigned long fl;

		spin_lock_irqsave(&c->lock, fl);
		memset(&c->procs, 0, sizeof(c->procs));
		memset(&c->threads, 0, sizeof(c->threads));
		spin_unlock_irqrestore(&c->lock, fl);
		/* counters are written lock-free; a racing increment may survive */
		memset(c->ok, 0, sizeof(c->ok));
		memset(c->fail, 0, sizeof(c->fail));
		memset(c->hist, 0, sizeof(c->hist));
		c->cost_ns = c->cost_calls = 0;
	}
	if (global) {
		unsigned long fl;

		spin_lock_irqsave(&global->lock, fl);
		memset(&global->procs, 0, sizeof(global->procs));
		memset(&global->threads, 0, sizeof(global->threads));
		spin_unlock_irqrestore(&global->lock, fl);
	}
}

static ssize_t ctl_write(struct file *f, const char __user *ubuf, size_t len, loff_t *ppos)
{
	char buf[16];

	if (len == 0 || len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';
	if (strcmp(strim(buf), "reset"))
		return -EINVAL;
	reset_all();
	return len;
}

/* ---- mmap snapshot ------------------------------------------------------ */

static struct pg_snapshot *snap;	/* vmalloc_user: what readers map */
static struct pg_snapshot *stage;	/* built here first, then copied in */
static size_t snap_size;
static struct delayed_work snap_dw;

static void fill_entries(struct pg_snap_entry *dst, const struct merged *m, u32 *n)
{
	u32 i;

	*n = min_t(u32, m->n, NSLOTS);
	for (i = 0; i < *n; i++) {
		const struct ss_entry *e = &m->e[i];

		dst[i].id = e->id;
		dst[i].tgid = e->tgid;
		dst[i].count = e->count;
		dst[i].err = e->err;
		dst[i].fail = e->fail;
		memcpy(dst[i].by_type, e->by_type, sizeof(dst[i].by_type));
		memcpy(dst[i].comm, e->comm, PG_COMM_LEN);
	}
}

static void snap_publish(void)
{
	u64 t0 = ktime_get_ns(), cns, ccalls, evicted;
	int nsrc = mode ? num_possible_cpus() : 1, cpu, t, b;
	struct merged m = { 0 };

	memset(stage, 0, sizeof(*stage));
	stage->magic = PG_MAGIC;
	stage->version = PG_ABI_VERSION;
	stage->ncpu = num_possible_cpus();
	stage->mode = mode;

	m.cap = nsrc * NSLOTS;
	m.e = kvmalloc_array(m.cap, sizeof(*m.e), GFP_KERNEL);
	if (!m.e)
		return;
	if (!merge_tables(&m, false))
		fill_entries(stage->procs, &m, &stage->nprocs);
	m.n = 0;
	if (!merge_tables(&m, true))
		fill_entries(stage->threads, &m, &stage->nthreads);
	kvfree(m.e);

	sum_counters(stage->ok, stage->fail, &evicted, &cns, &ccalls);
	stage->evicted = evicted;
	stage->handler_ns = cns;
	stage->handler_calls = ccalls;
	stage->missed = pg_probe.nmissed;
	for_each_possible_cpu(cpu)
		for (t = 0; t < PG_NTYPES; t++)
			for (b = 0; b < NB; b++)
				stage->hist[t][b] += READ_ONCE(per_cpu_ptr(pcpu, cpu)->hist[t][b]);
	stage->gen_ns = ktime_get_ns();
	stage->snap_cost_ns = stage->gen_ns - t0;

	/* Seqlock-style publish: odd seq means "being written". Only this work
	 * item writes, so no writer lock is needed. */
	WRITE_ONCE(snap->seq, snap->seq + 1);
	smp_wmb();
	memcpy((char *)snap + sizeof(snap->seq), (char *)stage + sizeof(stage->seq),
	       sizeof(*snap) - sizeof(snap->seq));
	smp_wmb();
	WRITE_ONCE(snap->seq, snap->seq + 1);
}

static void snap_work(struct work_struct *w)
{
	snap_publish();
	if (snap_ms > 0)
		schedule_delayed_work(&snap_dw, msecs_to_jiffies(snap_ms));
}

static int snap_mmap(struct file *f, struct vm_area_struct *vma)
{
	if (vma->vm_pgoff || vma->vm_end - vma->vm_start > snap_size)
		return -EINVAL;
	if (vma->vm_flags & VM_WRITE)
		return -EPERM;
	vm_flags_clear(vma, VM_MAYWRITE);
	/* remap_vmalloc_range takes page references, so a mapping that outlives
	 * the module keeps its pages alive until it is unmapped. */
	return remap_vmalloc_range(vma, snap, 0);
}

static const struct proc_ops snap_ops = { .proc_mmap = snap_mmap };

static int procs_open(struct inode *i, struct file *f) { return single_open(f, procs_show, NULL); }
static int threads_open(struct inode *i, struct file *f) { return single_open(f, threads_show, NULL); }
static int stats_open(struct inode *i, struct file *f) { return single_open(f, stats_show, NULL); }
static int latency_open(struct inode *i, struct file *f) { return single_open(f, latency_show, NULL); }

#define RO_OPS(name) static const struct proc_ops name##_ops = { \
	.proc_open = name##_open, .proc_read = seq_read, \
	.proc_lseek = seq_lseek, .proc_release = single_release }
RO_OPS(procs);
RO_OPS(threads);
RO_OPS(stats);
RO_OPS(latency);
static const struct proc_ops ctl_ops = { .proc_write = ctl_write };

static struct proc_dir_entry *pg_dir;

static int __init pg_init(void)
{
	int cpu, ret;

	if (mode != 0 && mode != 1)
		return -EINVAL;
	pcpu = alloc_percpu(struct pg_cpu);
	if (!pcpu)
		return -ENOMEM;
	for_each_possible_cpu(cpu)
		spin_lock_init(&per_cpu_ptr(pcpu, cpu)->lock);
	if (mode == 0) {
		global = kzalloc(sizeof(*global), GFP_KERNEL);
		if (!global) {
			free_percpu(pcpu);
			return -ENOMEM;
		}
		spin_lock_init(&global->lock);
	}

	snap_size = PAGE_ALIGN(sizeof(struct pg_snapshot));
	snap = vmalloc_user(snap_size);
	stage = kvzalloc(sizeof(*stage), GFP_KERNEL);
	if (!snap || !stage) {
		ret = -ENOMEM;
		goto fail;
	}

	pg_dir = proc_mkdir("progeny", NULL);
	if (!pg_dir ||
	    !proc_create("snapshot", 0444, pg_dir, &snap_ops) ||
	    !proc_create("top", 0444, pg_dir, &procs_ops) ||
	    !proc_create("threads", 0444, pg_dir, &threads_ops) ||
	    !proc_create("stats", 0444, pg_dir, &stats_ops) ||
	    !proc_create("latency", 0444, pg_dir, &latency_ops) ||
	    !proc_create("ctl", 0200, pg_dir, &ctl_ops)) {
		ret = -ENOMEM;
		goto fail;
	}

	pg_probe.maxactive = maxactive;
	ret = register_kretprobe(&pg_probe);
	if (ret < 0) {
		pr_err("progeny: register_kretprobe failed: %d\n", ret);
		goto fail;
	}
	INIT_DELAYED_WORK(&snap_dw, snap_work);
	snap_publish();
	if (snap_ms > 0)
		schedule_delayed_work(&snap_dw, msecs_to_jiffies(snap_ms));
	pr_info("progeny: loaded, mode %d (%s), %u cpus, %zu bytes of tables, snapshot every %d ms\n",
		mode, mode ? "per-CPU tables" : "global table", num_possible_cpus(), table_bytes(), snap_ms);
	return 0;
fail:
	proc_remove(pg_dir);
	vfree(snap);
	kvfree(stage);
	kfree(global);
	free_percpu(pcpu);
	return ret;
}

static void __exit pg_exit(void)
{
	unregister_kretprobe(&pg_probe);	/* waits for running handlers */
	cancel_delayed_work_sync(&snap_dw);
	proc_remove(pg_dir);
	pr_info("progeny: unloaded, missed %d\n", pg_probe.nmissed);
	vfree(snap);
	kvfree(stage);
	kfree(global);
	free_percpu(pcpu);
}

module_init(pg_init);
module_exit(pg_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Natoli Tesgera");
MODULE_DESCRIPTION("Process-creation profiler: clone types, latency, top creators in bounded memory");
