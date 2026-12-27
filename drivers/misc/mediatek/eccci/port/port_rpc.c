// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * BL8000 native CCCI RPC. Image +914640..9161bc and jump table
 * +1a41f6c. Only the verified board resources are reachable from MD1.
 */
#include <linux/arm-smccc.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/of_gpio.h>
#include <linux/soc/mediatek/mt6877-md.h>
#include <linux/soc/mediatek/mt6877-sim.h>
#include <asm/unaligned.h>
#include "modem_sys.h"
#include "ccci_auxadc.h"
#include "bl8000-lk.h"
#ifdef CONFIG_MTK_NET_CCMNI
#include "bl8000-ccmni.h"
#endif

#define RPC_RESPONSE	0xffff0000U
#define RPC_MAX_BYTES	2048
#define RPC_MAX_ARGS	6
#define RPC_BAD_ARG	(-2)
#define RPC_FAIL	(-5)

struct rpc_packet {
	struct ccci_header h;
	u32 op, count;
	u8 args[];
} __packed;

struct arg {
	const u8 *data;
	u32 len;
};

static const struct rf_line {
	const char *name;
	const char *property;
	unsigned int index;
} rf[] = {
	{ "GPIO_FDD_Band_Support_Detection_1", "GPIO_FDD_BAND_SUPPORT_DETECT_1ST_PIN", 71 },
	{ "GPIO_FDD_Band_Support_Detection_2", "GPIO_FDD_BAND_SUPPORT_DETECT_2ND_PIN", 72 },
};

/* +1ddf4c8 has eleven names, but overlays bind only these two FDD
 * inputs. Never use an MD-provided value as a Linux GPIO number. */
static int rf_pin(const struct rf_line *line, bool sample)
{
	struct device_node *np, *pio;
	enum of_gpio_flags flags = 0;
	struct gpio_chip *chip;
	struct gpio_desc *desc;
	int gpio, ret = RPC_FAIL;

	np = of_find_node_by_path("/gpio_usage_mapping");
	pio = of_find_node_by_path("/pinctrl");
	if (!np || !pio || !of_device_is_available(pio) ||
	    !of_device_is_compatible(pio, "mediatek,mt6877-pinctrl") ||
	    !of_device_is_compatible(np, "mediatek,gpio_usage_mapping"))
		goto put;
	gpio = of_get_named_gpio_flags(np, line->property, 0, &flags);
	if (gpio < 0 || flags)
		goto put;
	desc = gpio_to_desc(gpio);
	chip = desc ? gpiod_to_chip(desc) : NULL;
	if (!chip || chip->of_node != pio || chip->ngpio <= line->index ||
	    chip->base + line->index != gpio || !chip->get)
		goto put;
	if (!sample) {
		ret = line->index;
	} else if (gpiod_get_direction(desc) == 1) {
		ret = gpiod_get_raw_value_cansleep(desc);
		if (ret < 0)
			ret = RPC_FAIL;
	}
put:
	of_node_put(pio);
	of_node_put(np);
	return ret;
}

static int pin_number(const u8 *name, unsigned int length)
{
	unsigned int i;
	int pin, ret;

	if (!length || length > 64)
		return RPC_BAD_ARG;
	for (i = 0; i < ARRAY_SIZE(rf); i++) {
		size_t n = strlen(rf[i].name);

		if (length >= n && !memcmp(name, rf[i].name, n) &&
		    !memchr_inv(name + n, 0, length - n))
			return rf_pin(&rf[i], false);
	}
	ret = mt6877_sim_gpio((const char *)name, length, &pin);
	return ret ?: pin;
}

static int pin_level(u32 pin)
{
	int level;
	unsigned int i;

	if (pin == 176)
		return mt6877_sim_hotplug_raw(&level) ? RPC_FAIL : level;
	for (i = 0; i < ARRAY_SIZE(rf); i++)
		if (pin == rf[i].index)
			return rf_pin(&rf[i], true);
	return RPC_FAIL;
}

/* Packed requests are 157 or 425 bytes, including arrays of 34-byte
 * names. Image +914b94/+914b9c, offsets +153/+421 contain a count
 * of repetitions of the same cached ADC value. No extra conversions. */
