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

struct bl_file {
	const char *name;
	unsigned int bytes;
	const char *sha256;
	const struct firmware *fw;
};

static struct bl_file wm = {
	.name = BL_WMMCU,
	.bytes = 512572,
	.sha256 = "644d9a57e9f7b2ba692e3f6dc4d85e0f52b1801f65c0f486dabdcdd6bfc61d63",
};

static struct bl_file n9 = {
	.name = BL_N9,
	.bytes = 877004,
	.sha256 = "a0341abe8c761f672d9ff224725078f38dd359b0dd45b744a9f911a589b48eca",
};

static const struct {
	u32 address;
	u32 len;
	u8 feature;
} bl_sections[] = {
	{ 0x00904000, 0x01310, 0x00 },
	{ 0x02201c00, 0x000c0, 0x00 },
	{ 0x00404000, 0x078b0, 0x00 },
	{ 0xf04ad400, 0x92d40, 0x80 },
	{ 0xf05bd400, 0x3a6b0, 0x80 },
};

static int bl_fw_open(struct device *dev, struct bl_file *f)
{
	struct crypto_shash *tfm;
	struct shash_desc *desc;
	u8 expected[32], digest[32];
	int ret;

	if (f->fw)
		return -EBUSY;
	ret = request_firmware_direct(&f->fw, f->name, dev);
	if (ret)
		return ret;
	if (!f->fw || !f->fw->data || f->fw->size != f->bytes ||
	    hex2bin(expected, f->sha256, sizeof(expected)))
		return -EINVAL;
	tfm = crypto_alloc_shash("sha256", 0, 0);
	if (IS_ERR(tfm))
		return PTR_ERR(tfm);
	ret = -ENOMEM;
	desc = kzalloc(sizeof(*desc) + crypto_shash_descsize(tfm), GFP_KERNEL);
	if (desc) {
		desc->tfm = tfm;
		ret = crypto_shash_digest(desc, f->fw->data, f->bytes, digest);
		if (!ret && memcmp(digest, expected, sizeof(digest)))
			ret = -EBADMSG;
		kfree(desc);
	}
	crypto_free_shash(tfm);
	return ret;
}

static int bl_fw_sections(void)
{
	const u8 *common = n9.fw->data + n9.bytes - 36;
	const u8 *region = common - ARRAY_SIZE(bl_sections) * 40;
	u32 off = 0;
	unsigned int i;

	BUILD_BUG_ON(sizeof(struct TAILER_REGION_FORMAT_T) != 40);
	BUILD_BUG_ON(sizeof(struct TAILER_COMMON_FORMAT_T) != 36);
	if (common[0] != 0x11 || common[1] || common[2] != ARRAY_SIZE(bl_sections) ||
	    common[3] != 2 || common[4] != 1)
		return -EBADMSG;
	for (i = 0; i < ARRAY_SIZE(bl_sections); ++i, region += 40) {
		u32 addr = get_unaligned_le32(region + 16);
		u32 len = get_unaligned_le32(region + 20);

		if (addr != bl_sections[i].address ||
		    len != bl_sections[i].len ||
		    region[24] != bl_sections[i].feature ||
		    off > 0xd6070 || len > 0xd6070 - off)
			return -EBADMSG;
		off += len;
	}
	/* Payload, 112 bytes of release data, five regions and common tailer. */
	return off + 112 + ARRAY_SIZE(bl_sections) * 40 + 36 == n9.bytes ?
		0 : -EBADMSG;
}

void bl8000_wlan_fw_release(void)
{
	if (n9.fw)
		release_firmware(n9.fw);
	if (wm.fw)
		release_firmware(wm.fw);
	n9.fw = NULL;
	wm.fw = NULL;
}

/* WMT holds the lifetime lock from prepare through pfWlanProbe. */
int bl8000_wlan_fw_prepare(struct device *dev)
{
	enum bl8000_wlan_stage stage = BL_WLAN_WM_FILE;
	int ret;

	if (!dev || wm.fw || n9.fw)
		return bl8000_wlan_fail(stage, -EBUSY);
	bl8000_wlan_stage(stage);
	ret = bl_fw_open(dev, &wm);
	if (ret)
		goto fail;
	BUILD_BUG_ON(sizeof(struct ROM_EMI_HEADER) != 48);
	if (get_unaligned_le32(wm.fw->data + 24) != 0xf0380000 ||
	    memcmp(wm.fw->data + 16, "ALPS", 4)) {
		ret = -EBADMSG;
		goto fail;
	}
	stage = BL_WLAN_N9_FILE;
	bl8000_wlan_stage(stage);
	ret = bl_fw_open(dev, &n9);
	if (!ret)
		ret = bl_fw_sections();
	if (!ret)
		return 0;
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
	if (!wm.fw || !n9.fw || !bl8000_wlan_owns_power())
		return bl8000_wlan_fail(BL_WLAN_WM_EMI, -ENODEV);
	p = wm.fw->data;
	ret = conninfra_emi_write_fw(0x380000, p + 48, wm.bytes - 48);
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
	if (!glue || !glue->prAdapter || !n9.fw ||
	    image != IMG_DL_IDX_N9_FW || !bl8000_wlan_owns_power())
		return NULL;
	copy = vmalloc(n9.bytes);
	if (!copy) {
		bl8000_wlan_fail(BL_WLAN_N9, -ENOMEM);
		return NULL;
	}
	memcpy(copy, n9.fw->data, n9.bytes);
	*out = copy;
	*size = n9.bytes;
	return copy;
}

void kalFirmwareImageUnmapping(struct GLUE_INFO *glue, void *handle, void *buf)
{
	vfree(buf);
}
