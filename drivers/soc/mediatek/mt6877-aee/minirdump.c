// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 MediaTek ELF note directory.
 * Image +0x1bec914..+0x1bed2c4, +0x9cce90 and +0x9cd28c.
 * The directory lives in the preloader reservation, never in normal
 * allocator memory. Only the ranges known to the boot subset are listed.
 */
#include <linux/elf.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/printk.h>
#include <linux/ptrace.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/stacktrace.h>
#include <linux/string.h>
#include <asm/cacheflush.h>
#include <asm/unaligned.h>

#include "mrdump.h"

#define MINI_USED		0x4e00
#define MINI_ELF_PHNUM		60
#define MINI_PSINFO		0x0d60
#define MINI_STATUS		0x0e00
#define MINI_STATUS_COUNT	16
#define MINI_STATUS_BYTES	0x1a0
#define MINI_MISC		0x2800
#define MINI_MISC_COUNT		40
#define MINI_MISC_BYTES		64
#define MINI_TASK		0x4000
#define MINI_TASK_BYTES		0x0e00
#define MINI_TRACE		0x4100
#define MINI_TRACE_BYTES	0x0c00
#define MINI_PC			0x4d00
#define MINI_LR			0x4d08

static bool reserved_by_lk __initdata;
static u8 *mini;

static int __init mini_rdump_reserve_memory(struct reserved_mem *rmem)
{
	/* Marker in the factory __reservedmem_of_table at +0x1cb61b8. */
	if (rmem->base != MT6877_MINI_ADDR || rmem->size != MT6877_MINI_SIZE)
		return -EINVAL;
	reserved_by_lk = true;
	return 0;
}
RESERVEDMEM_OF_DECLARE(bl8000_minirdump, "mediatek,minirdump",
		       mini_rdump_reserve_memory);

static void __init fill_note(u8 *base, const char *name, u32 type,
			     u32 desc_bytes, u32 name_bytes)
{
	put_unaligned_le32(name_bytes, base);
	put_unaligned_le32(desc_bytes, base + 4);
	put_unaligned_le32(type, base + 8);
	strlcpy((char *)base + 12, name, name_bytes);
}

static void __init misc_note(unsigned int pos, const char *name,
			     const void *address, phys_addr_t physical, size_t bytes)
{
	u8 *entry;

	if (pos >= MINI_MISC_COUNT || !address || !physical || !bytes)
		return;
	entry = mini + MINI_MISC + pos * MINI_MISC_BYTES;
	memset(entry, 0, MINI_MISC_BYTES);
	fill_note(entry, name, 0xfff, 0x20, 0x14);
	put_unaligned_le64((unsigned long)address, entry + 0x20);
	put_unaligned_le64(physical, entry + 0x28);
	/* +0x30 is the optional circular-buffer start, unavailable here. */
	put_unaligned_le64(bytes, entry + 0x38);
}

static void __init note_segment(Elf64_Phdr *ph, u32 off, u32 len)
{
	ph->p_type = PT_NOTE;
	ph->p_offset = off;
	ph->p_filesz = len;
}

