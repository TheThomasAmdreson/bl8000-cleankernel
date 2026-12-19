// SPDX-License-Identifier: GPL-2.0-only
/* SCP shared memory and the LK handoff in the first 16 KiB of TCM. */
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include "scp.h"

#define SCP_SHARED_COMPAT	"mediatek,reserve-memory-scp_share"
#define SCP_IMAGE_COMPAT	"mediatek,SCP-reserved"
#define SCP_LOADER_SIZE		SZ_16K
#define SCP_DRAM_OFFSET		SZ_2M
#define SCP_LOG_SIZE		SZ_1M
#define SCP_LOG_MAGIC		0x504c5402

struct scp_handoff {
	u32 loader;
	u32 loader_size;
	u32 firmware;
	u32 firmware_size;
	u32 dram;
	s32 dram_size;
	u32 backup;
	u32 reserved_1c;
	u32 uart;
	u32 reserved_24;
	u32 control;
	u32 reserved_2c[3];
};

static phys_addr_t shared_start;
static phys_addr_t shared_size;

static int __init scp_reserve_mem_of_init(struct reserved_mem *rmem)
{
	shared_start = rmem->base;
	shared_size = rmem->size;
	return 0;
}
RESERVEDMEM_OF_DECLARE(mt6877_scp_share, SCP_SHARED_COMPAT,
		       scp_reserve_mem_of_init);

/*
 * Require an actual no-map reservation. A physical address from TCM alone
 * must never authorize a mapping or a write. LK adds the second reservation
 * as /reserved-memory/mblock-<n>-SCP-reserved (LK +3e920).
 */
static int scp_lookup_block(const char *compatible, struct scp_block *block)
{
	struct device_node *np;
	struct reserved_mem *rmem;
	int ret = -ENODEV;

	np = of_find_compatible_node(NULL, NULL, compatible);
	if (!np)
		return -ENODEV;
	if (!of_device_is_available(np) || !of_property_read_bool(np, "no-map"))
		goto out;
	rmem = of_reserved_mem_lookup(np);
	if (!rmem || !rmem->base || !rmem->size)
		goto out;
	block->start = rmem->base;
	block->size = rmem->size;
	ret = 0;
out:
	of_node_put(np);
	return ret;
}

static int scp_shared_init(struct mt6877_scp *scp)
{
	struct device_node *np = scp->dev->of_node;
	struct scp_block *shared = &scp->shared;
	struct scp_block *block;
	unsigned long ids = 0;
	const char *key;
	size_t offset = 0;
	u32 id, size;
	int i, count, ret;

	if (of_property_read_string(np, "scp_mem_key", &key) ||
	    strcmp(key, SCP_SHARED_COMPAT))
		return -EINVAL;
	ret = scp_lookup_block(key, shared);
	if (ret)
		return ret;
	if (shared->start != shared_start || shared->size != shared_size ||
	    shared->start < 0x50000000 || shared->start >= 0x90000000 ||
	    shared->size != 0x320000 ||
	    shared->size > 0x90000000 - shared->start ||
	    !IS_ALIGNED(shared->start, SZ_16M) ||
	    !IS_ALIGNED(shared->size, SZ_64K))
		return -ERANGE;

	count = of_property_count_u32_elems(np, "scp_mem_tbl");
	if (count <= 0 || count > 2 * SCP_BLOCKS || count % 2)
		return -EINVAL;
	for (i = 0; i < count; i += 2) {
		if (of_property_read_u32_index(np, "scp_mem_tbl", i, &id) ||
		    of_property_read_u32_index(np, "scp_mem_tbl", i + 1, &size) ||
		    id >= SCP_BLOCKS || (ids & BIT(id)))
			return -EINVAL;
		ids |= BIT(id);
		scp->blocks[id].size = size;
	}

	shared->base = devm_ioremap_wc(scp->dev, shared->start, shared->size);
	if (!shared->base)
		return -ENOMEM;

	/* +8ab1b0 lays blocks out in ID order, without page padding. */
	for (i = 0; i < SCP_BLOCKS; i++) {
		block = &scp->blocks[i];
		if (block->size > shared->size - offset)
			return -ERANGE;
		block->start = shared->start + offset;
		block->base = shared->base + offset;
		offset += block->size;
	}

	block = &scp->blocks[SCP_LOG_BLOCK];
	if (!IS_ALIGNED(block->start, sizeof(u32)) ||
	    block->size <= SCP_LOG_SIZE + 0x20)
		return -ERANGE;

	return 0;
}

static void scp_log_header(struct mt6877_scp *scp)
{
	struct scp_block *block = &scp->blocks[SCP_LOG_BLOCK];

	/* +8aea44 sets up the logger control header even before READY. */
	writel(SCP_LOG_MAGIC, block->base);
	writel(0x18, block->base + 4);
	writel(0, block->base + 8);
	writel(0x18, block->base + 0x0c);
	writel(0x20, block->base + 0x10);
	writel(SCP_LOG_SIZE, block->base + 0x14);
	writel(0, block->base + 0x18);
	writel(0, block->base + 0x1c);
}

static void scp_free_copy(void *data)
{
	vfree(data);
}

static u8 *scp_copy_block(struct device *dev, const void __iomem *src,
			  size_t size)
{
	u8 *copy = vmalloc(size);

	if (!copy)
		return NULL;
	if (devm_add_action_or_reset(dev, scp_free_copy, copy))
		return NULL;
	memcpy_fromio(copy, src, size);
	return copy;
}

