// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 SOC5_0 firmware handoff. The platform driver has already
 * validated and protected the physical reservation. No diagnostic
 * mapping, raw read API, arbitrary address or policy reconfiguration.
 */
#include <crypto/hash.h>
#include <crypto/sha.h>
#include <linux/ioport.h>
#include <linux/mm.h>
#include <linux/sizes.h>
#include <linux/slab.h>

#include "mt6877.h"

struct cn_window {
	unsigned int offset, len;
	u8 digest[SHA256_DIGEST_SIZE];
};

/* Exactly the WMMCU image, its 16-byte date and the two N9 regions
 * tagged for EMI by the factory image tailer, in download order.
 */
static const struct cn_window windows[] = {
	{ 0x380000, 0x7d20c, {
		0xe4, 0xf9, 0x33, 0x65, 0x6b, 0xd8, 0xe6, 0x9f,
		0x61, 0x20, 0x58, 0xe1, 0xc2, 0x07, 0x21, 0xb1,
		0x9f, 0xf1, 0x17, 0x67, 0x2c, 0x08, 0x0e, 0xfb,
		0x3e, 0xfd, 0x3d, 0xaa, 0x6c, 0xbc, 0x59, 0x9d,
	} },
	{ 0x4954e0, 0x10, {
		0x1d, 0xce, 0xe8, 0xf0, 0x99, 0x98, 0xad, 0xb6,
		0xcb, 0xa4, 0x64, 0x7d, 0x7e, 0x41, 0x5a, 0x8d,
		0xb8, 0xd8, 0xb5, 0xcb, 0x3c, 0xda, 0x31, 0xc3,
		0xe7, 0x57, 0x8f, 0x5e, 0x88, 0x6e, 0x1d, 0x21,
	} },
	{ 0x4ad400, 0x92d40, {
		0x2b, 0x67, 0x57, 0x1a, 0x01, 0xab, 0x7a, 0x27,
		0x2c, 0xcb, 0x91, 0x47, 0xbe, 0xd9, 0xfc, 0xc3,
		0xae, 0x59, 0x1f, 0x9a, 0xf3, 0xd0, 0x98, 0x3d,
		0x8f, 0xf0, 0xc3, 0xb8, 0x1e, 0x29, 0x53, 0x2f,
	} },
	{ 0x5bd400, 0x3a6b0, {
		0xa5, 0xc7, 0x43, 0xcf, 0x8d, 0xc2, 0x6b, 0x44,
		0x5e, 0x68, 0xfa, 0xae, 0xef, 0x0c, 0x51, 0x6a,
		0x90, 0x78, 0x45, 0xcd, 0x3b, 0xd4, 0x53, 0x06,
		0x42, 0xf3, 0xb1, 0x5a, 0x3b, 0xa7, 0x30, 0xd7,
	} },
};

/* EEA V930 (2025-05-10), WMMCU 20240715114344a and N9 20240715114430.
 * The first, size-distinct WMMCU transfer pins all four digests.
 */
static const struct cn_window eea_windows[] = {
	{ 0x380000, 0x7d210, {
		0x55, 0x98, 0xb7, 0xd1, 0x06, 0x6f, 0x4f, 0x3d,
		0xd0, 0x3b, 0x4e, 0x33, 0x60, 0xc2, 0x02, 0xb0,
		0x9a, 0x2a, 0xc6, 0xdc, 0x0a, 0x9b, 0x69, 0x5d,
		0x92, 0xd0, 0xb2, 0xa3, 0xf3, 0x73, 0xd2, 0x77,
	} },
	{ 0x4954e0, 0x10, {
		0x9a, 0xdf, 0x25, 0x99, 0x41, 0x87, 0xc7, 0x21,
		0xb4, 0x59, 0xaa, 0x44, 0xcb, 0x42, 0x20, 0x19,
		0x73, 0xa6, 0x8e, 0xa0, 0x24, 0xbe, 0xea, 0xfe,
		0x00, 0xf7, 0x14, 0x78, 0xfa, 0xd6, 0x14, 0xc9,
	} },
	{ 0x4ad400, 0x95800, {
		0x76, 0x59, 0xa7, 0x1f, 0xd0, 0x90, 0x45, 0xb2,
		0xf4, 0x70, 0xa3, 0x63, 0x92, 0xcb, 0x3a, 0xfd,
		0x26, 0xeb, 0x88, 0x78, 0xbf, 0x65, 0x26, 0xf7,
		0xca, 0x0b, 0x12, 0x71, 0x25, 0x40, 0xb4, 0x15,
	} },
	{ 0x5bd400, 0x3b630, {
		0x9d, 0xd4, 0x68, 0x03, 0x56, 0xdb, 0x73, 0xd8,
		0xd8, 0xfe, 0x62, 0xf8, 0x4c, 0xb0, 0x21, 0x48,
		0x46, 0xfd, 0xdf, 0x02, 0x34, 0xa8, 0xd9, 0x3f,
		0x5e, 0xb8, 0x68, 0x17, 0x29, 0x09, 0xdc, 0x11,
	} },
};

