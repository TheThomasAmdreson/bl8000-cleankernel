// SPDX-License-Identifier: GPL-2.0
/*
 * Blackview BL8000 MT6877 / MD1. LK +4f770..4f862, +50b30..50b58,
 * +237f0..237fa, +23ae0..23b76 and +2422a..2424a. Kernel +8bc26c,
 * +8bd6d8, +8c8b64 and +1be6e6c. Data structures follow the matching
 * MediaTek GPL ccci_util_lib_fo.c. No host firmware or fallback addresses.
 */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/mt6877-md.h>
#include <linux/vmalloc.h>
#include "ccci_util_lib_main.h"
#include "bl8000-lk.h"

struct lk_info {
	u64 base;
	u32 bytes;
	s32 error;
	u32 version, count, loaded;
	s32 md_error[4];
};

struct lk_tag {
	char name[64];
	u32 at, size, next;
};

struct lk_bank {
	u64 base;
	u32 bytes;
	u8 id, error, type, version;
	u32 reserved, image_size;
};

struct lk_shared {
	u64 base;
	u32 offset, size, md3_off, md3_size, inter_off, inter_size, total;
};

struct lk_nc {
	u32 off, md_off, size, id;
};

struct lk_cache {
	u64 addr;
	u32 off, size, id;
};

struct lk_block {
	u64 addr;
	u32 size;
};

struct lk_md {
	struct lk_bank bank;
	struct md_check_header_v6 check;
	u32 raw_size, nc_count, cache_off, pos_size, phy_size, mtee;
	struct lk_shared shared;
	struct lk_nc nc[3];
	struct lk_cache cache, data[5];
	struct lk_block sib;
	u32 udc[2];
};

static struct lk_md lk __ro_after_init;
static int lk_status __ro_after_init = -EAGAIN;
static const char *lk_stage __ro_after_init = "unread";

int bl8000_lk_status(void)
{
	return lk_status;
}

const char *bl8000_lk_stage(void)
{
	return lk_stage;
}

/* For this LK compatible strings are emitted per mblock at +3eb8e.
 * Never take an address merely because it occurs in an LK record. */
static int __init reservation(const char *name, u64 base, u32 size)
{
	struct device_node *np;
	struct reserved_mem *mem;
	int ret = -ENODEV;

	if (base < 0x40000000ULL || base >= BIT_ULL(36) ||
	    !IS_ALIGNED(base, PAGE_SIZE) || !size || size > BIT_ULL(36) - base)
		return -ERANGE;
	np = of_find_compatible_node(NULL, NULL, name);
	if (!np)
		return -ENODEV;
	mem = of_reserved_mem_lookup(np);
	if (of_device_is_available(np) && mem &&
	    !of_property_read_bool(np, "reusable") &&
	    !of_device_is_compatible(np, "shared-dma-pool") &&
	    mem->base == base && size <= mem->size)
		ret = 0;
	of_node_put(np);
	return ret;
}

/* Same two memory attributes as +8bb980. For a retained reservation
 * demand reserved pages across the ENTIRE mapping, including its end. */
