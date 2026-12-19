// SPDX-License-Identifier: GPL-2.0
/*
 * Blackview BL8000 MRDUMP11 handoff. Image +0x1bec528, +0x1bed2c4,
 * +0x9ccb10, +0x9cd714, +0x9cd92c and +0x9cdcb8.
 *
 * Firmware offsets are independent of compiler and kernel struct padding.
 * Build the fixed-size little-endian record in normal RAM before copying
 * it to the SRAM window supplied by LK.
 */
#include <linux/atomic.h>
#include <linux/crc32.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kdebug.h>
#include <linux/kernel.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/ptrace.h>
#include <linux/sizes.h>
#include <linux/smp.h>
#include <linux/soc/mediatek/mt6877-dbgtop.h>
#include <linux/soc/mediatek/mt6877-mrdump.h>
#include <asm/cacheflush.h>
#include <asm/kexec.h>
#include <asm/sections.h>
#include <asm/sysreg.h>
#include <asm/unaligned.h>

#include "internal.h"
#include "mrdump.h"

#define MRDUMP_SIGNATURE	"MRDUMP11"
#define MRDUMP_ENABLE_COOKIE	0x590d2ba3
#define MRDUMP_DESC_OFFSET	0x08
#define MRDUMP_DESC_BYTES	0xe0
#define MRDUMP_DESC_CRC		0xe8
#define MRDUMP_ENABLE		0xec
#define MRDUMP_MODE		0xf8
#define MRDUMP_MESSAGE		0xfc
#define MRDUMP_MESSAGE_SIZE	0x80
#define MRDUMP_CPU		0x17c

/* Weak at the first vmlinux link, as in kernel/kallsyms.c. */
extern const unsigned long kallsyms_addresses[] __weak;
extern const unsigned long kallsyms_num_syms
	__attribute__((weak, section(".rodata")));
extern const u8 kallsyms_names[] __weak;
extern const unsigned long kallsyms_markers[] __weak;
extern const u8 kallsyms_token_table[] __weak;
extern const u16 kallsyms_token_index[] __weak;

static void __iomem *control;
static atomic_t first_fault = ATOMIC_INIT(0);
static bool reset_pending;

static int __init mrdump_symbols(u8 *header)
{
	const unsigned long start = (unsigned long)kallsyms_addresses;
	const unsigned long offsets[] = {
		start,
		(unsigned long)&kallsyms_num_syms,
		(unsigned long)kallsyms_names,
		(unsigned long)kallsyms_markers,
		(unsigned long)kallsyms_token_table,
		(unsigned long)kallsyms_token_index,
	};
	const unsigned long end = offsets[5] + 256 * sizeof(u16);
	unsigned int i;
	u32 size;

	if (!start || end <= start || end - start > U32_MAX ||
	    start < (unsigned long)_text || end > (unsigned long)_end)
		return -EINVAL;
	for (i = 1; i < ARRAY_SIZE(offsets); i++)
		if (offsets[i] <= offsets[i - 1] || offsets[i] >= end)
			return -EINVAL;

	size = end - start;
	memcpy(header + 0xb8, "KSYM", 4);
	put_unaligned_le32(2, header + 0xbc);
	put_unaligned_le32(crc32_le(0, (const u8 *)start, size), header + 0xc0);
	put_unaligned_le64(__pa_symbol(kallsyms_addresses), header + 0xc4);
	put_unaligned_le32(size, header + 0xcc);
	for (i = 0; i < ARRAY_SIZE(offsets); i++)
		put_unaligned_le32(offsets[i] - start, header + 0xd0 + i * 4);
	return 0;
}

