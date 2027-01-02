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
#include <linux/limits.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/mt6877-emi.h>
#include <linux/soc/mediatek/mt6877-md.h>
#include <linux/string.h>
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
	u8 id;
	s8 error;
	u8 type, zero;
	u32 loaded_bytes, image_size;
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

/*
 * Physical AP ranges and a logical MD span are deliberately separate.
 * A retrieve record never grants access and never asks Linux to free RAM.
 * LK +4ea1c..4ea5a packs the physical start and length as two u64s.
 */
#define LK_PADDING	8
#define LK_MAX_RETRIEVE	(LK_PADDING + 1) /* plus the 512 MiB tail */
#define LK_MAX_PIECES	(LK_MAX_RETRIEVE + 2)
#define LK_MD		"mediatek,md_mem_usage"
#define LK_DRDI		"mediatek,drdi_memory"
#define LK_TAGS		"mediatek,ccci_tag_mem"
#define LK_C		"mediatek,ap_md_c_smem"
#define LK_NC		"mediatek,ap_md_nc_smem"

struct lk_gap {
	u64 base, size;
};

struct lk_piece {
	u32 start, end; /* offset and exclusive end in the original bank */
};

/* LK +238c8..+23912 and +23938..+2397e use a 24-byte stride.
 * Do not use the kernel's older 20-byte _mpu_cfg for these tags.
 */
struct lk_mpu_rule {
	struct mt6877_md_emi_rule region;
	u32 related;
};

static struct lk_mpu_rule mpu_rules[10] __initdata;
static u32 mpu_count __initdata;
static bool mpu_invalid __initdata;
static struct mt6877_md_emi_bank md_emi __ro_after_init;

struct lk_md {
	struct lk_bank bank;
	struct md_check_header_v6 check;
	u32 raw_size, nc_count, cache_off, pos_size, phy_size, mtee;
	struct lk_shared shared;
	struct lk_nc nc[3];
	struct lk_cache cache, data[5];
	struct lk_block sib, ccb;
	u32 gear;
	bool have_gear, have_ccb;
	u32 udc[2];
	u32 retrieve_num, free_in_kernel, retrieve_mask;
	struct lk_gap retrieve[LK_MAX_RETRIEVE];
	struct lk_piece piece[LK_MAX_PIECES];
	unsigned int pieces;
	struct lk_piece drdi;
};

static struct lk_md lk __ro_after_init;
static int lk_status __ro_after_init = -EAGAIN;
static bool eea_slot_pack __ro_after_init;
static int dpmaif_status __ro_after_init = -EAGAIN;
static const char *lk_stage __ro_after_init = "unread";
static char lk_failure[48] __ro_after_init;
static struct bl8000_lk_report report __ro_after_init = {
	.header = "unread", .bank = "unread", .slots = "unread",
	.dpmaif = "unread", .nc = "unread", .cache = "unread",
};

int bl8000_lk_status(void)
{
	return lk_status;
}

/* This identifies the validated EEA MD1 handoff. It is not a version
 * measurement of the secure monitor or a substitute for EMI checks.
 */
bool bl8000_lk_eea_md1(void)
{
	return !lk_status && !strcmp((const char *)lk.check.build_ver,
				    "MOLY.NR15.R3.MP.V155.P4") &&
	       !memcmp(lk.check.build_time, "2025/05/10", 10);
}

int bl8000_lk_dpmaif_status(void)
{
	return lk_status ?: dpmaif_status;
}

const struct bl8000_lk_report *bl8000_lk_report(void)
{
	return &report;
}

const char *bl8000_lk_stage(void)
{
	return lk_stage;
}

static int __init reject(const char **field, const char *reason, int err)
{
	*field = reason;
	return err;
}

static bool __init separate(u64 a, u64 alen, u64 b, u64 blen)
{
	return !alen || !blen || (a < b ? b - a >= alen : a - b >= blen);
}

static bool __init ap_span(u64 base, u64 size)
{
	return base >= 0x40000000ULL && base < BIT_ULL(36) && size &&
		size <= BIT_ULL(36) - base && IS_ALIGNED(base, PAGE_SIZE) &&
		IS_ALIGNED(size, PAGE_SIZE);
}

/*
 * of_reserved_mem_lookup() in 4.19 matches a basename, not an address.
 * Use only direct, enabled, static children of /reserved-memory. Require
 * the same address and length from the live reg and early OF ownership.
 * LK +3e9e6..3eb8e writes one 2+2 cell reg for each mblock.
 */
static int __init mblock(struct device_node *np, bool nomap,
			 u64 *base, u64 *size)
{
	struct reserved_mem *mem = of_reserved_mem_lookup(np);
	const __be32 *reg;
	int len;

	if (!mem || !of_device_is_available(np))
		return -ENODEV;
	reg = of_get_property(np, "reg", &len);
	if (!reg || len != 4 * sizeof(*reg) || of_n_addr_cells(np) != 2 ||
	    of_n_size_cells(np) != 2 ||
	    of_property_count_strings(np, "compatible") != 1)
		return -EBADMSG;
	*base = of_read_number(reg, 2);
	*size = of_read_number(reg + 2, 2);
	if (!ap_span(*base, *size) || mem->base != *base || mem->size != *size)
		return -ERANGE;
	if (mem->ops || of_property_read_bool(np, "reusable") ||
	    of_property_read_bool(np, "linux,cma-default") ||
	    of_property_read_bool(np, "linux,dma-default") ||
	    of_device_is_compatible(np, "shared-dma-pool") ||
	    of_property_read_bool(np, "no-map") != nomap)
		return -EPERM;
	return 0;
}