static bool scp_equal(const void __iomem *src, const u8 *copy, size_t size)
{
	u8 tmp[256];
	size_t n;

	while (size) {
		n = min(size, sizeof(tmp));
		memcpy_fromio(tmp, src, n);
		if (memcmp(tmp, copy, n))
			return false;
		src += n;
		copy += n;
		size -= n;
	}
	return true;
}

static int scp_image_init(struct mt6877_scp *scp)
{
	struct scp_block *img = &scp->image;
	struct scp_handoff *info;
	unsigned int i;
	u32 *tcm;
	int ret;

	BUILD_BUG_ON(sizeof(struct scp_handoff) != 0x38);

	ret = scp_lookup_block(SCP_IMAGE_COMPAT, img);
	if (ret)
		return ret;
	if (img->size != SZ_4M || !IS_ALIGNED(img->start, SZ_1M) ||
	    img->start < 0x40000000 || img->start > 0xc0000000 - SZ_4M ||
	    (img->start < scp->shared.start + scp->shared.size &&
	     img->start + img->size > scp->shared.start))
		return -ERANGE;

	/*
	 * LK +20640 copies the loader, then patches a header at TCM + 4.
	 * Save precisely this pre-start image, including the LK metadata.
	 */
	tcm = devm_kmalloc(scp->dev, SCP_LOADER_SIZE, GFP_KERNEL);
	if (!tcm)
		return -ENOMEM;
	for (i = 0; i < SCP_LOADER_SIZE / sizeof(*tcm); i++)
		tcm[i] = readl_relaxed(scp->sram + i * sizeof(*tcm));
	scp->loader = (u8 *)tcm;
	info = (struct scp_handoff *)(tcm + 1);
	if (info->loader != img->start || info->loader_size != SCP_LOADER_SIZE ||
	    info->firmware != img->start + SCP_LOADER_SIZE ||
	    !info->firmware_size ||
	    info->firmware_size > scp->tcm_size - SCP_LOADER_SIZE)
		return -EINVAL;

	if (info->dram_size > 0) {
		if (info->dram_size > SZ_1M ||
		    info->dram != img->start + SCP_DRAM_OFFSET ||
		    info->backup != info->dram + ALIGN(info->dram_size, SZ_1K))
			return -EINVAL;
		scp->dram_size = info->dram_size;
	}

	img->base = devm_ioremap_wc(scp->dev, img->start, img->size);
	if (!img->base)
		return -ENOMEM;

	/*
	 * Compare all bytes except LK's stores at TCM +4..+0x1f, +0x24 and
	 * +0x2c (LK +2065a..+2069e). This is a consistency check only.
	 */
	if (!scp_equal(img->base, scp->loader, 4) ||
	    !scp_equal(img->base + 0x20, scp->loader + 0x20, 4) ||
	    !scp_equal(img->base + 0x28, scp->loader + 0x28, 4) ||
	    !scp_equal(img->base + 0x30, scp->loader + 0x30,
		       SCP_LOADER_SIZE - 0x30))
		return -EBADMSG;

	scp->fw_size = info->firmware_size;
	scp->firmware = scp_copy_block(scp->dev, img->base + SCP_LOADER_SIZE,
				       scp->fw_size);
	if (!scp->firmware)
		return -ENOMEM;
	if (scp->dram_size) {
		void __iomem *dram = img->base + SCP_DRAM_OFFSET;

		scp->dram = scp_copy_block(scp->dev, dram, scp->dram_size);
		if (!scp->dram)
			return -ENOMEM;
		if (!scp_equal(dram + ALIGN(scp->dram_size, SZ_1K),
			       scp->dram, scp->dram_size))
			return -EBADMSG;
	}
	return 0;
}

int scp_memory_init(struct mt6877_scp *scp)
{
	int ret;

	ret = scp_shared_init(scp);
	if (ret)
		return ret;
	ret = scp_image_init(scp);
	if (ret)
		return ret;
	scp_log_header(scp);
	return 0;
}

/*
 * Only while both reset lines are asserted. The factory recovery copies
 * loader bytes from DRAM and reapplies 0x38 bytes of saved metadata.
 * Here the pre-start TCM copy already contains both. No external firmware
 * is accepted, and a changed executable in the LK reservation blocks reuse.
 */
int scp_restore_image(struct mt6877_scp *scp)
{
	const u32 *loader = (const u32 *)scp->loader;
	void __iomem *dram = scp->image.base + SCP_DRAM_OFFSET;
	unsigned int i;

	if (!scp_equal(scp->image.base + SCP_LOADER_SIZE,
		       scp->firmware, scp->fw_size))
		return -EBADMSG;
	memset_io(scp->sram, 0, scp->tcm_size);
	for (i = 0; i < SCP_LOADER_SIZE / sizeof(*loader); i++)
		writel_relaxed(loader[i], scp->sram + i * sizeof(*loader));

	if (scp->dram_size) {
		memset_io(dram, 0, ALIGN(scp->dram_size, SZ_1K));
		memcpy_toio(dram, scp->dram, scp->dram_size);
	}
	mb();
	if (scp->dram_size && !scp_equal(dram, scp->dram, scp->dram_size))
		return -EIO;
	for (i = 0; i < SCP_LOADER_SIZE / sizeof(*loader); i++)
		if (readl_relaxed(scp->sram + i * sizeof(*loader)) != loader[i])
			return -EIO;
	return 0;
}
