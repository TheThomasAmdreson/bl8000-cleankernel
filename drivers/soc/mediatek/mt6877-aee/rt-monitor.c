// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek RT_Monitor on BL8000. This device is dormant unless a privileged
 * user space process starts its counter. It does not feed AP TOPRGU.
 * Image +0xa22edc..+0xa25798, +0x1bf11b4..+0x1bf1230.
 */
#include <linux/capability.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kthread.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <uapi/linux/sched/types.h>

#include "internal.h"
#include "mrdump.h"

/* The vendor ioctl direction flags do not describe the actual copies. */
#define HANG_KICK	0x8004700aU
#define HANG_SET	0x8008700cU
#define HANG_GET	0x4008700dU
#define HANG_REBOOT	0x00007012U
#define HANG_ADD	0x80107013U
#define HANG_DEL	0x80107014U
#define HANG_TICK	30U
#define HANG_BUFFER	SZ_2M

struct hd_entry {
	struct list_head node;
	char name[TASK_COMM_LEN + 1];
};

static DEFINE_MUTEX(hd_lock);
static LIST_HEAD(hd_names);
static DECLARE_COMPLETION(dump_start);
static DECLARE_COMPLETION(dump_done);

static struct {
	int timeout;
	int count;
	u64 status;
	u64 generation;
	bool enabled;
	bool stopped;
	bool reboot;
	bool first;
	bool watchdog;
	bool system_server;
	char *buffer;
} hd = {
	.timeout = INT_MAX,
	.count = INT_MAX,
};

static bool __init aee_is_enable(void)
{
	struct device_node *np;
	const char *mode;
	bool enabled;

	np = of_find_node_by_path("/chosen");
	if (!np)
		return false;
	enabled = !of_property_read_string(np, "aee,enable", &mode) &&
		(!strncmp(mode, "mini", 4) || !strncmp(mode, "full", 4));
	of_node_put(np);
	return enabled;
}

/* Image +0xa23e0c: all configured process prefixes must be present. */
static bool hd_processes_present(void)
{
	struct hd_entry *entry;
	struct task_struct *p;
	char comm[TASK_COMM_LEN];
	bool found;

	list_for_each_entry(entry, &hd_names, node) {
		found = false;
		rcu_read_lock();
		for_each_process(p) {
			get_task_comm(comm, p);
			if (!strncmp(comm, entry->name, strlen(entry->name))) {
				found = true;
				break;
			}
		}
		rcu_read_unlock();
		if (!found)
			return false;
	}
	return true;
}

static int hd_name_change(const char *name, bool add)
{
	struct hd_entry *entry;

	if (!name[0])
		return -EINVAL;
	list_for_each_entry(entry, &hd_names, node) {
		if (strncmp(entry->name, name, TASK_COMM_LEN))
			continue;
		if (add)
			return -EEXIST;
		list_del(&entry->node);
		kfree(entry);
		return 0;
	}
	if (!add)
		return -ENOENT;
	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry)
		return -ENOMEM;
	strlcpy(entry->name, name, sizeof(entry->name));
	list_add_tail(&entry->node, &hd_names);
	return 0;
}

static void hd_kick(int arg)
{
	u32 periods;

	if (hd.reboot)
		return;
	if (!arg) {
		hd.enabled = false;
		hd.count = hd.timeout;
	} else if (arg > 0) {
		if (arg & BIT(12))
			arg &= GENMASK(11, 0);
		else
			hd.enabled = true;
		periods = DIV_ROUND_UP((u32)arg, HANG_TICK);
		hd.timeout = max_t(u32, periods, 10);
		hd.count = hd.timeout;
	}
	hd.first = false;
	hd.generation++;
}

static long monitor_hang_ioctl(struct file *file, unsigned int cmd,
			       unsigned long arg)
{
	char comm[TASK_COMM_LEN], name[TASK_COMM_LEN + 1] = { 0 };
	void __user *ptr = (void __user *)arg;
	u64 status = 0;
	int ret = 0;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (cmd == HANG_ADD || cmd == HANG_DEL) {
		if (copy_from_user(name, ptr, TASK_COMM_LEN))
			return -EFAULT;
	}
	if (cmd == HANG_SET) {
		get_task_comm(comm, current);
		if (strncmp(comm, "surfaceflinger", 10) &&
		    strncmp(comm, "SWWatchDog", 10))
			return 0;
		if (copy_from_user(&status, ptr, sizeof(status)))
			return -EFAULT;
	}

	mutex_lock(&hd_lock);
	switch (cmd) {
	case HANG_KICK:
		hd_kick((int)arg);
		break;
	case HANG_SET:
		hd.status = status;
		break;
	case HANG_GET:
		status = hd.status;
		break;
	case HANG_REBOOT:
		hd.reboot = true;
		hd.enabled = true;
		hd.timeout = 5;
		hd.count = 5;
		hd.generation++;
		break;
	case HANG_ADD:
	case HANG_DEL:
		ret = hd_name_change(name, cmd == HANG_ADD);
		break;
	default:
		ret = -ENOTTY;
	}
	mutex_unlock(&hd_lock);
	if (cmd == HANG_GET && copy_to_user(ptr, &status, sizeof(status)))
		return -EFAULT;
	return ret;
}