/* Unrelated reservations may have multiple reg tuples or be dynamic. */
static int __init exclusive(struct device_node *np, u64 base, u64 size)
{
	const __be32 *reg;
	struct reserved_mem *mem;
	int len;

	reg = of_get_property(np, "reg", &len);
	if (!reg) {
		mem = of_reserved_mem_lookup(np);
		return !mem || separate(base, size, mem->base, mem->size) ?
			0 : -EBUSY;
	}
	if (len % (4 * sizeof(*reg)) || of_n_addr_cells(np) != 2 ||
	    of_n_size_cells(np) != 2)
		return -EBADMSG;
	for (; len; reg += 4, len -= 4 * sizeof(*reg))
		if (!separate(base, size, of_read_number(reg, 2),
			      of_read_number(reg + 2, 2)))
			return -EBUSY;
	return 0;
}

/* Single-owner ranges only. The tag allocation is 64 KiB at LK +4f770.
 * Refuse an apparent tag buffer inside even a gap in the MD envelope,
 * before the sole LK metadata read. No bank0 mapping is made here.
 */
static int __init reservation(const char *name, u64 base, u32 size)
{
	struct device_node *parent, *np;
	u64 start, bytes, first = U64_MAX, last = 0;
	bool tags = !strcmp(name, LK_TAGS), found = false;
	int ret = 0;

	if (!ap_span(base, size))
		return -ERANGE;
	parent = of_find_node_by_path("/reserved-memory");
	if (!parent)
		return -ENODEV;
	for_each_available_child_of_node(parent, np) {
		if (of_device_is_compatible(np, name)) {
			ret = mblock(np, true, &start, &bytes);
			if (ret)
				break;
			if (found || start != base || bytes != size) {
				ret = -ERANGE;
				break;
			}
			found = true;
			continue;
		}
		ret = exclusive(np, base, size);
		if (ret)
			break;
		if (tags && of_device_is_compatible(np, LK_MD)) {
			ret = mblock(np, true, &start, &bytes);
			if (ret)
				break;
			first = min(first, start);
			last = max(last, start + bytes);
		}
	}
	of_node_put(np);
	of_node_put(parent);
	if (ret)
		return ret;
	if (!found || (tags && !last))
		return -ENODEV;
	if (tags && !separate(base, size, first,
			      max_t(u64, last - first, SZ_512M)))
		return -EBUSY;
	return 0;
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
	if (lk_status || bl8000_md_hif_permit(MD_SYS1))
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

static DEFINE_MUTEX(dma_check_lock);
static const char *dma_result = "unread";
static int dma_error;

int bl8000_lk_dma_result(const char **detail)
{
	int ret;

	mutex_lock(&dma_check_lock);
	*detail = dma_result;
	ret = dma_error;
	mutex_unlock(&dma_check_lock);
	return ret;
}

/* LK EEA +b1dc0 supplies both slot names. Match whole, unique words,
 * never a substring or one copy of a conflicting pair. The third word is
 * a build receipt from the checked RAM boot header, not a BL31 quote.
 */
static bool __init eea_slot_args(const char *args)
{
	static const char *const keys[] = {
		"androidboot.slot_suffix=", "androidboot.slot=", "bl8000.md1fw=",
	};
	static const char *const values[] = { "_a", "a", "eea-a-v09" };
	const char *p = args;
	unsigned int seen = 0, i;

	if (!p)
		return false;
	while (*p) {
		size_t n;

		p += strspn(p, " \t\r\n");
		n = strcspn(p, " \t\r\n");
		if (!n)
			break;
		if (n == 2 && !memcmp(p, "--", 2))
			break;
		for (i = 0; i < ARRAY_SIZE(keys); i++) {
			size_t key = strlen(keys[i]);

			if (n < key || memcmp(p, keys[i], key))
				continue;
			if ((seen & BIT(i)) || n - key != strlen(values[i]) ||
			    memcmp(p + key, values[i], n - key))
				return false;
			seen |= BIT(i);
		}
		p += n;
	}
	return seen == GENMASK(2, 0);
}

bool bl8000_lk_eea_pack(void)
{
	return IS_ENABLED(CONFIG_BL8000_NVDATA_RO) && eea_slot_pack &&
	       bl8000_lk_eea_md1();
}

/* A separate mode trusts the stock boot chain only for the unobservable
 * lock flags. The verifier always checks actual access rights, all eight
 * MD owners, returned pages, both AP SET receipts and both READ passes.
 * Preserve the distinction in the terminal result. An absent/mixed
 * receipt, revoked grant or failed READ can never become a success.
 */
static int md_dma_verdict(bool requested, bool matched, int error,
			  const char **detail)
{
	if (requested && !matched) {
		*detail = "eea-profile";
		return -EPERM;
	}
	if (!error)
		return *detail && !strcmp(*detail, "ok") ? 0 : -ENODATA;
	if (requested && error == -EOPNOTSUPP && *detail &&
	    !strcmp(*detail, "emi-swlock-shape")) {
		*detail = "eea-visible";
		return 0;
	}
	return error;
}

/* A dry check never grants access. A caller obtaining the base already
 * owns a data session and must pass the same live check on each use.
 * Only the fixed DPMAIF selectors consume this address. No CPU mapping.
 */
static int md_check_bank(phys_addr_t *base, const char **observed, bool trust_eea)
{
	const char *detail = "lk";
	int ret;

	if (base && !bl8000_md_data_enabled())
		return -EPERM;
	mutex_lock(&dma_check_lock);
	ret = bl8000_lk_dpmaif_status();
	if (!ret) {
		bool matched = bl8000_lk_eea_pack();

		if (!trust_eea || matched)
			ret = mt6877_emi_verify_md(&md_emi, &detail);
		ret = md_dma_verdict(trust_eea, matched, ret, &detail);
	} else if (!lk_status) {
		detail = report.dpmaif;
	}
	if (!ret && base) {
		if (!bl8000_md_data_enabled()) {
			detail = "revoked";
			ret = -ECANCELED;
		} else {
			*base = md_emi.base;
		}
	}
	dma_result = detail;
	dma_error = ret;
	if (observed)
		*observed = detail;
	mutex_unlock(&dma_check_lock);
	return ret;
}

int bl8000_md_verified_remap(phys_addr_t *base)
{
	return md_check_bank(base, NULL, base && bl8000_md_eea_session());
}

int bl8000_lk_check_eea_dma(void)
{
	/* No address is returned by this preflight. */
	return md_check_bank(NULL, NULL, true);
}

/* The one-shot CCIF transport has no DPMAIF remap. Require a fresh,
 * consistent read of all visible rules regardless of what the shell
 * did beforehand. A generic -EOPNOTSUPP (e.g. emi-off) is not enough.
 * Never translate the saved DMA verdict or return a bank address here.
 */
static int ccif_probe_result(int err, const char *detail)
{
	if (!err)
		return detail && !strcmp(detail, "ok") ? 0 : -ENODATA;
	if (err == -EOPNOTSUPP && detail && !strcmp(detail, "emi-swlock-shape"))
		return 0;
	return err;
}

int bl8000_lk_ccif_probe_check(void)
{
	const char *detail = NULL;
	int ret = md_check_bank(NULL, &detail, false);

	return ccif_probe_result(ret, detail);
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
	if (info->loaded != BIT(0))
		return -EOPNOTSUPP;
	if (info->version != 3 || info->bytes > SZ_64K || !info->count ||
	    info->count > info->bytes / sizeof(struct lk_tag))
		return -EBADMSG;
	lk_stage = "tag-owner";
	return reservation(LK_TAGS, info->base, SZ_64K);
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
		TAG("ccb_info", lk.ccb, false),
		TAG("ccb_gear_id", lk.gear, false),
		TAG("retrieve_num", lk.retrieve_num, false),
		TAG("free_in_kernel", lk.free_in_kernel, false),
		TAG("md_mpu_inf", mpu_rules, false),
		TAG("md_mpu_num", mpu_count, false),
#undef TAG
	};
	unsigned long seen = 0;
	void __iomem *mem;
	u8 *buf;
	u32 off = 0, n, i;
	int err = -EBADMSG;

	BUILD_BUG_ON(ARRAY_SIZE(tags) > BITS_PER_LONG);
	BUILD_BUG_ON(sizeof(struct lk_info) != 48);
	BUILD_BUG_ON(sizeof(struct lk_bank) != 24);
	BUILD_BUG_ON(offsetof(struct lk_bank, loaded_bytes) != 0x10);
	BUILD_BUG_ON(offsetof(struct lk_bank, image_size) != 0x14);
	BUILD_BUG_ON(sizeof(struct lk_gap) != 16);
	BUILD_BUG_ON(sizeof(struct lk_mpu_rule) != 24);
	BUILD_BUG_ON(offsetof(struct lk_mpu_rule, related) != 20);
	BUILD_BUG_ON(sizeof(struct lk_block) != 16);
	BUILD_BUG_ON(offsetof(struct md_check_header_v6, drdi_offset) != 0x16c);
	BUILD_BUG_ON(offsetof(struct md_check_header_v6, nv_cache_size) != 0x18c);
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
		/* LK +4ea26..4ea4e exports one tuple before reclaim.
		 * Match the whole suffix. Never trust an index as an offset.
		 */
		if (!strncmp(tag->name, "retrieve", 8) &&
		    strcmp(tag->name, "retrieve_num")) {
			i = tag->name[8] - '0';
			if (i >= ARRAY_SIZE(lk.retrieve) || tag->name[9] ||
			    (lk.retrieve_mask & BIT(i)) ||
			    tag->size != sizeof(lk.retrieve[0])) {
				lk_stage = "tag-retrieve";
				goto out;
			}
			memcpy(&lk.retrieve[i], buf + tag->at, tag->size);
			lk.retrieve_mask |= BIT(i);
			off = tag->next;
			continue;
		}
		for (i = 0; i < ARRAY_SIZE(tags); i++) {
			if (strcmp(tag->name, tags[i].name))
				continue;
			if ((seen & BIT(i)) || tags[i].len != tag->size) {
				/* Unknown MPU metadata cannot grant DMA. CCIF has
				 * no dependency on the MD-side DMA aperture.
				 */
				if (tags[i].dest == &mpu_rules || tags[i].dest == &mpu_count) {
					mpu_invalid = true;
					break;
				}
				lk_stage = (seen & BIT(i)) ? "tag-repeat" : "tag-size";
				goto out;
			}
			memcpy(tags[i].dest, buf + tag->at, tag->size);
			if (tags[i].dest == &lk.ccb)
				lk.have_ccb = true;
			if (tags[i].dest == &lk.gear)
				lk.have_gear = true;
			seen |= BIT(i);
			break;
		}
		off = tag->next;
	}
	if (off != info->bytes || nr != 1) {
		lk_stage = "tag-count";
		goto out;
	}
	for (i = 0; i < ARRAY_SIZE(tags); i++)
		if (tags[i].required && !(seen & BIT(i))) {
			lk_stage = "tag-missing";
			err = -ENODATA;
			goto out;
		}
	err = 0;