/* Reserve only the named WLAN windows. The rest of CONNSYS EMI
 * remains unmapped by this driver. Never overlap another owner.
 */
int mt6877_conn_emi_claim(struct mt6877_conn *c)
{
	unsigned int i;

	BUILD_BUG_ON(ARRAY_SIZE(eea_windows) != ARRAY_SIZE(windows));
	if (c->size != 0x780000 || c->emi < 0x50000000 ||
	    c->emi > 0x90000000ULL - c->size || !IS_ALIGNED(c->emi, SZ_1M))
		return -ERANGE;
	if (!devm_request_mem_region(c->dev, c->emi + CN_CMD_OFFSET,
				      CN_CMD_LEN, "WIFI-SW-WFDMA"))
		return -EBUSY;
	for (i = 0; i < ARRAY_SIZE(windows); i++) {
		const struct cn_window *w = &windows[i];
		const struct cn_window *eea = &eea_windows[i];
		unsigned int len = max(w->len, eea->len);

		if (w->offset != eea->offset || w->offset >= c->size ||
		    !w->len || !eea->len || len > c->size - w->offset ||
		    (!i && w->len == eea->len))
			return -ERANGE;
		if (!devm_request_mem_region(c->dev, c->emi + w->offset,
					      len, "WIFI-FW"))
			return -EBUSY;
	}
	return 0;
}

static int cn_validate(const struct cn_window *w, const u8 *buf)
{
	struct crypto_shash *tfm;
	struct shash_desc *desc;
	u8 hash[SHA256_DIGEST_SIZE];
	int ret = -ENOMEM;

	tfm = crypto_alloc_shash("sha256", 0, 0);
	if (IS_ERR(tfm))
		return PTR_ERR(tfm);
	if (crypto_shash_digestsize(tfm) != sizeof(hash)) {
		ret = -EINVAL;
		goto out;
	}
	desc = kzalloc(sizeof(*desc) + crypto_shash_descsize(tfm), GFP_KERNEL);
	if (!desc)
		goto out;
	desc->tfm = tfm;
	desc->flags = CRYPTO_TFM_REQ_MAY_SLEEP;
	ret = crypto_shash_digest(desc, buf, w->len, hash);
	if (!ret && memcmp(hash, w->digest, sizeof(hash)))
		ret = -EBADMSG;
	kzfree(desc);
out:
	crypto_free_shash(tfm);
	return ret;
}

/* power_lock remains held until the copy is complete. Check and send
 * the same private bytes, even if the WLAN staging buffer is recycled.
 */
int mt6877_conn_copy_fw(struct mt6877_conn *c, unsigned int offset,
			 const void *data, size_t len)
{
	const struct cn_window *w;
	void __iomem *dst;
	bool eea;
	u8 *buf;
	int ret;

	if (IS_ERR_OR_NULL(data) || !c->gate || c->gate_failed ||
	    c->size != 0x780000 || offset >= c->size || len > c->size - offset)
		return -EINVAL;
	if (c->fw_step >= ARRAY_SIZE(windows))
		return -EALREADY;
	eea = c->fw_step ? c->fw_eea : len == eea_windows[0].len;
	w = eea ? &eea_windows[c->fw_step] : &windows[c->fw_step];
	if (w->offset != offset || w->len != len)
		return -EPERM;
	buf = kvmalloc(len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	memcpy(buf, data, len);
	ret = cn_validate(w, buf);
	if (ret)
		goto out;
	dst = ioremap(c->emi + offset, len);
	if (!dst) {
		ret = -ENOMEM;
		goto out;
	}
	if (READ_ONCE(c->oc)) {
		ret = -EIO;
	} else {
		memcpy_toio(dst, buf, len);
		mb();
		if (!c->fw_step)
			c->fw_eea = eea;
		c->fw_step++;
	}
	iounmap(dst);
out:
	kvfree_sensitive(buf, len);
	return ret;
}