static int board_query(const struct arg *in, u32 *out)
{
	const u8 *p = in->data, *names, *numbers;
	unsigned int count, mask, valid, i;
	int adc;

	if (in->len == 157) {
		count = 3;
		mask = p[0];
		valid = p[1];
		names = p + 2;
	} else if (in->len == 425) {
		count = 10;
		mask = get_unaligned_le16(p);
		valid = get_unaligned_le16(p + 2);
		names = p + 4;
	} else {
		return -EINVAL;
	}
	numbers = names + 34 * count;
	memset(out, 0x0f, (2 * count + 2) * sizeof(u32));
	for (i = 0; i < count; i++) {
		u32 pin;
		int value;

		if (!(valid & BIT(i)))
			continue;
		if (mask & BIT(0)) {
			value = pin_number(names + 34 * i, 34);
			if (value < 0)
				continue;
			out[i] = pin = value;
		} else {
			pin = get_unaligned_le32(numbers + 4 * i);
		}
		if (mask & BIT(1)) {
			value = pin_level(pin);
			if (value >= 0)
				out[count + i] = value;
		}
	}
	adc = ccci_get_adc_num();
	if (adc >= 0 && mask & BIT(4))
		out[2 * count] = adc;
	if (adc >= 0 && mask & BIT(5)) {
		u32 n = get_unaligned_le32(p + in->len - 4);
		int raw = ccci_get_adc_val();

		if (raw < 0 || (raw && n > U32_MAX / (u32)raw))
			return -ERANGE;
		out[2 * count + 1] = n * raw;
	}
	return (2 * count + 2) * sizeof(u32);
}

static int unpack(const struct rpc_packet *pkt, u32 bytes, struct arg *args)
{
	const u8 *p = pkt->args;
	unsigned int i;
	u32 left;

	if (bytes < sizeof(*pkt) || bytes > RPC_MAX_BYTES ||
	    pkt->count > RPC_MAX_ARGS ||
	    pkt->h.reserved >= ((pkt->op == 0x400f || pkt->op == 0x4010) ? 5 : 3) ||
	    (pkt->op & RPC_RESPONSE))
		return -EBADMSG;
	left = bytes - sizeof(*pkt);
	for (i = 0; i < pkt->count; i++) {
		u32 len;

		if (left < 4)
			return -EBADMSG;
		len = get_unaligned_le32(p);
		p += 4;
		left -= 4;
		if (len > left || ALIGN(len, 4) > left)
			return -EBADMSG;
		args[i].data = p;
		args[i].len = len;
		p += ALIGN(len, 4);
		left -= ALIGN(len, 4);
	}
	return 0;
}

static int reply(const struct rpc_packet *rx, const struct arg *args, u32 count)
{
	struct sk_buff *skb;
	struct rpc_packet *tx;
	unsigned int i, len = sizeof(*tx);
	u8 *p;
	int ret;

	for (i = 0; i < count; i++) {
		if (args[i].len > RPC_MAX_BYTES)
			return -EMSGSIZE;
		len += 4 + ALIGN(args[i].len, 4);
	}
	if (len > RPC_MAX_BYTES)
		return -EMSGSIZE;
	skb = ccci_alloc_skb(len, 1, 1);
	if (!skb)
		return -ENOMEM;
	tx = (struct rpc_packet *)skb_put(skb, len);
	memset(tx, 0, len);
	tx->h.data[0] = rx->h.data[0];
	tx->h.data[1] = len;
	tx->h.channel = CCCI_RPC_TX;
	tx->h.reserved = rx->h.reserved;
	tx->op = rx->op | RPC_RESPONSE;
	tx->count = count;
	p = tx->args;
	for (i = 0; i < count; i++) {
		put_unaligned_le32(args[i].len, p);
		memcpy(p + 4, args[i].data, args[i].len);
		p += 4 + ALIGN(args[i].len, 4);
	}
	ret = bl8000_md_start_permit(0);
	if (!ret)
		ret = ccci_hif_send_skb(CCIF_HIF_ID, 1, skb, 1, 1);
	if (ret)
		ccci_free_skb(skb);
	return ret;
}

/* ccci_rpcd +7c28, vendor/build.prop. Expose only the immutable radio
 * settings actually supplied for BL8000. No general property service. */
static const char *radio_property(const struct arg *arg)
{
	static const struct {
		const char *key, *value;
	} props[] = {
		{ "ro.telephony.sim.count", "2" },
		{ "ro.vendor.radio.max.multisim", "dsds" },
		{ "ro.vendor.mtk_sim_hot_swap_common_slot", "1" },
		{ "ro.vendor.mtk_sim_card_onoff", "3" },
		{ "ro.vendor.mtk_protocol1_rat_config", "N/C/Lf/Lt/W/G" },
		{ "ro.vendor.mtk_eccci_c2k", "1" },
		{ "ro.vendor.mtk_md_world_mode_support", "1" },
		{ "ro.vendor.mtk_world_phone_policy", "0" },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(props); i++) {
		size_t len = strlen(props[i].key);

		if (arg->len >= len && !memcmp(arg->data, props[i].key, len) &&
		    !memchr_inv(arg->data + len, 0, arg->len - len))
			return props[i].value;
	}
	return "";
}