out:
	kvfree(buf);
	return err;
}

/* The release table supplies no physical addresses and does not
 * replace LK's load result. Keep release identity distinct
 * from the layout checks so a mismatch can be diagnosed in one boot.
 */
struct lk_profile {
	const char *build, *date;
	u32 loaded, image, drdi_off;
};

/* In both factory packages md1rom starts after a 512-byte container
 * header and ends with a 512-byte CHECK_HEADER. Its offset in the file
 * therefore equals the loaded byte count. Never mix the three sizes
 * of different releases, even for a matching MT6877_S00 family. */
static const struct lk_profile profiles[] __initconst = {
	{ "MOLY.NR15.R3.MP.V151", "2024/01/08",
	  0x1ffada0, 0x20f205c, 0x1ffaabc },
	{ "MOLY.NR15.R3.MP.V155.P4", "2025/05/10",
	  0x2002e20, 0x20fa0dc, 0x2002b3c },
};

static const struct _md_regin_info regions[] __initconst = {
	{ 0, 0x3000000 }, { 0x3000000, 0x1000000 },
	{ 0x4000000, 0x5350000 }, { 0x9350000, 0x13fb0000 },
};

static const struct _free_padding_block padding[LK_PADDING] __initconst = {
	{ 0xb9b0000, 0xf7d0000 }, { 0x30f0000, 0xf10000 },
	{ 0x2100000, 0xf00000 }, { 0x9cc0000, 0x40000 },
	{ 0x9d90000, 0x10000 }, { 0x9d70000, 0x10000 },
};

