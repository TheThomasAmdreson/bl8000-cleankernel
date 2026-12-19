// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 initcall and probe timing. Image +0x9be128..+0x9be5b8
 * and +0x1bead60. 12 chunks, each 80 records of 24 bytes on arm64.
 */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/mt6877-bootprof.h>

#define BOOTPROF_LIMIT		15000000ULL
#define BOOTPROF_CHUNKS		12
#define BOOTPROF_NRECORDS	80

struct boot_event {
	u64 timestamp;
	pid_t pid;
	char *text;
};

static DEFINE_MUTEX(bootprof_lock);
static struct boot_event *chunks[BOOTPROF_CHUNKS];
static unsigned int event_count;
static bool enabled;
static u32 pl_t, lk_t, lk_logo_t;

static void bootprof_log_boot(const char *text)
{
	unsigned int index, slot;
	u64 ns = sched_clock();
	struct boot_event *event;
	unsigned int frac;
	u64 ms = div_u64_rem(ns, NSEC_PER_MSEC, &frac);
	char comm[TASK_COMM_LEN];

	if (!READ_ONCE(enabled))
		return;
	pr_info("BOOTPROF:%10llu.%06u:%s\n", ms, frac, text);
	get_task_comm(comm, current);

	mutex_lock(&bootprof_lock);
	index = event_count / BOOTPROF_NRECORDS;
	slot = event_count % BOOTPROF_NRECORDS;
	if (index >= ARRAY_SIZE(chunks))
		goto out;
	if (!chunks[index]) {
		chunks[index] = kcalloc(BOOTPROF_NRECORDS, sizeof(*event),
					GFP_KERNEL | __GFP_NORETRY | __GFP_NOWARN);
		if (!chunks[index])
			goto out;
	}
	event = &chunks[index][slot];
	event->timestamp = ns;
	event->pid = task_pid_nr(current);
	event->text = kasprintf(GFP_KERNEL | __GFP_NORETRY | __GFP_NOWARN,
				"%s %s", comm, text);
	if (event->text)
		event_count++;
out:
	mutex_unlock(&bootprof_lock);
}

void bootprof_initcall(initcall_t fn, u64 duration)
{
	char text[128];

	if (duration <= BOOTPROF_LIMIT || !fn || !READ_ONCE(enabled))
		return;
	scnprintf(text, sizeof(text), "initcall: %ps %5llu.%06lums",
		  fn, div_u64(duration, NSEC_PER_MSEC),
		  (unsigned long)(duration % NSEC_PER_MSEC));
	bootprof_log_boot(text);
}

void bootprof_probe(u64 duration, struct device *dev, struct device_driver *drv)
{
	char text[128];

	if (duration <= BOOTPROF_LIMIT || !READ_ONCE(enabled))
		return;
	scnprintf(text, sizeof(text), "probe: probe=%ps drv=%s dev=%s %5llu.%06lums",
		  dev->bus->probe ? (void *)dev->bus->probe : (void *)drv->probe,
		  drv->name, dev_name(dev), div_u64(duration, NSEC_PER_MSEC),
		  (unsigned long)(duration % NSEC_PER_MSEC));
	bootprof_log_boot(text);
}

void bootprof_pdev_register(u64 duration, struct platform_device *pdev)
{
	char text[128];

	if (duration <= BOOTPROF_LIMIT || !pdev || !READ_ONCE(enabled))
		return;
	scnprintf(text, sizeof(text), "probe: pdev=%s %5llu.%06lums",
		  pdev->name, div_u64(duration, NSEC_PER_MSEC),
		  (unsigned long)(duration % NSEC_PER_MSEC));
	bootprof_log_boot(text);
}

static int bootprof_show(struct seq_file *seq, void *priv)
{
	unsigned int i;

	seq_printf(seq, "pl_t=%u lk_t=%u lk_logo_t=%u\n", pl_t, lk_t, lk_logo_t);
	mutex_lock(&bootprof_lock);
	for (i = 0; i < event_count; i++) {
		struct boot_event *e = &chunks[i / BOOTPROF_NRECORDS]
					     [i % BOOTPROF_NRECORDS];
		u32 frac;
		u64 ms = div_u64_rem(e->timestamp, NSEC_PER_MSEC, &frac);

		seq_printf(seq, "%10llu.%06u %d %s\n", ms, frac, e->pid, e->text);
	}
	mutex_unlock(&bootprof_lock);
	return 0;
}

static int __init init_bootprof_buf(void)
{
	struct device_node *np;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;
	chunks[0] = kcalloc(BOOTPROF_NRECORDS, sizeof(struct boot_event),
			    GFP_KERNEL);
	if (!chunks[0])
		return -ENOMEM;
	np = of_find_node_by_name(NULL, "bootprof");
	if (np) {
		of_property_read_u32(np, "pl_t", &pl_t);
		of_property_read_u32(np, "lk_t", &lk_t);
		of_property_read_u32(np, "lk_logo_t", &lk_logo_t);
		of_node_put(np);
	}
	WRITE_ONCE(enabled, true);
	bootprof_log_boot("ON");
	return 0;
}
early_initcall(init_bootprof_buf);

static int __init bootprof_create_file(void)
{
	if (!READ_ONCE(enabled))
		return 0;
	if (!proc_create_single("bootprof", 0400, NULL, bootprof_show))
		return -ENOMEM;
	return 0;
}
late_initcall(bootprof_create_file);