static ssize_t monitor_hang_write(struct file *file, const char __user *buf,
				  size_t len, loff_t *offset)
{
	char ch, comm[TASK_COMM_LEN];

	if (!len)
		return 0;
	if (len != 1)
		return -EINVAL;
	get_task_comm(comm, current);
	if (!capable(CAP_SYS_ADMIN) || strncmp(comm, "init", 4))
		return -EPERM;
	if (get_user(ch, buf))
		return -EFAULT;
	if (ch != '0' && ch != '1')
		return -EINVAL;

	mutex_lock(&hd_lock);
	if (ch == '0') {
		hd.stopped = true;
		hd.enabled = false;
		hd.generation++;
	} else if (hd.stopped) {
		hd.stopped = false;
		hd.enabled = true;
		hd.generation++;
	}
	mutex_unlock(&hd_lock);
	return 1;
}

static ssize_t monitor_hang_read(struct file *file, char __user *buf,
				 size_t len, loff_t *offset)
{
	return 0;
}

static __poll_t monitor_hang_poll(struct file *file, poll_table *wait)
{
	return 0;
}

static const struct file_operations monitor_fops = {
	.read = monitor_hang_read,
	.write = monitor_hang_write,
	.unlocked_ioctl = monitor_hang_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = monitor_hang_ioctl,
#endif
	.poll = monitor_hang_poll,
	.llseek = no_llseek,
};

static struct miscdevice monitor_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "RT_Monitor",
	.fops = &monitor_fops,
	.mode = 0600,
};

static void hd_thread_setup(void)
{
	struct sched_param param = { .sched_priority = 99 };

	if (sched_setscheduler(current, SCHED_FIFO, &param))
		pr_warn("RT_Monitor: FIFO scheduling unavailable\n");
	msleep(120000);
}

static void hd_snapshot(void)
{
	char comm[TASK_COMM_LEN];
	struct task_struct *g, *p;
	size_t used = 0;
	bool watchdog = false, system_server = false;

	rcu_read_lock();
	for_each_process_thread(g, p) {
		get_task_comm(comm, p);
		if (!strcmp(comm, "watchdog"))
			watchdog = true;
		if (!strcmp(comm, "system_server"))
			system_server = true;
		if (used < HANG_BUFFER - 1)
			used += scnprintf(hd.buffer + used, HANG_BUFFER - used,
					  "%d %c %s\n", task_pid_nr(p),
					  task_state_to_char(p), comm);
	}
	rcu_read_unlock();
	WRITE_ONCE(hd.watchdog, watchdog);
	WRITE_ONCE(hd.system_server, system_server);
	pr_err("RT_Monitor: task snapshot %zu bytes, system_server=%d watchdog=%d\n",
	       used, system_server, watchdog);
}

static int hang_detect_dump_thread(void *arg)
{
	hd_thread_setup();
	while (!kthread_should_stop()) {
		wait_for_completion(&dump_start);
		hd_snapshot();
		complete(&dump_done);
	}
	return 0;
}

static int hang_detect_thread(void *arg)
{
	u64 generation;
	unsigned int timeout;
	bool expired;

	hd_thread_setup();
	for (; !kthread_should_stop(); msleep(HANG_TICK * 1000)) {
		mutex_lock(&hd_lock);
		if (!hd.enabled || !hd_processes_present()) {
			mutex_unlock(&hd_lock);
			continue;
		}
		if (hd.count > 0) {
			hd.count--;
			mutex_unlock(&hd_lock);
			continue;
		}
		generation = hd.generation;
		expired = hd.first;
		mutex_unlock(&hd_lock);

		reinit_completion(&dump_done);
		complete(&dump_start);
		if (!wait_for_completion_timeout(&dump_done, 10 * HZ))
			pr_warn("RT_Monitor: task snapshot timed out\n");

		mutex_lock(&hd_lock);
		if (hd.enabled && generation == hd.generation) {
			hd.first = true;
			hd.count--;
			if (expired) {
				timeout = hd.timeout;
				if (READ_ONCE(hd.system_server) &&
				    !READ_ONCE(hd.watchdog) && !hd.reboot)
					timeout = 11;
				mutex_unlock(&hd_lock);
				aee_rr_rec_hang_detect_timeout_count(timeout);
				mt6877_mrdump_fault(MRDUMP_MONITOR, NULL);
				panic("Hang Detect: RT_Monitor timeout");
			}
		}
		mutex_unlock(&hd_lock);
	}
	return 0;
}

static int __init monitor_hang_init(void)
{
	struct task_struct *monitor, *dump;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877") || !aee_is_enable())
		return 0;
	hd.buffer = vzalloc(HANG_BUFFER);
	if (!hd.buffer)
		return -ENOMEM;
	monitor = kthread_create(hang_detect_thread, NULL, "hang_detect");
	if (IS_ERR(monitor)) {
		ret = PTR_ERR(monitor);
		goto free_buffer;
	}
	dump = kthread_create(hang_detect_dump_thread, NULL, "hang_detect1");
	if (IS_ERR(dump)) {
		ret = PTR_ERR(dump);
		goto stop_monitor;
	}
	ret = misc_register(&monitor_misc);
	if (ret) {
		kthread_stop(dump);
		goto stop_monitor;
	}
	wake_up_process(dump);
	wake_up_process(monitor);
	return 0;

stop_monitor:
	kthread_stop(monitor);
free_buffer:
	vfree(hd.buffer);
	return ret;
}
device_initcall(monitor_hang_init);