static int __init check_header(const struct lk_profile **profile)
{
	const struct md_check_header_v6 *h = &lk.check;
	const char **why = &report.header;
	unsigned int i;
	bool known = false;

	/* LK +50d20..50d78 and Image +1be7acc..1be7ba8. The last byte
	 * of the four-byte group is zero, not the CHECK_HEADER revision. */
	if (lk.bank.error)
		return reject(why, "loader", -EREMOTEIO);
	if (lk.bank.id != MD_SYS1)
		return reject(why, "id", -ENOEXEC);
	if (lk.bank.zero)
		return reject(why, "record", -EBADMSG);
	if (memcmp(h->check_header, "CHECK_HEADER", 12))
		return reject(why, "magic", -ENOEXEC);
	if (h->header_verno != 6)
		return reject(why, "version", -ENOEXEC);
	if (h->size != sizeof(*h))
		return reject(why, "length", -ENOEXEC);
	if (h->product_ver != RELEASE_VERSION)
		return reject(why, "product", -ENOEXEC);
	if (h->image_type != lk.bank.type)
		return reject(why, "type-pair", -EBADMSG);
	if (lk.bank.type != 14)
		return reject(why, "type", -ENOEXEC);
	if (h->bind_sys_id != 1)
		return reject(why, "bind", -ENOEXEC);
	if (memcmp(h->platform, "MT6877_S00", sizeof("MT6877_S00")))
		return reject(why, "platform", -ENOEXEC);
	if (!memchr(h->build_ver, 0, sizeof(h->build_ver)) ||
	    memcmp(h->build_ver, "MOLY.NR15.R3.MP.V",
		   sizeof("MOLY.NR15.R3.MP.V") - 1))
		return reject(why, "family", -ENOEXEC);
	if (!memchr(h->build_time, 0, sizeof(h->build_time)))
		return reject(why, "stamp", -ENOEXEC);
	for (i = 0; i < ARRAY_SIZE(profiles); i++) {
		const struct lk_profile *p = &profiles[i];

		if (strcmp((const char *)h->build_ver, p->build))
			continue;
		known = true;
		if (memcmp(h->build_time, p->date, strlen(p->date)))
			continue;
		*profile = p;
		*why = "ok";
		return 0;
	}
	return reject(why, known ? "date" : "build", -ENOEXEC);
}

/* LK +50246..50268 and +507d2 store the md1rom payload length at
 * bank +0x10. Only +0x14 and md1img mirror CHECK_HEADER +0xb0.
 * bank +8 is the original address span, not the sum of mblocks.
 */
static int __init bank_shape(void)
{
	const struct md_check_header_v6 *h = &lk.check;
	const char **why = &report.bank;
	u32 top = 0;
	unsigned int i, j;

	if (!ap_span(lk.bank.base, lk.bank.bytes) ||
	    !IS_ALIGNED(lk.bank.base, SZ_32M) ||
	    lk.bank.bytes < SZ_32M || lk.bank.bytes > SZ_512M ||
	    lk.bank.base > U32_MAX || SZ_512M - 1 > U32_MAX - lk.bank.base)
		return reject(why, "range", -ERANGE);
	if (h->mem_size != lk.bank.bytes)
		return reject(why, "span", -ERANGE);
	if (lk.bank.loaded_bytes < SZ_32K || lk.bank.loaded_bytes > h->mem_size)
		return reject(why, "loaded", -ERANGE);
	if (!h->md_img_size || h->md_img_size > h->mem_size)
		return reject(why, "declared", -ERANGE);
	if (h->md_img_size != lk.raw_size || lk.bank.image_size != lk.raw_size)
		return reject(why, "mirror", -EBADMSG);
	if (!h->dsp_img_size || h->dsp_img_offset < h->md_img_size ||
	    h->dsp_img_offset > h->mem_size ||
	    h->dsp_img_size != h->mem_size - h->dsp_img_offset)
		return reject(why, "dsp", -ERANGE);
	if (h->ext_attr || h->arm7_img_size || h->ramdisk_size)
		return reject(why, "variant", -EOPNOTSUPP);
	if (!h->drdi_size || h->drdi_offset >= h->md_img_size ||
	    h->drdi_size != h->md_img_size - h->drdi_offset ||
	    !h->drdi_aux_size || h->drdi_aux_offset < h->md_img_size ||
	    h->drdi_aux_offset >= h->dsp_img_offset ||
	    h->drdi_aux_size > h->dsp_img_offset - h->drdi_aux_offset)
		return reject(why, "drdi", -ERANGE);

	if (!h->region_num || h->region_num > ARRAY_SIZE(h->region_info))
		return reject(why, "regions", -EBADMSG);
	for (i = 0; i < h->region_num; i++) {
		const struct _md_regin_info *r = &h->region_info[i];

		if (r->region_offset != top || !r->region_size ||
		    r->region_size > h->mem_size - top)
			return reject(why, "regions", -ERANGE);
		top += r->region_size;
	}
	if (top != h->mem_size)
		return reject(why, "regions", -ERANGE);

	for (i = 0; i < ARRAY_SIZE(h->padding_blk); i++) {
		const struct _free_padding_block *p = &h->padding_blk[i];

		if (!p->start_offset && !p->length)
			continue;
		if (p->start_offset < h->md_img_size ||
		    p->start_offset > h->dsp_img_offset || !p->length ||
		    p->length > h->dsp_img_offset - p->start_offset ||
		    !IS_ALIGNED(p->start_offset, SZ_64K) ||
		    !IS_ALIGNED(p->length, SZ_64K) ||
		    !separate(p->start_offset, p->length,
			      h->drdi_aux_offset, h->drdi_aux_size))
			return reject(why, "padding", -ERANGE);
		for (j = 0; j < i; j++)
			if (!separate(p->start_offset, p->length,
				      h->padding_blk[j].start_offset,
				      h->padding_blk[j].length))
				return reject(why, "padding", -EBADMSG);
	}
	return 0;
}

