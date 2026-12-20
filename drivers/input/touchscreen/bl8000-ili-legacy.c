// SPDX-License-Identifier: GPL-2.0-only
/* Main BL8000 Ilitek panel, volatile AP43 firmware. */
#include <asm/unaligned.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/of_gpio.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/spi/spi.h>
#include "bl8000-ili-report.h"

#define ILI_HEADER 3
#define ILI_LEN (ILI_HEADER + BL8000_ILI_AP43_SIZE)

struct ili_panel {
	struct spi_device *spi;
	struct input_dev *input;
	unsigned int active;
	int reset, avdd;
	u8 *tx;
	u8 *rx;
};

static irqreturn_t ili_interrupt(int irq, void *arg)
{
	struct ili_panel *p = arg;
	struct bl8000_ili_frame frame;
	struct spi_transfer xfer = {
		.tx_buf = p->tx,
		.rx_buf = p->rx,
		.len = ILI_LEN,
	};
	unsigned int i;
	int ret;

	ret = spi_sync_transfer(p->spi, &xfer, 1);
	if (!ret && p->rx[1] != 0xa3)
		ret = -EPROTO;
	if (!ret)
		ret = bl8000_ili_decode_ap43(p->rx + ILI_HEADER,
					    BL8000_ILI_AP43_SIZE,
					    p->active, &frame);
	if (ret) {
		dev_warn_ratelimited(&p->spi->dev, "AP43 read failed: %d, header %6ph\n", ret, p->rx);
		return IRQ_HANDLED;
	}

	for (i = 0; i < BL8000_ILI_SLOTS; i++) {
		bool down = frame.active & BIT(i);

		if (!down && !(frame.released & BIT(i)))
			continue;
		input_mt_slot(p->input, i);
		input_mt_report_slot_state(p->input, MT_TOOL_FINGER, down);
		if (down) {
			input_report_abs(p->input, ABS_MT_POSITION_X, frame.slot[i].x);
			input_report_abs(p->input, ABS_MT_POSITION_Y, frame.slot[i].y);
		}
	}
	p->active = frame.active;
	input_mt_sync_frame(p->input);
	input_sync(p->input);
	return IRQ_HANDLED;
}

/* ICE addressing is little endian. Only the three volatile boot blocks
 * from the BL8000 factory image are supported.
 */
#define ILI_CHUNK 256

static int ili_ice(struct ili_panel *p, u32 addr, const u8 *data, size_t n)
{
	p->tx[0] = 0x82;
	p->tx[1] = 0x25;
	p->tx[2] = addr;
	p->tx[3] = addr >> 8;
	p->tx[4] = addr >> 16;
	if (n)
		memcpy(p->tx + 5, data, n);
	return spi_write(p->spi, p->tx, 5 + n);
}

static int ili_read(struct ili_panel *p, u32 addr, size_t n)
{
	struct spi_transfer x = {
		.tx_buf = p->tx, .rx_buf = p->rx, .len = n + 1,
	};
	int ret = ili_ice(p, addr, NULL, 0);

	if (ret)
		return ret;
	memset(p->tx, 0, n + 1);
	p->tx[0] = 0x83;
	return spi_sync_transfer(p->spi, &x, 1);
}

static int ili_boot(struct ili_panel *p, const struct firmware *fw)
{
	static const struct {
		u32 addr, offset, size, crc;
	} blocks[] = {
		{ 0, 0, 0x14000, 0x2aee7bf0 },
		{ 0x20200, 0x14000, 0x2000, 0x18b40069 },
		{ 0x20000, 0x16000, 0x200, 0x01c8a21a },
	};
	unsigned int i, j;
	int ret;

	if (fw->size != 0x16200)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(blocks); i++) {
		const u8 *src = fw->data + blocks[i].offset;
		u32 len = blocks[i].size - 4;

		if (get_unaligned_be32(src + len) != blocks[i].crc ||
		    crc32_be(~0U, src, len) != blocks[i].crc)
			return -EBADMSG;
	}
	gpio_set_value_cansleep(p->avdd, 1);
	msleep(10);
	gpio_set_value_cansleep(p->reset, 1);
	msleep(10);
	gpio_set_value_cansleep(p->reset, 0);
	msleep(5);
	gpio_set_value_cansleep(p->reset, 1);
	msleep(10);
	ret = ili_ice(p, 0x181062, NULL, 0);
	if (ret)
		return ret;
	ret = ili_read(p, 0x4009c, 4);
	if (ret)
		return ret;
	dev_info(&p->spi->dev, "Ilitek PID %08x\n", get_unaligned_le32(p->rx + 1));
	if (get_unaligned_le16(p->rx + 3) != 0x7807)
		return -ENODEV;

	for (i = 0; i < ARRAY_SIZE(blocks); i++) {
		for (j = 0; j < blocks[i].size; j += ILI_CHUNK) {
			u32 addr = blocks[i].addr + j;
			const u8 *src = fw->data + blocks[i].offset + j;

			ret = ili_ice(p, addr, src, ILI_CHUNK);
			if (ret)
				return ret;
			ret = ili_read(p, addr, ILI_CHUNK);
			if (ret)
				return ret;
			if (memcmp(p->rx + 1, src, ILI_CHUNK)) {
				dev_err(&p->spi->dev, "IRAM mismatch at %#x\n", addr);
				return -EIO;
			}
		}
	}
	ret = ili_ice(p, 0x40050, (const u8[]){ 0x78, 0x98, 0, 0xa0 }, 4);
	if (ret)
		return ret;
	ret = ili_ice(p, 0x40050, (const u8[]){ 0x78, 0x98, 1, 0xa0 }, 4);
	msleep(50);
	memset(p->tx, 0, ILI_LEN);
	p->tx[0] = 0x83;
	return ret;
}

