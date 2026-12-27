// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 MD1 power-meter handshake, reconstructed from vendor.Image.
 * The DBM window belongs to one LK-confirmed, non-cacheable region.
 * No sampling of modem-owned telemetry or padding outside the two
 * initialization ranges.
 */
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/soc/mediatek/mt6877-md.h>

#include "../modem_sys.h"
#include "md_sys1_platform.h"

#define MD1_DBM_SIZE		512
#define MD1_DBM_GUARD		0x44444444U
#define MD1_DBM_DATA		0x158
#define MD1_DBM_FIRST		20
#define MD1_DBM_COUNT		20
#define MD1_DBM_VERSION		0x88

struct md1_sections {
	u8 word[2];
	u8 level[12];
};

/*
 * +1dce040, stride 0x38. The first two words are destination indices.
 * Vector i at *(row + 8) + 0xc0, from +1dce908 + 0xf0*i.
 * Rows 3 and 4 really do select the same pair and thresholds.
 */
static const struct md1_sections sections[] = {
	{ { 20, 31 }, { 31, 29, 27, 25, 23, 21, 19, 17, 15, 13, 9, 0 } },
	{ { 21, 32 }, { 23, 22, 20, 18, 17, 16, 15, 14, 12, 9, 3, 0 } },
	{ { 35, 39 }, { 23, 22, 20, 18, 17, 16, 15, 14, 12, 9, 3, 0 } },
	{ { 22, 33 }, { 23, 22, 21, 20, 19, 18, 16, 14, 11, 5, 2, 0 } },
	{ { 22, 33 }, { 23, 22, 21, 20, 19, 18, 16, 14, 11, 5, 2, 0 } },
	{ { 36, 38 }, { 24, 23, 22, 21, 20, 19, 18, 17, 15, 12, 5, 0 } },
	{ { 23, 24 }, { 23, 22, 21, 20, 19, 18, 17, 14, 11, 7, 2, 0 } },
	{ { 25, 26 }, { 23, 22, 21, 20, 19, 18, 17, 14, 11, 7, 2, 0 } },
};

/* +89c3e4..+89c4c4, shifts at +1a3ccc8. AArch64 masks a word shift
 * by 31. Use explicit bounded shifts and fail instead of trapping.
 */
static int md1_pack_sections(u32 *word)
{
	static const u8 shift[] = { 0, 5, 10, 15, 20, 25,
				    32, 37, 42, 47, 52, 57 };
	unsigned int i, j;

	for (i = 0; i < ARRAY_SIZE(shift); i++) {
		for (j = 0; j < ARRAY_SIZE(sections); j++) {
			u32 level = sections[j].level[i];
			u32 idx = sections[j].word[shift[i] / 32];

			if (idx < MD1_DBM_FIRST ||
			    idx >= MD1_DBM_FIRST + MD1_DBM_COUNT || level >= 32)
				return -ERANGE;
			word[idx - MD1_DBM_FIRST] |= level << (shift[i] % 32);
		}
	}
	return 0;
}

static int md1_dbm_region(struct ccci_modem *md, void __iomem **dst)
{
	struct ccci_mem_region *bank = &md->mem_layout.md_bank4_noncacheable_total;
	struct ccci_smem_region *r;
	int ret;

	r = ccci_md_get_smem_by_user_id(0, SMEM_USER_RAW_DBM);
	if (!r || r->id || r->size != MD1_DBM_SIZE ||
	    IS_ERR_OR_NULL(r->base_ap_view_vir) ||
	    IS_ERR_OR_NULL(bank->base_ap_view_vir) ||
	    !IS_ALIGNED(r->base_ap_view_phy | r->offset, sizeof(u32)) ||
	    r->offset > bank->size || r->size > bank->size - r->offset ||
	    r->base_ap_view_phy < bank->base_ap_view_phy ||
	    r->base_ap_view_phy - bank->base_ap_view_phy != r->offset ||
	    r->base_ap_view_vir != bank->base_ap_view_vir + r->offset ||
	    r->base_md_view_phy < bank->base_md_view_phy ||
	    r->base_md_view_phy - bank->base_md_view_phy != r->offset)
		return -ERANGE;
	ret = bl8000_md_smem_permit(0, r->base_ap_view_phy, MD1_DBM_SIZE);
	if (ret)
		return ret;
	*dst = r->base_ap_view_vir;
	return 0;
}

int bl8000_md_dbm_init(struct ccci_modem *md)
{
	void __iomem *base, *levels;
	u32 word[MD1_DBM_COUNT] = {};
	unsigned int i;
	u32 v;
	int ret;

	/* The common owner holds its start/stop mutex through the final
	 * doorbell. The region is not used during probe or passive prepare.
	 */
	if (!md || md->index || ccci_md_get_modem_by_id(0) != md)
		return -ENODEV;
	ret = mt6877_md_runtime_ready(md);
	if (!ret)
		ret = md1_pack_sections(word);
	if (!ret)
		ret = md1_dbm_region(md, &base);
	if (!ret)
		ret = bl8000_md_start_permit(0);
	if (ret)
		return ret;

	/* +8cfe38..+8cfe7c. Two guards on either side of 40 zero words. */
	writel_relaxed(MD1_DBM_GUARD, base);
	writel_relaxed(MD1_DBM_GUARD, base + 4);
	for (i = 8; i < 0xa8; i += sizeof(u32))
		writel_relaxed(0, base + i);
	writel_relaxed(MD1_DBM_GUARD, base + 0xa8);
	writel_relaxed(MD1_DBM_GUARD, base + 0xac);

	/* +89bf84 adds 0x158. +89c4d4..+89c4fc copies just words 20..39. */
	levels = base + MD1_DBM_DATA;
	for (i = 0; i < ARRAY_SIZE(word); i++)
		writel_relaxed(word[i], levels + (MD1_DBM_FIRST + i) * sizeof(u32));
	mb();

	/* +89c350..+89c360. The version field occupies bits 17:0. */
	v = readl(levels + MD1_DBM_VERSION);
	writel_relaxed((v & ~GENMASK(17, 0)) | 0x1001, levels + MD1_DBM_VERSION);
	mb();
	if ((readl(levels + MD1_DBM_VERSION) & GENMASK(17, 0)) != 0x1001)
		return -EIO;
	return bl8000_md_start_permit(0);
}