static int __init bank_profile(const struct lk_profile *p)
{
	const struct md_check_header_v6 *h = &lk.check;
	const char **why = &report.bank;

	if (!p)
		return reject(why, "unmatched", -ENOEXEC);
	if (lk.bank.loaded_bytes != p->loaded)
		return reject(why, "rom-size", -ENOEXEC);
	if (h->md_img_size != p->image || h->mem_size != 0x1d300000)
		return reject(why, "image-size", -ENOEXEC);
	if (h->dsp_img_offset != 0x1c9e0000 || h->dsp_img_size != 0x920000)
		return reject(why, "dsp-size", -ENOEXEC);
	if (h->drdi_offset != p->drdi_off || h->drdi_size != 0xf75a0 ||
	    h->drdi_aux_offset != 0xb960000 || h->drdi_aux_size != 0x40740)
		return reject(why, "drdi-size", -ENOEXEC);
	if (h->region_num != ARRAY_SIZE(regions) ||
	    memcmp(h->region_info, regions, sizeof(regions)) ||
	    memcmp(h->padding_blk, padding, sizeof(padding)))
		return reject(why, "layout", -ENOEXEC);
	if (h->consys_size != 0x180000 || h->nv_cache_size != 0x700000)
		return reject(why, "cache", -ENOEXEC);
	*why = "ok";
	return 0;
}

/* Resolve the live LK rows, not a list of absolute addresses copied from
 * Android. Even on this release not every padding candidate is reclaimed.
 * +4e21c..4e552 selects the set, +4fc8c..4fcd4 exports the result.
 */
static int __init sort_gaps(struct lk_piece *gaps, unsigned int *nr,
			    struct lk_piece *drdi)
{
	const struct md_check_header_v6 *h = &lk.check;
	const char **why = &report.slots;
	unsigned int i, j, n = 0;
	bool tail = false;

	if (lk.free_in_kernel)
		return reject(why, "deferred", -EOPNOTSUPP);
	if (lk.retrieve_num > LK_MAX_RETRIEVE ||
	    lk.retrieve_mask != BIT(lk.retrieve_num) - 1)
		return reject(why, "count", -EBADMSG);

	/* +4eedc..4eefa, +22d20, +4fa4a..4fa80 round both ends inward.
	 * The resulting drdi_memory is a separate owner, not padding. */
	drdi->start = ALIGN(h->drdi_offset, SZ_64K);
	drdi->end = round_down(h->drdi_offset + h->drdi_size, SZ_64K);
	if (drdi->start >= drdi->end || drdi->end > lk.bank.bytes ||
	    drdi->start < lk.bank.loaded_bytes)
		return reject(why, "drdi-range", -ERANGE);
	gaps[n++] = *drdi;

	for (i = 0; i < lk.retrieve_num; i++) {
		const struct lk_gap *p = &lk.retrieve[i];
		u32 off;

		/* +50e20 picks the 512 MiB MD1 allocation. After the
		 * subimages are loaded, +50950..50960 calls +4fcf0.
		 * +4fd14..4fd18 reports the unused tail via retrieveN.
		 * This is OUTSIDE bank.bytes and cannot be a padding slot. */
		if (p->base == lk.bank.base + lk.bank.bytes) {
			if (tail || !p->size || p->size != SZ_512M - lk.bank.bytes)
				return reject(why, "tail", -EBADMSG);
			tail = true;
			continue;
		}
		if (p->base < lk.bank.base ||
		    p->base - lk.bank.base >= lk.bank.bytes || !p->size)
			return reject(why, "retrieve", -ERANGE);
		off = p->base - lk.bank.base;
		if (p->size > lk.bank.bytes - off)
			return reject(why, "retrieve", -ERANGE);
		for (j = 0; j < ARRAY_SIZE(h->padding_blk); j++)
			if (off == h->padding_blk[j].start_offset &&
			    p->size == h->padding_blk[j].length)
				break;
		if (j == ARRAY_SIZE(h->padding_blk))
			return reject(why, "padding", -EBADMSG);

		for (j = n; j && gaps[j - 1].start > off; j--)
			gaps[j] = gaps[j - 1];
		gaps[j].start = off;
		gaps[j].end = off + p->size;
		n++;
	}
	if (lk.bank.bytes < SZ_512M && !tail)
		return reject(why, "tail", -ENODATA);
	for (i = 1; i < n; i++)
		if (gaps[i].start <= gaps[i - 1].end)
			return reject(why, "overlap", -EBADMSG);
	*nr = n;
	return 0;
}