int bl8000_md_rpc(struct sk_buff *skb)
{
	const struct rpc_packet *rx = (const struct rpc_packet *)skb->data;
	struct arg in[RPC_MAX_ARGS] = {};
	u32 data[22], n = 2;
	int result[3] = { RPC_BAD_ARG, RPC_BAD_ARG, RPC_BAD_ARG };
	struct arg args[3] = {
		{ (const u8 *)&result[0], 4 }, { (const u8 *)&result[1], 4 },
		{ (const u8 *)&result[2], 4 },
	};
	int val, ret;

	ret = unpack(rx, skb->len, in);
	if (ret)
		return ret;
	switch (rx->op) {
	case 0x4001: /* legacy TDD lookup */
	case 0x4002:
	case 0x4003:
		if (rx->count < 2 || !in[0].len)
			break;
		val = RPC_FAIL;
		if (rx->op == 0x4002)
			val = pin_number(in[0].data, in[0].len);
		else if (rx->op == 0x4003 && ccci_get_adc_num() >= 0)
			val = ccci_get_adc_num();
		result[0] = result[1] = val;
		break;
	case 0x4004: /* +914a98, no AP EMI clock response on BL8000 */
		n = 3;
		if (!rx->count)
			result[0] = result[1] = result[2] = RPC_FAIL;
		break;
	case 0x4005:
		if (rx->count < 3 || !in[0].len || in[2].len != 4)
			break;
		ret = mt6877_sim_eint_attr((const char *)in[0].data, in[0].len,
					   get_unaligned_le32(in[2].data), &val);
		result[0] = ret;
		result[1] = ret ?: val;
		break;
	case 0x4006:
	case 0x4007:
		if (rx->count != 1 || in[0].len != 4)
			break;
		val = rx->op == 0x4006 ?
			pin_level(get_unaligned_le32(in[0].data)) : ccci_get_adc_val();
		result[0] = result[1] = val < 0 ? RPC_FAIL : val;
		break;
	case 0x4009:
		if (rx->count != 1)
			break;
		ret = board_query(&in[0], data);
		if (ret > 0) {
			result[0] = 0;
			args[1].data = (const u8 *)data;
			args[1].len = ret;
		}
		break;
	case 0x400d:
		if (rx->count != 1 || in[0].len != 8)
			break;
#ifdef CONFIG_MTK_NET_CCMNI
		ret = bl8000_ccmni_remap(get_unaligned_le32(in[0].data),
					 get_unaligned_le32(in[0].data + 4));
		result[0] = result[1] = ret ? RPC_FAIL : 0;
#else
		result[0] = result[1] = RPC_FAIL;
#endif
		break;
	case 0x400e:
		if (rx->count != 1 || in[0].len != 66)
			break;
		/* +914cd4, +916654. No mediatek,md_attr_node in the
		 * BL8000 tree. Keep the firmware's exact not-found bytes. */
		memset(data, 0x0f, 68);
		result[0] = 0;
		args[1].data = (const u8 *)data;
		args[1].len = 68;
		break;
	case 0x400f:
		if (rx->count && in[0].len) {
			const char *value = radio_property(&in[0]);

			result[0] = strlen(value);
			args[1].data = (const u8 *)value;
			args[1].len = result[0] + 1;
		}
		break;
	case 0x4010:
		/* ccci_rpcd +69d0, +791c..7998, +7c2c. This pair
		 * reports an unavailable selector. It does NOT select
		 * or program SAR table zero. */
		result[0] = result[1] = 0;
		break;
	case 0x4012:
		if (rx->count == 1) {
			struct arm_smccc_res r;

			/* +914d30..+914d88: fixed platform entropy service.
			 * No caller-provided service IDs or arguments. */
			arm_smccc_smc(0xc200026a, 0x74726e67, 0, 0, 0, 0, 0, 0, &r);
			result[0] = 0;
			result[1] = lower_32_bits(r.a0);
		}
		break;
	case 0x4013:
		return reply(rx, in, rx->count);
	default:
		/* +915084. Do not synthesize a SAR profile, a property
		 * database, or commands for unrelated hardware. */
		n = 1;
		result[0] = -1;
		break;
	}
	return reply(rx, args, n);
}