int __init mt6877_minirdump_init(void __iomem *ctrl, const u8 *symbols,
				  size_t symbols_size)
{
	Elf64_Ehdr *eh;
	Elf64_Phdr *ph;
	unsigned int i;
	char *buffer;

	if (!reserved_by_lk || !mt6877_rr_has_mini_area())
		return -ENODEV;

	BUILD_BUG_ON(sizeof(Elf64_Ehdr) + MINI_ELF_PHNUM * sizeof(Elf64_Phdr)
		     != MINI_PSINFO);
	BUILD_BUG_ON(MINI_STATUS + MINI_STATUS_BYTES * MINI_STATUS_COUNT
		     != MINI_MISC);
	BUILD_BUG_ON(MINI_TASK + MINI_TASK_BYTES != MINI_USED);
	BUILD_BUG_ON(MINI_USED > MT6877_MINI_SIZE);
	mini = memremap(MT6877_MINI_ADDR, MT6877_MINI_SIZE, MEMREMAP_WB);
	if (!mini)
		return -ENOMEM;
	memset(mini, 0, MINI_USED);
	eh = (Elf64_Ehdr *)mini;
	memcpy(eh->e_ident, ELFMAG, SELFMAG);
	eh->e_ident[EI_CLASS] = ELFCLASS64;
	eh->e_ident[EI_DATA] = ELFDATA2LSB;
	eh->e_ident[EI_VERSION] = EV_CURRENT;
	eh->e_type = ET_CORE;
	eh->e_machine = EM_AARCH64;
	eh->e_version = EV_CURRENT;
	eh->e_ehsize = sizeof(*eh);
	eh->e_phoff = sizeof(*eh);
	eh->e_phentsize = sizeof(*ph);
	eh->e_phnum = MINI_ELF_PHNUM;
	ph = (Elf64_Phdr *)(mini + eh->e_phoff);
	note_segment(&ph[0], MINI_PSINFO, MINI_MISC - MINI_PSINFO);
	note_segment(&ph[1], MINI_MISC, MINI_MISC_COUNT * MINI_MISC_BYTES);

	fill_note(mini + MINI_PSINFO, "vmlinux", NT_PRPSINFO, 0x88, 12);
	memcpy(mini + 0xda0, "vmlinux", 7);
	memset(mini + 0xdb0, ' ', 79);
	memcpy(mini + 0xdb0, "vmlinux", 7);
	for (i = 0; i < MINI_STATUS_COUNT; i++) {
		u8 *note = mini + MINI_STATUS + i * MINI_STATUS_BYTES;

		fill_note(note, "NA", NT_PRSTATUS, 0x188, 12);
		put_unaligned_le32(i, note + 0x38);
		put_unaligned_le32(nr_cpu_ids, note + 0x3c);
	}
	for (i = 0; i < MINI_MISC_COUNT; i++)
		fill_note(mini + MINI_MISC + i * MINI_MISC_BYTES, "NA", 0, 0x20, 20);

	misc_note(0, "PROC_CUR_TSK", mini + MINI_TASK,
		  MT6877_MINI_ADDR + MINI_TASK, MINI_TASK_BYTES);
	buffer = log_buf_addr_get();
	if (buffer)
		misc_note(1, "_KERNEL_LOG_", buffer, __pa(buffer), log_buf_len_get());
	misc_note(2, "_VERSION_BR", linux_banner, __pa_symbol(linux_banner),
		  strlen(linux_banner) + 1);
	misc_note(3, "load", (const void __force *)ctrl,
		  MRDUMP_CBLOCK_ADDR, MRDUMP_CBLOCK_SIZE);
	if (symbols && symbols_size) {
		unsigned long addr = (unsigned long)symbols & PAGE_MASK;
		size_t len = PAGE_ALIGN(offset_in_page(symbols) + symbols_size);

		misc_note(4, "load", (const void *)addr,
			  __pa_symbol(addr), len);
	}
	__flush_dcache_area(mini, MINI_USED);
	return 0;
}

/* Image +0x9cd320. The kernel may already be panicking, so do not
 * acquire task_lock or allocate a string to walk the task hierarchy.
 */
static void mini_task_names(char *buf, size_t bytes)
{
	struct task_struct *p = current;
	size_t used = 0;
	unsigned int depth;

	rcu_read_lock();
	for (depth = 0; p && depth < 16 && used < bytes - 1; depth++) {
		struct task_struct *parent;

		used += scnprintf(buf + used, bytes - used, "[%.*s, %d]",
				  TASK_COMM_LEN, p->comm, task_pid_nr(p));
		parent = rcu_dereference(p->real_parent);
		if (!parent || parent == p || task_pid_nr(parent) <= 1)
			break;
		p = parent;
	}
	rcu_read_unlock();
}

void mt6877_minirdump_record(const struct pt_regs *regs)
{
	unsigned long entries[64];
	struct stack_trace trace = {
		.max_entries = ARRAY_SIZE(entries),
		.entries = entries,
		.skip = 4,
	};
	size_t used = 0;
	unsigned int i;

	if (!mini)
		return;
	mini_task_names((char *)mini + MINI_TASK, 96);
	put_unaligned_le64(regs->pc, mini + MINI_PC);
	put_unaligned_le64(regs->regs[30], mini + MINI_LR);
	save_stack_trace(&trace);
	for (i = 0; i < trace.nr_entries; i++) {
		unsigned long pc = entries[i];

		if (!pc || pc == ULONG_MAX)
			break;
		used = ALIGN(used, 8);
		if (used + 17 >= MINI_TRACE_BYTES)
			break;
		used += scnprintf((char *)mini + MINI_TRACE + used, MINI_TRACE_BYTES - used,
				  "[<%px>] %pS\n", (void *)pc, (void *)pc);
	}
	scnprintf((char *)mini + 0x4d24, 0x50, "[<%px>] %pS",
		  (void *)regs->pc, (void *)regs->pc);
	scnprintf((char *)mini + 0x4d74, 0x8c, "[<%px>] %pS",
		  (void *)regs->regs[30], (void *)regs->regs[30]);
	__flush_dcache_area(mini + MINI_TASK, MINI_TASK_BYTES);
}