/* For each independently owned interval require exactly one mblock,
 * regardless of the order of siblings in the live FDT. A superset,
 * an unregistered tuple or an unclassified hole is not an ownership
 * proof. This function neither touches DRDI nor maps any MD pages.
 */
static int __init match_pieces(const struct lk_piece *drdi)
{
	struct device_node *parent, *np;
	const char **why = &report.slots;
	unsigned long seen = 0;
	unsigned int i;
	bool have_drdi = false;
	u64 base, size;
	int ret = 0;

	parent = of_find_node_by_path("/reserved-memory");
	if (!parent)
		return reject(why, "node", -ENODEV);
	for_each_available_child_of_node(parent, np) {
		if (of_device_is_compatible(np, LK_DRDI)) {
			ret = mblock(np, false, &base, &size);
			if (ret || have_drdi || base != lk.bank.base + drdi->start ||
			    size != drdi->end - drdi->start) {
				ret = reject(why, "drdi-node", ret ?: -ERANGE);
				break;
			}
			have_drdi = true;
		} else if (of_device_is_compatible(np, LK_MD)) {
			ret = mblock(np, true, &base, &size);
			if (ret) {
				ret = reject(why, "owner", ret);
				break;
			}
			for (i = 0; i < lk.pieces; i++) {
				const struct lk_piece *p = &lk.piece[i];

				if (base == lk.bank.base + p->start &&
				    size == p->end - p->start)
					break;
			}
			if (i == lk.pieces || (seen & BIT(i))) {
				ret = reject(why, "extent", -EBADMSG);
				break;
			}
			seen |= BIT(i);
		} else {
			/* A freed hole may already belong to another AP user.
			 * Protect the retained pieces, not those free pages. */
			for (i = 0; i < lk.pieces; i++) {
				const struct lk_piece *p = &lk.piece[i];

				ret = exclusive(np, lk.bank.base + p->start,
						p->end - p->start);
				if (ret)
					break;
			}
			if (!ret)
				ret = exclusive(np, lk.bank.base + drdi->start,
						drdi->end - drdi->start);
			if (ret) {
				ret = reject(why, "alias", ret);
				break;
			}
		}
	}
	of_node_put(np);
	of_node_put(parent);
	if (ret)
		return ret;
	if (!have_drdi)
		return reject(why, "drdi-node", -ENODEV);
	if (seen != BIT(lk.pieces) - 1)
		return reject(why, "missing", -ENODEV);
	*why = "ok";
	return 0;
}

static bool __init owned_interval(u32 off, u32 size)
{
	unsigned int i;

	for (i = 0; i < lk.pieces; i++) {
		const struct lk_piece *p = &lk.piece[i];

		if (off >= p->start && off < p->end && size &&
		    size <= p->end - off)
			return true;
	}
	return false;
}

static int __init check_slots(void)
{
	struct lk_piece gaps[LK_MAX_RETRIEVE + 1], drdi;
	const struct md_check_header_v6 *h = &lk.check;
	const char **why = &report.slots;
	unsigned int nr, i;
	u32 next = 0;
	int ret;

	ret = sort_gaps(gaps, &nr, &drdi);
	if (ret)
		return ret;
	for (i = 0; i <= nr; i++) {
		struct lk_piece *p = &lk.piece[i];

		p->start = next;
		p->end = i < nr ? gaps[i].start : lk.bank.bytes;
		if (p->start >= p->end)
			return reject(why, "empty", -ERANGE);
		if (i < nr)
			next = gaps[i].end;
	}
	lk.pieces = nr + 1;
	ret = match_pieces(&drdi);
	if (ret)
		return ret;
	lk.drdi = drdi;
	if (!owned_interval(0, lk.bank.loaded_bytes) ||
	    !owned_interval(h->dsp_img_offset, h->dsp_img_size) ||
	    !owned_interval(h->drdi_aux_offset, h->drdi_aux_size))
		return reject(why, "payload", -ERANGE);
	return 0;
}

/* LK +231c8..+2332c emits IDs 10,16,15,14. +23474..+234ba splits
 * the fourth region at padding[0], copying its permissions into 22.
 * +2340c and +234d8..+23574 add auxiliary DRDI and the DSP pair.
 * +2382a..+238fa adds 25 and 24 only for the two shared regions.
 */
static bool __init md_rule_owned(const struct mt6877_md_emi_rule *r)
{
	const struct md_check_header_v6 *h = &lk.check;
	u32 start, end, d1 = (r->apc[0] >> 3) & 7;

	if (r->first < lk.bank.base || r->last < r->first ||
	    r->last - lk.bank.base >= lk.bank.bytes ||
	    !(r->apc[0] & BIT(31)) || (r->apc[0] & GENMASK(30, 24)) ||
	    (r->apc[1] & GENMASK(31, 24)))
		return false;
	start = r->first - lk.bank.base;
	end = r->last - lk.bank.base + 1;

	/* +974c0, +232b2..+232be and +23300. D1 has read access only to
	 * ROM, DSP ROM, auxiliary DRDI and the second read-only region.
	 * The original DRDI bytes belong to their own LK reservation
	 * inside the read-only ROM rule. They may never be AP DMA buffers.
	 */
	if (r->id == 10)
		return d1 == 4 && (r->apc[0] & 7) == 5 && !start &&
		       lk.pieces >= 2 && !lk.piece[0].start &&
		       lk.piece[0].end == lk.drdi.start &&
		       lk.piece[1].start == lk.drdi.end &&
		       end == lk.piece[1].end && end == 0x2100000;
	if (!owned_interval(start, end - start))
		return false;
	switch (r->id) {
	case 11:
	case 12:
		return d1 == (r->id == 11 ? 4 : 0) && start >= h->dsp_img_offset;
	case 13:
		return d1 == 4 && start == h->drdi_aux_offset &&
		       end == ALIGN(start + h->drdi_aux_size, SZ_64K);
	case 14:
	case 22:
		return !d1 && start >= h->region_info[3].region_offset;
	case 15:
		return !d1 && start == h->region_info[2].region_offset &&
		       end == h->region_info[3].region_offset;
	case 16:
		return d1 == 4 && start == h->region_info[1].region_offset &&
		       end == 0x30f0000;
	default:
		return false;
	}
}

