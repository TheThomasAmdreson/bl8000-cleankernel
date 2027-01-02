/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _BL8000_SBP_H
#define _BL8000_SBP_H

/* EEA ccci_mdinit +264e4..+265bc. CXP is a decimal file, 15 bytes
 * at most. Zero *is* an override. A negative sentinel selects the next
 * source. Reject a malformed or overflowing field, never parse a prefix.
 */
static int sbp_cxp(const u8 *p, size_t n, u32 *out)
{
	unsigned int i = 0, start;
	u32 v = 0;
	bool negative;

	if (!n)
		return -ENOENT;
	if (n > 15)
		return -EFBIG;
	while (i < n && (p[i] == ' ' || p[i] == '\t' || p[i] == '\r' || p[i] == '\n'))
		i++;
	negative = i < n && p[i] == '-';
	if (i < n && (negative || p[i] == '+'))
		i++;
	start = i;
	while (i < n && p[i] >= '0' && p[i] <= '9') {
		unsigned int digit = p[i++] - '0';

		if (v > (0x7fffffffU - digit) / 10)
			return -ERANGE;
		v = v * 10 + digit;
	}
	if (start == i)
		return -EBADMSG;
	for (; i < n; i++)
		if (p[i] != '\r' && p[i] != '\n' && p[i] != ' ' && p[i] != '\t' && p[i])
			return -EBADMSG;
	if (negative && v)
		return -ENOENT;
	*out = v;
	return 0;
}

/* EEA libcustom_nvram +d818, one v001 record. libnvram +151c4
 * recognizes an exact record or one with a two-byte file check. Verify
 * the latter in place (+14fec and +166a8). Never manufacture a trailer.
 * MD1 uses word zero (+2632c). Word two belongs to a different modem.
 */
static int sbp_nvm(const u8 *p, size_t n, u32 *out)
{
	unsigned int i;
	u32 v;
	u8 check = 0;

	if (n != 24 && n != 26)
		return -EMSGSIZE;
	if (n == 26) {
		for (i = 0; i < 24; i++)
			check = (i & 1) ? check ^ p[i] : check + p[i];
		if (p[24] != 0xaa || p[25] != check)
			return -EBADMSG;
	}
	v = get_unaligned_le32(p);
	if (!v || v > 0x7fffffffU)
		return -ENOENT;
	*out = v;
	return 0;
}

#endif
