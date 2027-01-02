// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 Gen4m Linux firmware loader. The factory data is an external input.
 * Only the two images verified for the SOC5_0 / E1 / IP set 1 profile may
 * reach EMI and the N9 download window. No alternate names or helper process.
 */
#include "precomp.h"
#include "soc5_0.h"
#include "bl8000_wlan.h"
#include <crypto/hash.h>
#include <linux/firmware.h>
#include <linux/vmalloc.h>
#include <asm/unaligned.h>

#define BL_WMMCU "bl8000/soc5_0_ram_wmmcu_1_1_hdr.bin"
#define BL_N9    "bl8000/WIFI_RAM_CODE_soc5_0_1_1.bin"
MODULE_FIRMWARE(BL_WMMCU);
MODULE_FIRMWARE(BL_N9);

struct bl_fw_section {
	u32 address;
	u32 len;
	u8 feature;
};

struct bl_fw_set {
	u32 wm_bytes, n9_bytes;
	const char *wm_sha, *n9_sha;
	struct bl_fw_section sections[5];
};

/* BL8000 20240108 and BL8000 EEA 20250510. No file may select a new
 * family after WMMCU has been verified. Both files precede power-on.
 */
static const struct bl_fw_set sets[] = {
	{
		.wm_bytes = 512572, .n9_bytes = 877004,
		.wm_sha = "644d9a57e9f7b2ba692e3f6dc4d85e0f52b1801f65c0f486dabdcdd6bfc61d63",
		.n9_sha = "a0341abe8c761f672d9ff224725078f38dd359b0dd45b744a9f911a589b48eca",
		.sections = {
			{ 0x00904000, 0x01310, 0x00 },
			{ 0x02201c00, 0x000c0, 0x00 },
			{ 0x00404000, 0x078b0, 0x00 },
			{ 0xf04ad400, 0x92d40, 0x80 },
			{ 0xf05bd400, 0x3a6b0, 0x80 },
		},
	},
	{
		.wm_bytes = 512576, .n9_bytes = 891932,
		.wm_sha = "c486114b91a25f6e13d3eb86557a07e319f13e543cae5dcc15658dae6d6f2aef",
		.n9_sha = "7088c816468345c154713424f046654670fba5c1a2688f666f56475e7d49dbe8",
		.sections = {
			{ 0x00904000, 0x01320, 0x00 },
			{ 0x02201c00, 0x000c0, 0x00 },
			{ 0x00404000, 0x078b0, 0x00 },
			{ 0xf04ad400, 0x95800, 0x80 },
			{ 0xf05bd400, 0x3b630, 0x80 },
		},
	},
};

static const struct firmware *wm, *n9;
static const struct bl_fw_set *selected;

static int bl_fw_digest(const struct firmware *file, u32 bytes, const char *sha256)
{
	struct crypto_shash *tfm;
	struct shash_desc *desc;
	u8 expected[32], digest[32];
	int ret;

	if (!file || !file->data || file->size != bytes ||
	    hex2bin(expected, sha256, sizeof(expected)))
		return -EINVAL;
	tfm = crypto_alloc_shash("sha256", 0, 0);
	if (IS_ERR(tfm))
		return PTR_ERR(tfm);
	ret = -EINVAL;
	if (crypto_shash_digestsize(tfm) != sizeof(digest))
		goto out;
	ret = -ENOMEM;
	desc = kzalloc(sizeof(*desc) + crypto_shash_descsize(tfm), GFP_KERNEL);
	if (desc) {
		desc->tfm = tfm;
		ret = crypto_shash_digest(desc, file->data, bytes, digest);
		if (!ret && memcmp(digest, expected, sizeof(digest)))
			ret = -EBADMSG;
		kzfree(desc);
	}
out:
	crypto_free_shash(tfm);
	return ret;
}

static int bl_fw_sections(const struct bl_fw_set *set)
{
	const u8 *common, *region;
	unsigned int count = ARRAY_SIZE(set->sections);
	u32 off = 0, payload;
	unsigned int i;

	BUILD_BUG_ON(sizeof(struct TAILER_REGION_FORMAT_T) != 40);
	BUILD_BUG_ON(sizeof(struct TAILER_COMMON_FORMAT_T) != 36);
	if (set->n9_bytes <= 36 + 40 * count + 112)
		return -EBADMSG;
	common = n9->data + set->n9_bytes - 36;
	region = common - count * 40;
	payload = set->n9_bytes - 36 - count * 40 - 112;
	if (common[0] != 0x11 || common[1] || common[2] != count ||
	    common[3] != 2 || common[4] != 1)
		return -EBADMSG;
	for (i = 0; i < count; ++i, region += 40) {
		u32 addr = get_unaligned_le32(region + 16);
		u32 len = get_unaligned_le32(region + 20);

		if (addr != set->sections[i].address ||
		    len != set->sections[i].len ||
		    region[24] != set->sections[i].feature ||
		    off > payload || len > payload - off)
			return -EBADMSG;
		off += len;
	}
	return off == payload ? 0 : -EBADMSG;
}