static bool __init md_piece_covered(const struct lk_piece *piece)
{
	u32 cursor = piece->start;

	while (cursor < piece->end) {
		unsigned int i;
		u32 next = cursor;

		for (i = 0; i < ARRAY_SIZE(md_emi.rules); i++) {
			const struct mt6877_md_emi_rule *r = &md_emi.rules[i];

			if (r->first <= md_emi.base + cursor &&
			    r->last >= md_emi.base + cursor)
				next = max(next, r->last - md_emi.base + 1);
		}
		if (next == cursor)
			return false;
		cursor = next;
	}
	return true;
}

static int __init check_dpmaif(void)
{
	const char **why = &report.dpmaif;
	unsigned long seen = 0;
	unsigned int i;

	if (!IS_ENABLED(CONFIG_MTK_NET_CCMNI))
		return reject(why, "off", -EOPNOTSUPP);
	if (mpu_invalid || mpu_count != ARRAY_SIZE(mpu_rules))
		return reject(why, "mpu-size", -EBADMSG);
	if (lk.pieces != 5 || lk.retrieve_num != 4 ||
	    memchr_inv(lk.check.domain_attr, 0xff, sizeof(lk.check.domain_attr)))
		return reject(why, "mpu-layout", -EOPNOTSUPP);

	md_emi.base = lk.bank.base;
	for (i = 0; i < ARRAY_SIZE(mpu_rules); i++) {
		const struct mt6877_md_emi_rule *r = &mpu_rules[i].region;
		u64 end = (u64)r->last + 1;
		unsigned int slot;

		if (r->first > r->last || !IS_ALIGNED(r->first, SZ_64K) ||
		    !IS_ALIGNED(end, SZ_64K) || r->id > 25 ||
		    (seen & BIT(r->id)))
			return reject(why, "mpu-rule", -EBADMSG);
		seen |= BIT(r->id);
		if (r->id == 24 || r->id == 25) {
			u64 start = r->id == 24 ? lk.cache.addr : lk.shared.base;
			u32 size = r->id == 24 ? lk.cache.size : lk.shared.size;

			if (r->first != start || end != start + size)
				return reject(why, "mpu-shared", -ERANGE);
			continue;
		}
		if (!md_rule_owned(r))
			return reject(why, "mpu-owner", -EACCES);
		slot = r->id == 22 ? 7 : r->id - 10;
		if (slot >= ARRAY_SIZE(md_emi.rules))
			return reject(why, "mpu-rule", -EBADMSG);
		md_emi.rules[slot] = *r;
	}
	if (seen != (GENMASK(16, 10) | BIT(22) | BIT(24) | BIT(25)))
		return reject(why, "mpu-count", -ENODATA);
	for (i = 0; i < lk.pieces; i++)
		if (!md_piece_covered(&lk.piece[i]))
			return reject(why, "mpu-gap", -ERANGE);
	/* This is a static prerequisite, never a DMA grant. A live check
	 * is mandatory before allocation and before programming any remap. */
	*why = "guarded";
	return 0;
}

static int __init check_nc(void)
{
	static const u8 ids[] __initconst = { 27, 31, 10 };
	const struct lk_shared *nc = &lk.shared;
	const char **why = &report.nc;
	struct device_node *dfd;
	unsigned int i;
	u32 enabled, first;
	int ret;

	if (nc->offset || nc->md3_size || nc->inter_size ||
	    nc->size != nc->total || nc->size < SZ_1M || nc->size > SZ_128M ||
	    !IS_ALIGNED(nc->size, SZ_64K) || lk.nc_count != ARRAY_SIZE(lk.nc))
		return reject(why, "layout", -ERANGE);
	ret = reservation(LK_NC, nc->base, nc->size);
	if (ret)
		return reject(why, "owner", ret);
	/* +240f2..2411c, +7dbf8[6..7]. DFD belongs to the crash
	 * recorder. No CCCI region may move over that reservation. */
	dfd = of_find_compatible_node(NULL, NULL, "mediatek,dfd_cache");
	if (!dfd)
		return reject(why, "dfd", -ENODEV);
	ret = of_property_read_u32(dfd, "mediatek,enabled", &enabled);
	of_node_put(dfd);
	if (ret || lk.nc[2].size != (enabled ? 0xc00000 : 0xbf000))
		return reject(why, "dfd", -ERANGE);
	if (lk.pos_size || lk.udc[0] || lk.udc[1] ||
	    lk.check.amms_pos_size || lk.check.udc_support)
		return reject(why, "variant", -EOPNOTSUPP);
	for (i = 0; i < ARRAY_SIZE(lk.nc); i++) {
		const struct lk_nc *p = &lk.nc[i];

		if (p->id != ids[i] || p->off != p->md_off ||
		    p->off > nc->size || p->size > nc->size - p->off)
			return reject(why, "entry", -EBADMSG);
	}
	/* LK +24140..241da. Zero UDC, DFD, 64 KiB WiFi proxy, 1 MiB
	 * CCCI including the 64 KiB prefix before the SCP window. */
	first = lk.nc[2].size + SZ_64K;
	if (lk.nc[0].size || lk.nc[2].off || lk.nc[1].off != lk.nc[2].size ||
	    lk.nc[1].size != SZ_64K || nc->size != ALIGN(first + SZ_1M, SZ_64K))
		return reject(why, "tail", -EBADMSG);
	*why = "ok";
	return 0;
}