static int __init mrdump_cblock_init(bool full)
{
	u8 header[MRDUMP_CTRL_BYTES] = {};
	int ret;

	BUILD_BUG_ON(sizeof(struct user_pt_regs) != MRDUMP_REGS_BYTES);
	BUILD_BUG_ON(MRDUMP_CTRL_BYTES + MRDUMP_REGS_SLOT * MRDUMP_CPU_LIMIT >
		     MRDUMP_CBLOCK_SIZE);
	if (nr_cpu_ids > MRDUMP_CPU_LIMIT)
		return -E2BIG;

	memcpy(header, MRDUMP_SIGNATURE, 8);
	put_unaligned_le32(nr_cpu_ids, header + 0x08);
	put_unaligned_le64(PAGE_OFFSET, header + 0x10);
	put_unaligned_le64((unsigned long)high_memory, header + 0x18);
	put_unaligned_le64(KIMAGE_VADDR + SZ_512K, header + 0x20);
	put_unaligned_le64(memblock_start_of_DRAM(), header + 0x28);
	put_unaligned_le64(memblock_end_of_DRAM(), header + 0x30);
	put_unaligned_le64((unsigned long)_text, header + 0x38);
	put_unaligned_le64((unsigned long)_etext, header + 0x40);
	put_unaligned_le64((unsigned long)_stext, header + 0x48);
	put_unaligned_le64(kimage_voffset, header + 0x50);
	put_unaligned_le64(VMALLOC_START, header + 0x68);
	put_unaligned_le64(VMALLOC_END, header + 0x70);
	put_unaligned_le64(MODULES_VADDR, header + 0x78);
	put_unaligned_le64(MODULES_END, header + 0x80);
	put_unaligned_le64(PHYS_OFFSET, header + 0x88);
	put_unaligned_le64(__pa_symbol(swapper_pg_dir), header + 0x90);
	put_unaligned_le64((unsigned long)vmemmap, header + 0x98);
	/* Literal written by +0x1bec6e4. Its source-level name is unknown. */
	put_unaligned_le64(0x801c, header + 0xa0);
	put_unaligned_le32(sizeof(struct page), header + 0xa8);
	ret = mrdump_symbols(header);
	if (ret)
		return ret;
	put_unaligned_le32(crc32_le(0, header + MRDUMP_DESC_OFFSET,
				    MRDUMP_DESC_BYTES), header + MRDUMP_DESC_CRC);

	control = ioremap_wc(MRDUMP_CBLOCK_ADDR, MRDUMP_CBLOCK_SIZE);
	if (!control)
		return -ENOMEM;
	memcpy_toio(control, header, sizeof(header));
	wmb();
	ret = mt6877_minirdump_init(control, (const u8 *)kallsyms_addresses,
				     get_unaligned_le32(header + 0xcc));
	if (ret)
		pr_info("mrdump: no validated mini area (%d), keeping SRAM record\n",
			ret);
	if (full)
		writel(MRDUMP_ENABLE_COOKIE, control + MRDUMP_ENABLE);
	mb();
	return 0;
}

static void mrdump_save_control_register(void __iomem *dst)
{
	unsigned long sp;

	asm volatile("mov %0, sp" : "=r" (sp));
	writeq(read_sysreg(sctlr_el1), dst);
	writeq(read_sysreg(tcr_el1), dst + 0x18);
	writeq(read_sysreg(ttbr0_el1), dst + 0x30);
	writeq(read_sysreg(ttbr1_el1), dst + 0x48);
	writeq(read_sysreg(sp_el0), dst + 0x50);
	writeq(sp, dst + 0x58);
}

static const char *mrdump_message(enum mrdump_mode reason)
{
	switch (reason) {
	case MRDUMP_OOPS:
		return "Kernel Oops";
	case MRDUMP_WATCHDOG:
		return "HWT";
	case MRDUMP_MONITOR:
		return "Hang Detect";
	case MRDUMP_PANIC:
	default:
		return "Kernel Panic";
	}
}