/* A length valid in one firmware release cannot qualify the other.
 * Only the already authenticated pair and its checked region table
 * authorize a transfer, with separate dynamic and EMI destinations.
 */
bool bl8000_wlan_fw_region(u32 dest, u32 len, bool emi)
{
	unsigned int i;
	const u8 feature = emi ? 0x80 : 0;

	if (!selected || !wm || !n9)
		return false;
	for (i = 0; i < ARRAY_SIZE(selected->sections); i++) {
		const struct bl_fw_section *s = &selected->sections[i];

		if (s->feature == feature && s->address == dest && s->len == len)
			return true;
	}
	return false;
}

/* Valid only while the two digest- and section-checked files are pinned
 * by the same WMT probe. New profiles need a separate V2 comparison. */
const char *bl8000_wlan_n9_profile(void)
{
	if (!wm || !n9)
		return NULL;
	if (selected == &sets[0])
		return "v10";
	if (selected == &sets[1])
		return "eea";
	return NULL;
}

void bl8000_wlan_fw_release(void)
{
	selected = NULL;
	if (n9)
		release_firmware(n9);
	if (wm)
		release_firmware(wm);
	n9 = NULL;
	wm = NULL;
}

/* WMT serializes prepare, transfer and release across the whole probe.
 * A malformed first file is never retried against another firmware set.
 */
int bl8000_wlan_fw_prepare(struct device *dev)
{
	enum bl8000_wlan_stage stage = BL_WLAN_WM_FILE;
	const struct bl_fw_set *set = NULL;
	unsigned int i;
	int ret;

	if (!dev || selected || wm || n9)
		return bl8000_wlan_fail(stage, -EBUSY);
	bl8000_wlan_stage(stage);
	ret = request_firmware_direct(&wm, BL_WMMCU, dev);
	if (ret)
		goto fail;
	stage = BL_WLAN_WM_CHECK;
	BUILD_BUG_ON(sizeof(struct ROM_EMI_HEADER) != 48);
	for (i = 0; wm && i < ARRAY_SIZE(sets); ++i) {
		if (wm->size != sets[i].wm_bytes)
			continue;
		if (set) {
			ret = -EINVAL;
			goto fail;
		}
		set = &sets[i];
	}
	if (!set || set->wm_bytes <= 48) {
		ret = -EMSGSIZE;
		goto fail;
	}
	ret = bl_fw_digest(wm, set->wm_bytes, set->wm_sha);
	if (ret)
		goto fail;
	if (get_unaligned_le32(wm->data + 24) != 0xf0380000 ||
	    memcmp(wm->data + 16, "ALPS", 4)) {
		ret = -EBADMSG;
		goto fail;
	}
	stage = BL_WLAN_N9_FILE;
	bl8000_wlan_stage(stage);
	ret = request_firmware_direct(&n9, BL_N9, dev);
	if (ret)
		goto fail;
	stage = BL_WLAN_N9_CHECK;
	ret = bl_fw_digest(n9, set->n9_bytes, set->n9_sha);
	if (!ret)
		ret = bl_fw_sections(set);
	if (!ret) {
		selected = set;
		return 0;
	}
fail:
	bl8000_wlan_fw_release();
	return bl8000_wlan_fail(stage, ret);
}

/* Factory soc5_0_wlanPowerOnDownload +0x1655b8. The Android driver
 * allocates a throw-away netdev solely to obtain a firmware loader context.
 * Request both files using the actual AXI device before applying power.
 */
int bl8000_wlan_wmmcu_load(void)
{
	const u8 *p;
	int ret;

	bl8000_wlan_stage(BL_WLAN_WM_EMI);
	if (!selected || !wm || !n9 || !bl8000_wlan_owns_power())
		return bl8000_wlan_fail(BL_WLAN_WM_EMI, -ENODEV);
	p = wm->data;
	ret = conninfra_emi_write_fw(0x380000, p + 48, selected->wm_bytes - 48);
	if (!ret)
		ret = conninfra_emi_write_fw(0x4954e0, p, 16);
	if (ret)
		return bl8000_wlan_fail(BL_WLAN_WM_EMI, ret);
	return 0;
}

/* Preserve the Gen4m caller ABI. Each mapping owns its own writable copy.
 * Objects are never retained across a stop, retry or conninfra reset.
 */
void *kalFirmwareImageMapping(struct GLUE_INFO *glue, void **out,
			      uint32_t *size, enum ENUM_IMG_DL_IDX_T image)
{
	void *copy;

	if (!out || !size)
		return NULL;
	*out = NULL;
	*size = 0;
	if (!glue || !glue->prAdapter || !selected || !n9 ||
	    image != IMG_DL_IDX_N9_FW || !bl8000_wlan_owns_power())
		return NULL;
	copy = vmalloc(selected->n9_bytes);
	if (!copy) {
		bl8000_wlan_fail(BL_WLAN_N9_MAP, -ENOMEM);
		return NULL;
	}
	memcpy(copy, n9->data, selected->n9_bytes);
	*out = copy;
	*size = selected->n9_bytes;
	return copy;
}

void kalFirmwareImageUnmapping(struct GLUE_INFO *glue, void *handle, void *buf)
{
	vfree(buf);
}