static void ili_off(void *arg)
{
	struct ili_panel *p = arg;

	gpio_set_value_cansleep(p->reset, 0);
	gpio_set_value_cansleep(p->avdd, 0);
}

static int ili_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct ili_panel *p;
	struct input_dev *in;
	const struct firmware *fw;
	struct device_node *np = dev->of_node;
	int ret, irq_gpio, irq;

	if (!of_machine_is_compatible("mediatek,MT6877") || !np ||
	    !of_device_is_compatible(np->parent, "mediatek,mt6765-spi") ||
	    spi->chip_select || spi->max_speed_hz != 10000000 || spi->mode)
		return -ENODEV;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->spi = spi;
	p->tx = devm_kzalloc(dev, ILI_CHUNK + 5, GFP_KERNEL);
	p->rx = devm_kzalloc(dev, ILI_CHUNK + 5, GFP_KERNEL);
	in = devm_input_allocate_device(dev);
	if (!p->tx || !p->rx || !in)
		return -ENOMEM;
	p->input = in;
	p->avdd = of_get_named_gpio(np, "touch,avdd-gpio", 0);
	p->reset = of_get_named_gpio(np, "touch,reset-gpio", 0);
	irq_gpio = of_get_named_gpio(np, "touch,irq-gpio", 0);
	if (p->avdd < 0)
		return p->avdd;
	if (p->reset < 0)
		return p->reset;
	if (irq_gpio < 0)
		return irq_gpio;
	ret = devm_gpio_request_one(dev, irq_gpio, GPIOF_IN, "ili-irq");
	if (ret)
		return ret;
	irq = gpio_to_irq(irq_gpio);
	if (irq < 0)
		return irq;
	ret = devm_gpio_request_one(dev, p->reset, GPIOF_OUT_INIT_LOW, "ili-reset");
	if (ret)
		return ret;
	ret = devm_gpio_request_one(dev, p->avdd, GPIOF_OUT_INIT_LOW, "ili-avdd");
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, ili_off, p);
	if (ret)
		return ret;
	ret = request_firmware_direct(&fw, "bl8000-ili.bin", dev);
	if (ret)
		return ret;
	ret = ili_boot(p, fw);
	release_firmware(fw);
	if (ret) {
		dev_err(dev, "Ilitek boot failed: %d\n", ret);
		return ret;
	}
	dev_info(dev, "Ilitek IRAM verified, IRQ %d\n", irq);
	in->name = "BL8000 Ilitek";
	in->id.bustype = BUS_SPI;
	input_set_abs_params(in, ABS_MT_POSITION_X, 0, 1079, 0, 0);
	input_set_abs_params(in, ABS_MT_POSITION_Y, 0, 2459, 0, 0);
	ret = input_mt_init_slots(in, BL8000_ILI_SLOTS, INPUT_MT_DIRECT);
	if (ret)
		return ret;
	ret = input_register_device(in);
	if (ret)
		return ret;
	return devm_request_threaded_irq(dev, irq, NULL, ili_interrupt,
					 IRQF_ONESHOT | IRQF_TRIGGER_FALLING, dev_name(dev), p);
}

static const struct of_device_id ili_match[] = {
	{ .compatible = "tchip,ilitek" },
	{}
};
MODULE_DEVICE_TABLE(of, ili_match);

static struct spi_driver ili_driver = {
	.driver = {
		.name = "bl8000-ili",
		.of_match_table = ili_match,
	},
	.probe = ili_probe,
};
module_spi_driver(ili_driver);

MODULE_LICENSE("GPL");