void mt6877_mrdump_fault(enum mrdump_mode reason, const struct pt_regs *regs)
{
	struct pt_regs here;
	unsigned int cpu;
	const char *message;
	void __iomem *slot;

	if (!control || atomic_cmpxchg(&first_fault, 0, 1))
		return;

	preempt_disable_notrace();
	cpu = raw_smp_processor_id();
	if (cpu >= nr_cpu_ids || cpu >= MRDUMP_CPU_LIMIT)
		goto out;
	if (!regs) {
		crash_setup_regs(&here, NULL);
		regs = &here;
	}
	if (reason == MRDUMP_MONITOR)
		aee_rr_rec_exp_type(5);
	else if (reason == MRDUMP_WATCHDOG)
		aee_rr_rec_exp_type(1);
	else
		aee_rr_rec_exp_type(2);
	aee_rr_rec_fiq_step(0x40);

	slot = control + MRDUMP_CTRL_BYTES + cpu * MRDUMP_REGS_SLOT;
	memcpy_toio(slot, &regs->user_regs, MRDUMP_REGS_BYTES);
	mrdump_save_control_register(slot + MRDUMP_REGS_BYTES);
	message = mrdump_message(reason);
	memcpy_toio(control + MRDUMP_MESSAGE, message,
		    strnlen(message, MRDUMP_MESSAGE_SIZE - 1) + 1);
	writel(cpu, control + MRDUMP_CPU);
	wmb();
	writel(reason, control + MRDUMP_MODE);
	mt6877_minirdump_record(regs);
	aee_rr_rec_fiq_step(0x41);
	mb();
	smp_store_release(&reset_pending, true);
out:
	preempt_enable_notrace();
}

static int ipanic(struct notifier_block *nb, unsigned long event, void *data)
{
	mt6877_mrdump_fault(MRDUMP_PANIC, NULL);
	return NOTIFY_DONE;
}

static int ipanic_die(struct notifier_block *nb, unsigned long event, void *data)
{
	struct die_args *args = data;

	if (event == DIE_OOPS && args && args->regs && !user_mode(args->regs))
		mt6877_mrdump_fault(MRDUMP_OOPS, args->regs);
	return NOTIFY_DONE;
}

static struct notifier_block panic_nb = { .notifier_call = ipanic };
static struct notifier_block die_nb = { .notifier_call = ipanic_die };

bool mt6877_mrdump_reset_pending(void)
{
	return atomic_read(&panic_cpu) != PANIC_CPU_INVALID &&
		smp_load_acquire(&reset_pending);
}

static int __init mrdump_panic_init(void)
{
	struct device_node *chosen;
	const char *version, *mode, *ddr;
	u32 cells[2];
	bool reserve, full;
	int ret = 0;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;
	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return 0;
	if (of_property_read_string(chosen, "aee,enable", &mode) ||
	    (strncmp(mode, "mini", 4) && strncmp(mode, "full", 4)))
		goto put;
	if (of_property_count_u32_elems(chosen, "mrdump,cblock") != 2 ||
	    of_property_read_u32_array(chosen, "mrdump,cblock", cells, 2) ||
	    cells[0] != MRDUMP_CBLOCK_ADDR || cells[1] != MRDUMP_CBLOCK_SIZE) {
		ret = -EINVAL;
		goto put;
	}

	reserve = !of_property_read_string(chosen, "mrdump,ddr_rsv", &ddr) &&
		!strcmp(ddr, "yes");
	full = reserve && !strcmp(mode, "full") &&
		!of_property_read_string(chosen, "mrdump,lk", &version) &&
		!strcmp(version, MRDUMP_SIGNATURE);
	if (reserve) {
		ret = mtk_dbgtop_dram_reserved(true);
		if (ret) {
			pr_warn("mrdump: no DBGTOP DDR reservation, using mini mode\n");
			full = false;
		}
	}
#ifdef CONFIG_MTK_DFD_INTERNAL_DUMP
	ret = mt6877_dfd_setup();
	if (ret)
		pr_info("mrdump: no DFD handoff (%d)\n", ret);
#endif
	ret = mrdump_cblock_init(full);
	if (ret)
		goto put;
	ret = atomic_notifier_chain_register(&panic_notifier_list, &panic_nb);
	if (ret)
		goto cleanup;
	ret = register_die_notifier(&die_nb);
	if (ret) {
		atomic_notifier_chain_unregister(&panic_notifier_list, &panic_nb);
		goto cleanup;
	}
	goto put;

cleanup:
	writel(0, control + MRDUMP_ENABLE);
	iounmap(control);
	control = NULL;
put:
	of_node_put(chosen);
	return ret;
}
arch_initcall(mrdump_panic_init);