/* LK +9746c. Gear 3 has no CCB space, incompatible with the existing
 * AP CCB layout. Cross-check the redundant gear tag when present. */
static bool __init ccb_size_ok(u32 bytes)
{
	static const struct {
		u8 gear, mib;
	} sizes[] __initconst = {
		{ 1, 22 }, { 2, 12 }, { 4, 32 }, { 7, 28 }, { 11, 4 }, { 12, 64 }
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(sizes); i++)
		if (sizes[i].mib * SZ_1M == bytes &&
		    (!lk.have_gear || lk.gear == sizes[i].gear))
			return true;
	return false;
}

static int __init check_cache(void)
{
	/* LK +bd95c records and +973e4 per-ID alignment in +23782..237aa.
	 * The AP can use only actual entries, never the alignment gaps. */
	static const u8 ids[] __initconst = { 22, 32, 1, 28, 24 };
	static const u32 align[] __initconst = { SZ_64K, 64, SZ_1M, SZ_4K, 128 };
	const char **why = &report.cache;
	const struct lk_cache *c = &lk.cache;
	u32 next = 0;
	unsigned int i;
	int ret;

	if (c->id != ARRAY_SIZE(lk.data) || c->off != SZ_128M ||
	    lk.cache_off != c->off || !c->size || c->size > SZ_128M ||
	    !IS_ALIGNED(c->size, SZ_64K))
		return reject(why, "layout", -ERANGE);
	ret = reservation(LK_C, c->addr, c->size);
	if (ret)
		return reject(why, "owner", ret);
	for (i = 0; i < ARRAY_SIZE(lk.data); i++) {
		const struct lk_cache *p = &lk.data[i];

		next = ALIGN(next, align[i]);
		if (p->id != ids[i] || p->off != next || p->off > c->size ||
		    p->size > c->size - p->off || p->addr != c->addr + p->off)
			return reject(why, "entry", -EBADMSG);
		next += p->size;
	}
	if (lk.data[0].size != lk.check.consys_size ||
	    lk.data[1].size != lk.check.nv_cache_size)
		return reject(why, "prefix", -EBADMSG);
	if (!ccb_size_ok(lk.data[2].size) ||
	    (lk.have_ccb && (lk.ccb.addr != lk.data[2].addr ||
			     lk.ccb.size != lk.data[2].size)))
		return reject(why, "ccb", -EBADMSG);
	if (lk.data[3].size || lk.data[4].size != 0x60000 ||
	    ALIGN(next, SZ_64K) != c->size)
		return reject(why, "tail", -EBADMSG);
	*why = "ok";
	return 0;
}

static int __init check_disjoint(const struct lk_info *tags)
{
	const struct lk_shared *nc = &lk.shared;
	const struct lk_cache *c = &lk.cache;
	int ret;

	/* The released tail does not belong to CCCI either. */
	lk_stage = "overlap";
	if (!separate(lk.bank.base, SZ_512M, nc->base, nc->size) ||
	    !separate(lk.bank.base, SZ_512M, c->addr, c->size) ||
	    !separate(nc->base, nc->size, c->addr, c->size) ||
	    !separate(tags->base, SZ_64K, lk.bank.base, SZ_512M) ||
	    !separate(tags->base, SZ_64K, nc->base, nc->size) ||
	    !separate(tags->base, SZ_64K, c->addr, c->size))
		return -ERANGE;
	/* The on-wire NC and cache views are separate as well. */
	if ((nc->base & (SZ_32M - 1)) + nc->size >
	    lk.cache_off + (c->addr & (SZ_1M - 1)))
		return -ERANGE;
	if (lk.sib.size) {
		lk_stage = "sib";
		ret = reservation("mediatek,md1_sib_mem", lk.sib.addr, lk.sib.size);
		if (ret)
			return ret;
		if (!separate(lk.sib.addr, lk.sib.size, tags->base, SZ_64K) ||
		    !separate(lk.sib.addr, lk.sib.size, lk.bank.base, SZ_512M) ||
		    !separate(lk.sib.addr, lk.sib.size, nc->base, nc->size) ||
		    !separate(lk.sib.addr, lk.sib.size, c->addr, c->size))
			return -ERANGE;
	}
	lk_stage = "verified";
	return 0;
}

static int __init failed_check(const char *group, const char *field, int err)
{
	/* Both labels come from the driver. No tag names or payloads. */
	scnprintf(lk_failure, sizeof(lk_failure), "%s-%s", group, field);
	lk_stage = lk_failure;
	return err;
}

static int __init check_layout(const struct lk_info *tags)
{
	const struct lk_profile *profile = NULL;
	int header, shape, bank, slots, nc, cache, ret;

	/* Once the bounded copy is complete these are metadata-only checks.
	 * Report all independent results even on a build mismatch. Never
	 * turn one good subgroup into a partial memory grant. */
	header = check_header(&profile);
	shape = bank_shape();
	bank = shape ?: bank_profile(profile);
	slots = shape ?: check_slots();
	nc = check_nc();
	cache = check_cache();
	if (header)
		return failed_check("header", report.header, header);
	if (bank)
		return failed_check("bank", report.bank, bank);
	if (slots)
		return failed_check("slots", report.slots, slots);
	if (nc)
		return failed_check("nc", report.nc, nc);
	if (cache)
		return failed_check("cache", report.cache, cache);
	ret = check_disjoint(tags);
	if (ret)
		return ret;
	dpmaif_status = check_dpmaif();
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
	if (!ret && of_chosen) {
		const char *args;

		if (!of_property_read_string(of_chosen, "bootargs", &args))
			eea_slot_pack = eea_slot_args(args);
	}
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