static void __iomem *map_reserved(phys_addr_t base, u32 size)
{
	unsigned long start = PHYS_PFN(base);
	unsigned int count = DIV_ROUND_UP(size, PAGE_SIZE);
	struct page **pages;
	void __iomem *vaddr = NULL;
	unsigned int i;

	if (!IS_ALIGNED(base, PAGE_SIZE) || !size || size > SZ_128M)
		return NULL;
	if (!pfn_valid(start)) {
		for (i = 1; i < count; i++)
			if (pfn_valid(start + i))
				return NULL;
		return ioremap_wc(base, size);
	}

	pages = kvmalloc_array(count, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return NULL;
	for (i = 0; i < count; i++) {
		if (!pfn_valid(start + i))
			goto out;
		pages[i] = pfn_to_page(start + i);
		if (!PageReserved(pages[i]))
			goto out;
	}
	vaddr = (void __iomem *)vmap(pages, count, VM_MAP,
				     pgprot_writecombine(PAGE_KERNEL));
out:
	kvfree(pages);
	return vaddr;
}

static void unmap_reserved(void __iomem *ptr, phys_addr_t base)
{
	if (pfn_valid(PHYS_PFN(base)))
		vunmap((void __force *)ptr);
	else
		iounmap(ptr);
}

void __iomem *ccci_map_phy_addr(phys_addr_t addr, unsigned int size)
{
	if (bl8000_md_hif_permit(MD_SYS1))
		return NULL;
	if ((addr == lk.shared.base && size == lk.shared.size) ||
	    (addr == lk.cache.addr && size == lk.cache.size))
		return map_reserved(addr, size);
	return NULL;
}

void bl8000_lk_unmap(void __iomem *ptr, phys_addr_t base)
{
	if (ptr)
		unmap_reserved(ptr, base);
}

int bl8000_md_bank_permit(phys_addr_t base, u32 size)
{
	if (bl8000_md_hif_permit(MD_SYS1))
		return -EPERM;
	return base == lk.bank.base && size == lk.bank.bytes ? 0 : -ERANGE;
}

static int __init get_info(struct lk_info *info)
{
	struct device_node *np;
	const void *value;
	int len;
	bool found = false;

	value = of_chosen ? of_get_property(of_chosen, "ccci,modem_info_v2",
					    &len) : NULL;
	if (value) {
		if (len != sizeof(*info))
			return -EMSGSIZE;
		memcpy(info, value, sizeof(*info));
		found = true;
	}
	np = of_find_compatible_node(NULL, NULL, "mediatek,mddriver");
	if (!np)
		return -ENODEV;
	value = of_get_property(np, "ccci,modem_info_v2", &len);
	if (value && (len != sizeof(*info) ||
		      (found && memcmp(info, value, sizeof(*info))))) {
		of_node_put(np);
		return -EBADMSG;
	}
	if (value) {
		memcpy(info, value, sizeof(*info));
		found = true;
	}
	of_node_put(np);
	if (!found)
		return -ENODATA;
	if (info->error || info->md_error[0] || !(info->loaded & BIT(0)))
		return -EREMOTEIO;
	if (info->version != 3 || info->bytes > SZ_64K || !info->count ||
	    info->count > info->bytes / sizeof(struct lk_tag))
		return -EBADMSG;
	return reservation("mediatek,ccci_tag_mem", info->base, info->bytes);
}

/* The LK tag writer stores a 76-byte header, data, then aligns to 8.
 * Fixed sizes and a bounded, strictly forward chain also catch an old
 * tag ABI, a truncated DT or the same tag supplied twice. */
static int __init read_tags(struct lk_info *info)
{
	u32 nr = 0;
	struct {
		const char *name;
		void *dest;
		size_t len;
		bool required;
	} tags[] = {
#define TAG(_key, _dst, _required) { _key, &(_dst), sizeof(_dst), _required }
		TAG("hdr_count", nr, true),
		TAG("hdr_tbl_inf", lk.bank, true),
		TAG("md1_chk", lk.check, true),
		TAG("md1img", lk.raw_size, true),
		TAG("smem_layout", lk.shared, true),
		TAG("nc_smem_info_ext_num", lk.nc_count, true),
		TAG("nc_smem_info_ext", lk.nc, true),
		TAG("md1_bank4_cache_info", lk.cache, true),
		TAG("md1_bank4_cache_layout", lk.data, true),
		TAG("md1_smem_cahce_offset", lk.cache_off, false),
		TAG("smem_amms_pos_size", lk.pos_size, false),
		TAG("udc_layout", lk.udc, false),
		TAG("md1_sib_info", lk.sib, false),
		TAG("md1_phy_cap", lk.phy_size, false),
		TAG("mtee_support", lk.mtee, false),
#undef TAG
	};
	unsigned long seen = 0;
	void __iomem *mem;
	u8 *buf;
	u32 off = 0, n, i;
	int err = -EBADMSG;

	BUILD_BUG_ON(sizeof(struct lk_info) != 48);
	BUILD_BUG_ON(sizeof(struct lk_tag) != 76);
	BUILD_BUG_ON(sizeof(struct md_check_header_v6) != 512);
	BUILD_BUG_ON(sizeof(struct lk_shared) != 40);
	BUILD_BUG_ON(sizeof(struct lk_cache) != 24);
	lk.cache_off = SZ_128M;
	buf = kvmalloc(info->bytes, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	mem = map_reserved(info->base, info->bytes);
	if (!mem) {
		kvfree(buf);
		return -ENXIO;
	}
	memcpy_fromio(buf, mem, info->bytes);
	unmap_reserved(mem, info->base);
	for (n = 0; n < info->count; n++) {
		const struct lk_tag *tag = (const struct lk_tag *)(buf + off);

		if (info->bytes - off < sizeof(*tag) ||
		    !memchr(tag->name, 0, sizeof(tag->name)) || !tag->size ||
		    tag->at != off + sizeof(*tag) ||
		    tag->size > info->bytes - tag->at ||
		    tag->next != ALIGN(tag->at + tag->size, 8) ||
		    tag->next > info->bytes)
			goto out;
		for (i = 0; i < ARRAY_SIZE(tags); i++) {
			if (strcmp(tag->name, tags[i].name))
				continue;
			if ((seen & BIT(i)) || tags[i].len != tag->size)
				goto out;
			memcpy(tags[i].dest, buf + tag->at, tag->size);
			seen |= BIT(i);
			break;
		}
		off = tag->next;
	}
	if (off != info->bytes || nr != 1)
		goto out;
	for (i = 0; i < ARRAY_SIZE(tags); i++)
		if (tags[i].required && !(seen & BIT(i))) {
			lk_stage = tags[i].name;
			err = -ENODATA;
			goto out;
		}
	err = 0;
out:
	kvfree(buf);
	return err;
}

static bool separate(u64 a, u32 alen, u64 b, u32 blen)
{
	return a + alen <= b || b + blen <= a;
}

static int __init check_layout(struct lk_info *tags)
{
	static const u8 nc_ids[] __initconst = { 27, 31, 10 };
	static const u8 c_ids[] __initconst = { 22, 32, 1, 28, 24 };
	const struct md_check_header_v6 *h = &lk.check;
	const struct lk_shared *nc = &lk.shared;
	const struct lk_cache *c = &lk.cache;
	struct device_node *dfd;
	u32 enabled;
	unsigned int i, j;
	int ret;

	lk_stage = "header-v6";
	if (lk.bank.error || lk.bank.id != MD_SYS1 || lk.bank.type != 14 ||
	    memcmp(h->check_header, "CHECK_HEADER", 12) || h->header_verno != 6 ||
	    h->size != sizeof(*h) || h->product_ver != RELEASE_VERSION ||
	    h->image_type != lk.bank.type || h->bind_sys_id != 1 ||
	    memcmp(h->platform, "MT6877_S00", sizeof("MT6877_S00")) ||
	    memcmp(h->build_ver, "MOLY.NR15.R3.MP.V151",
		   sizeof("MOLY.NR15.R3.MP.V151")) ||
	    !memchr(h->build_time, 0, sizeof(h->build_time)))
		return -ENOEXEC;

	lk_stage = "bank0";
	/* LK +4eb52, +4eb54..+4eb5a and +4ebb0..+4ebb6: both
	 * lengths are copied from the v6 header, before hdr_tbl_inf. */
	if (h->mem_size != 0x1d300000 || h->mem_size != lk.bank.bytes ||
	    lk.bank.bytes > SZ_512M || !IS_ALIGNED(lk.bank.base, SZ_32M) ||
	    h->md_img_size != 0x20f205c || h->md_img_size != lk.raw_size ||
	    lk.bank.image_size != lk.raw_size ||
	    lk.raw_size > h->mem_size || h->dsp_img_offset != 0x1c9e0000 ||
	    h->dsp_img_size != 0x920000 ||
	    h->dsp_img_size > h->mem_size - h->dsp_img_offset)
		return -ERANGE;
	ret = reservation("mediatek,md_mem_usage", lk.bank.base, lk.bank.bytes);
	if (ret)
		return ret;

	lk_stage = "bank4-nc";
	if (nc->offset || nc->md3_size || nc->inter_size ||
	    nc->size != nc->total || nc->size < SZ_1M || nc->size > SZ_128M ||
	    !IS_ALIGNED(nc->size, PAGE_SIZE) || lk.nc_count != ARRAY_SIZE(lk.nc))
		return -ERANGE;
	ret = reservation("mediatek,ap_md_nc_smem", nc->base, nc->size);
	if (ret)
		return ret;
	/* Shared with the existing CPU crash recorder. +240f2..2411c
	 * selects the size from LK +7dbf8[6..7]. A truncated ID 10
	 * must not move ID 31 or the CCCI runtime over that owner. */
	lk_stage = "dfd";
	dfd = of_find_compatible_node(NULL, NULL, "mediatek,dfd_cache");
	if (!dfd)
		return -ENODEV;
	ret = of_property_read_u32(dfd, "mediatek,enabled", &enabled);
	of_node_put(dfd);
	if (ret || lk.nc[2].size != (enabled ? 0xc00000 : 0xbf000))
		return -ERANGE;
	lk_stage = "bank4-nc";
	/* The v6 supplied with this board has UDC and AMMS POS disabled
	 * (+17c and +184, LK +230ba). Never release memory behind LK. */
	if (lk.pos_size || lk.udc[0] || lk.udc[1])
		return -EOPNOTSUPP;
	for (i = 0; i < ARRAY_SIZE(lk.nc); i++) {
		const struct lk_nc *p = &lk.nc[i];

		if (p->id != nc_ids[i] || p->off != p->md_off ||
		    p->off > nc->size || p->size > nc->size - p->off)
			return -EBADMSG;
		for (j = 0; p->size && j < i; j++)
			if (lk.nc[j].size &&
			    !separate(p->off, p->size, lk.nc[j].off, lk.nc[j].size))
				return -EBADMSG;
	}
	if (lk.nc[0].size || lk.nc[2].off || lk.nc[1].off != lk.nc[2].size ||
	    lk.nc[1].size != SZ_64K ||
	    nc->size - lk.nc[1].off - SZ_64K < SZ_1M)
		return -EBADMSG;

	lk_stage = "bank4-c";
	if (c->id != ARRAY_SIZE(lk.data) || c->off != SZ_128M ||
	    lk.cache_off != c->off || !c->size || c->size > SZ_128M ||
	    !IS_ALIGNED(c->size, PAGE_SIZE))
		return -ERANGE;
	ret = reservation("mediatek,ap_md_c_smem", c->addr, c->size);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(lk.data); i++) {
		const struct lk_cache *p = &lk.data[i];

		if (p->id != c_ids[i] || p->off > c->size ||
		    p->size > c->size - p->off || p->addr != c->addr + p->off)
			return -EBADMSG;
		for (j = 0; p->size && j < i; j++)
			if (lk.data[j].size &&
			    !separate(p->off, p->size, lk.data[j].off, lk.data[j].size))
				return -EBADMSG;
	}
	if (lk.data[3].size || lk.data[2].size < SZ_2M)
		return -EBADMSG;

	lk_stage = "overlap";
	if (!separate(lk.bank.base, lk.bank.bytes, nc->base, nc->size) ||
	    !separate(lk.bank.base, lk.bank.bytes, c->addr, c->size) ||
	    !separate(nc->base, nc->size, c->addr, c->size) ||
	    !separate(tags->base, tags->bytes, lk.bank.base, lk.bank.bytes) ||
	    !separate(tags->base, tags->bytes, nc->base, nc->size) ||
	    !separate(tags->base, tags->bytes, c->addr, c->size))
		return -ERANGE;
	if (lk.sib.size) {
		lk_stage = "sib";
		ret = reservation("mediatek,md1_sib_mem", lk.sib.addr, lk.sib.size);
		if (ret)
			return ret;
		if (!separate(lk.sib.addr, lk.sib.size, tags->base, tags->bytes) ||
		    !separate(lk.sib.addr, lk.sib.size, lk.bank.base, lk.bank.bytes) ||
		    !separate(lk.sib.addr, lk.sib.size, nc->base, nc->size) ||
		    !separate(lk.sib.addr, lk.sib.size, c->addr, c->size))
			return -ERANGE;
	}
	lk_stage = "verified";
	return 0;
}

static int __init bl8000_lk_init(void)
{
	struct lk_info info;
	int ret;

	lk_stage = "modem_info_v2";
	ret = get_info(&info);
	if (!ret) {
		lk_stage = "tag-chain";
		ret = read_tags(&info);
	}
	if (!ret)
		ret = check_layout(&info);
	lk_status = ret;
	if (ret)
		pr_info("bl8000-md: no MD1 handoff at %s (%d)\n", lk_stage, ret);
	/* A missing MD must not interfere with the Alpine/USB boot path. */
	return 0;
}
subsys_initcall(bl8000_lk_init);

unsigned int get_modem_is_enabled(int id)
{
	return id == MD_SYS1 && !lk_status;
}

int modem_run_env_ready(int id)
{
	return get_modem_is_enabled(id);
}

int get_md_img_type(int id)
{
	return get_modem_is_enabled(id) ? lk.bank.type : 0;
}

int ccci_get_md_check_hdr_inf(int id, void *data, char postfix[])
{
	struct ccci_image_info *image = data;
	struct md_check_header_v6 *h = &lk.check;

	if (!get_modem_is_enabled(id) || !image || !postfix)
		return -ENODEV;
	image->address = lk.bank.base;
	image->size = h->md_img_size;
	image->dsp_offset = h->dsp_img_offset;
	image->dsp_size = h->dsp_img_size;
	image->img_info.version = RELEASE_VERSION;
	image->img_info.header_verno = h->header_verno;
	image->img_info.mem_size = h->mem_size;
	image->img_info.md_img_size = image->size;
	/* +1a3e2e0 -> +18d6745. Use the actual name for type 14.
	 * Only the distinct bit map at +1a3edf8 defines supported RATs. */
	image->img_info.image_type = "unlwctg";
	image->img_info.platform = (char *)h->platform;
	image->img_info.product_ver = "Release";
	image->img_info.build_ver = (char *)h->build_ver;
	image->img_info.build_time = (char *)h->build_time;
	/* +8bda74..8bda7c obtains the AP name from ap_plat_info.
	 * The modem build string and timestamp are not AP metadata. */
	image->ap_info.image_type = image->img_info.image_type;
	image->ap_info.platform = "MT6877";
	image->ap_info.md_img_size = image->size;
	image->ap_info.mem_size = lk.bank.bytes;
	scnprintf(postfix, IMG_POSTFIX_LEN, "1_%s_n", image->img_info.image_type);
	return 0;
}

int get_md_resv_mem_info(int id, phys_addr_t *base, unsigned int *size,
			 phys_addr_t *nc, unsigned int *nc_size)
{
	if (!get_modem_is_enabled(id))
		return -ENODEV;
	if (base)
		*base = lk.bank.base;
	if (size)
		*size = lk.bank.bytes;
	if (nc)
		*nc = lk.shared.base;
	if (nc_size)
		*nc_size = lk.shared.size;
	return 0;
}

int get_md_resv_csmem_info(int id, phys_addr_t *base, unsigned int *size)
{
	if (!get_modem_is_enabled(id))
		return -ENODEV;
	if (base)
		*base = lk.cache.addr;
	if (size)
		*size = lk.cache.size;
	return 0;
}

unsigned int get_md_smem_cachable_offset(int id)
{
	return get_modem_is_enabled(id) ? lk.cache_off : 0;
}

int get_nc_smem_region_info(unsigned int id, unsigned int *ap,
			    unsigned int *md, unsigned int *size)
{
	int i;

	for (i = 0; !lk_status && i < ARRAY_SIZE(lk.nc); i++) {
		if (lk.nc[i].id != id)
			continue;
		if (ap)
			*ap = lk.nc[i].off;
		if (md)
			*md = lk.nc[i].md_off;
		if (size)
			*size = lk.nc[i].size;
		return 1;
	}
	return 0;
}

int get_md_cache_region_info(int id, unsigned int *off, unsigned int *size)
{
	int i;

	*off = 0;
	*size = 0;
	for (i = 0; !lk_status && i < ARRAY_SIZE(lk.data); i++) {
		if (lk.data[i].id != id)
			continue;
		*off = lk.data[i].off;
		*size = lk.data[i].size;
		return 0;
	}
	return -ENOENT;
}

int get_md_sib_mem_info(phys_addr_t *base, unsigned int *size)
{
	if (lk_status)
		return lk_status;
	*base = lk.sib.addr;
	*size = lk.sib.size;
	return 0;
}

int get_md_resv_udc_info(int id, unsigned int *nc, unsigned int *cache)
{
	if (!get_modem_is_enabled(id))
		return -ENODEV;
	*nc = lk.udc[0];
	*cache = lk.udc[1];
	return 0;
}

unsigned int get_md_resv_sib_size(int id)
{
	return get_modem_is_enabled(id) ? lk.sib.size : 0;
}

unsigned int get_md_resv_phy_cap_size(int id)
{
	return get_modem_is_enabled(id) ? lk.phy_size : 0;
}

int get_smem_amms_pos_size(int id)
{
	return get_modem_is_enabled(id) ? lk.pos_size : 0;
}

unsigned int get_mtee_is_enabled(void)
{
	return lk.mtee;
}
