// forkwatch: top-k forking processes via a kretprobe on kernel_clone.
// The fixed 64-slot table uses the Space-Saving algorithm (Metwally et al. 2005):
// any process with more than N/64 of all N events is guaranteed to be in the
// table, and its true count lies in [count - err, count].
#include <linux/module.h>
#include <linux/kprobes.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/sched.h>
#include <linux/uaccess.h>

#define NSLOTS 64

struct fw_entry {
	pid_t tgid;
	char comm[TASK_COMM_LEN];
	u64 count, err, fail;
	bool alerted;
};

static struct fw_entry table[NSLOTS];
static u64 total_ok, total_fail, evicted;
static DEFINE_SPINLOCK(fw_lock);

static unsigned int threshold = 1000;
module_param(threshold, uint, 0444);
MODULE_PARM_DESC(threshold, "warn once when one process creates this many children (0 = off)");

static int ret_handler(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	int ret = (int)regs_return_value(regs);	/* kernel_clone returns pid_t (32-bit) */
	struct fw_entry *e = NULL, *min = &table[0];
	unsigned long flags;
	int i;

	spin_lock_irqsave(&fw_lock, flags);
	if (ret > 0) total_ok++; else total_fail++;
	for (i = 0; i < NSLOTS; i++) {
		if (table[i].tgid == current->tgid || table[i].tgid == 0) {
			e = &table[i];
			break;
		}
		if (table[i].count < min->count)
			min = &table[i];
	}
	if (!e) {		/* table full: replace the minimum */
		e = min;
		e->err = e->count;	/* new count overestimates by at most err */
		e->fail = 0;
		e->alerted = false;
		e->tgid = 0;
		evicted++;
	}
	if (e->tgid == 0) {
		e->tgid = current->tgid;
		strscpy(e->comm, current->comm, sizeof(e->comm));
	}
	e->count++;
	if (ret <= 0) e->fail++;
	/* alert on the guaranteed lower bound, so evictions never cause false alarms */
	if (threshold && !e->alerted && e->count - e->err >= threshold) {
		e->alerted = true;
		pr_warn("forkwatch: tgid %d (%s) made at least %llu clone calls\n",
			e->tgid, e->comm, e->count - e->err);
	}
	spin_unlock_irqrestore(&fw_lock, flags);
	return 0;
}

static struct kretprobe fw_probe = {
	.kp.symbol_name = "kernel_clone",
	.handler = ret_handler,
	.maxactive = 64,
};

static int fw_show(struct seq_file *m, void *v)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&fw_lock, flags);
	seq_printf(m, "total_ok %llu total_fail %llu evicted %llu missed %d threshold %u\n",
		   total_ok, total_fail, evicted, fw_probe.nmissed, threshold);
	seq_printf(m, "%-8s %-16s %10s %8s %8s\n", "TGID", "COMM", "COUNT", "ERR", "FAIL");
	for (i = 0; i < NSLOTS && table[i].tgid; i++)
		seq_printf(m, "%-8d %-16s %10llu %8llu %8llu\n", table[i].tgid,
			   table[i].comm, table[i].count, table[i].err, table[i].fail);
	spin_unlock_irqrestore(&fw_lock, flags);
	return 0;
}

static int fw_open(struct inode *inode, struct file *file)
{
	return single_open(file, fw_show, NULL);
}

/* accepted input: "reset" or "threshold N" */
static ssize_t fw_write(struct file *file, const char __user *ubuf,
			size_t len, loff_t *ppos)
{
	char buf[32];
	unsigned int val;
	unsigned long flags;

	if (len == 0 || len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';
	strim(buf);

	if (strcmp(buf, "reset") == 0) {
		spin_lock_irqsave(&fw_lock, flags);
		memset(table, 0, sizeof(table));
		total_ok = total_fail = evicted = 0;
		spin_unlock_irqrestore(&fw_lock, flags);
	} else if (strncmp(buf, "threshold ", 10) == 0) {
		if (kstrtouint(buf + 10, 10, &val))
			return -EINVAL;
		WRITE_ONCE(threshold, val);
	} else {
		return -EINVAL;
	}
	return len;
}

static const struct proc_ops fw_ops = {
	.proc_open = fw_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
	.proc_write = fw_write,
};

static struct proc_dir_entry *fw_proc;

static int __init fw_init(void)
{
	int ret;

	fw_proc = proc_create("forkwatch", 0644, NULL, &fw_ops);
	if (!fw_proc)
		return -ENOMEM;
	ret = register_kretprobe(&fw_probe);
	if (ret < 0) {
		pr_err("forkwatch: register_kretprobe failed: %d\n", ret);
		proc_remove(fw_proc);
		return ret;
	}
	pr_info("forkwatch: loaded, probing %s, threshold %u\n",
		fw_probe.kp.symbol_name, threshold);
	return 0;
}

static void __exit fw_exit(void)
{
	unregister_kretprobe(&fw_probe);
	proc_remove(fw_proc);
	pr_info("forkwatch: unloaded, total_ok %llu total_fail %llu missed %d\n",
		total_ok, total_fail, fw_probe.nmissed);
}

module_init(fw_init);
module_exit(fw_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Natoli Tesgera");
MODULE_DESCRIPTION("Per-process fork/clone accounting via kretprobe on kernel_clone");
