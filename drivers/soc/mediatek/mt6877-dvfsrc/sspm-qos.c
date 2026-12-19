// SPDX-License-Identifier: GPL-2.0
/*
 * QoS v2: Image +0x60e9c, +0x8a2c9c..+0x8a310c, +0x8a34d4,
 * +0x8a3788 and +0x1ba4904. SSPM channel 1 is six words on the wire.
 */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/soc/mediatek/mt6877-sspm.h>

#include "internal.h"

#define QOS_IPI_TX	1
#define QOS_IPI_RX	12
#define QOS_IPI_WORDS	6
#define QOS_SRAM_BYTES	0x100

struct sspm_qos {
	void __iomem *sram;
	void __iomem *bound;
	void __iomem *record;
	struct device *dev;
	struct mutex lock;
	unsigned int events[3];
	u32 event;
};

static struct sspm_qos *qos;

static int qos_ipi_to_sspm_command(struct sspm_qos *q, u32 cmd,
				    u32 arg, u32 size, u32 *reply)
{
	u32 words[QOS_IPI_WORDS] = { cmd, arg, size };
	u32 ack = 0;
	int ret;

	mutex_lock(&q->lock);
	ret = mt6877_sspm_send_compl(QOS_IPI_TX, words, ARRAY_SIZE(words),
				      &ack, 2000);
	mutex_unlock(&q->lock);
	if (ret)
		return ret;
	if (!ack)
		return -EIO;
	if (reply)
		*reply = ack;
	return 0;
}

int mt6877_qos_enable_dvfsrc(void)
{
	struct sspm_qos *q = smp_load_acquire(&qos);

	if (!q)
		return -ENODEV;
	return qos_ipi_to_sspm_command(q, 1, 1, 0, NULL);
}

static int qos_ipi_receive(const u32 *words, size_t count, void *data)
{
	struct sspm_qos *q = data;
	u16 state;

	if (count < 2 || words[0] != 10)
		return -EINVAL;
	if (!q->bound)
		return -ENODEV;
	state = readw(q->bound + 2);
	if (state >= 1 && state <= 4)
		q->events[__ffs(state)]++;
	WRITE_ONCE(q->event, words[1]);
	return 0;
}

static int mtk_qos_probe(struct platform_device *pdev)
{
	struct resource *res;
	struct sspm_qos *q;
	phys_addr_t pa;
	size_t size;
	unsigned int i;
	u32 offset;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	if (!mt6877_sspm_ready())
		return -EPROBE_DEFER;
	if (qos)
		return -EBUSY;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || res->start != 0x11bb00 || resource_size(res) != QOS_SRAM_BYTES)
		return -EINVAL;
	q = devm_kzalloc(&pdev->dev, sizeof(*q), GFP_KERNEL);
	if (!q)
		return -ENOMEM;
	q->dev = &pdev->dev;
	mutex_init(&q->lock);
	q->sram = devm_ioremap_resource(q->dev, res);
	if (IS_ERR(q->sram))
		return PTR_ERR(q->sram);
	for (i = 0; i < QOS_SRAM_BYTES; i += sizeof(u32))
		writel(0, q->sram + i);

	ret = qos_ipi_to_sspm_command(q, 0, 0, 0, NULL);
	if (ret)
		dev_warn(q->dev, "QoS initial command: %d\n", ret);
	ret = qos_ipi_to_sspm_command(q, 11, 1, 0, &offset);
	if (!ret && IS_ALIGNED(offset, 2))
		q->bound = mt6877_sspm_sbuf(offset, 4);
	if (!q->bound)
		dev_warn(q->dev, "no valid bandwidth status record\n");
	ret = mt6877_sspm_register_rx(QOS_IPI_RX, qos_ipi_receive, q);
	if (ret)
		return ret;
	ret = mt6877_sspm_mem(4, &pa, &q->record, &size);
	if (!ret && !upper_32_bits(pa) && size == 0x1000) {
		memset_io(q->record, 0, size);
		wmb();
		ret = qos_ipi_to_sspm_command(q, 16, lower_32_bits(pa), size,
					       NULL);
	} else if (!ret) {
		ret = -ERANGE;
	}
	if (ret)
		dev_warn(q->dev, "QoS record handoff: %d\n", ret);

	smp_store_release(&qos, q);
	return 0;
}

static const struct of_device_id mtk_qos_match[] = {
	{ .compatible = "mediatek,qos-2.0" },
	{ }
};

static struct platform_driver mtk_qos_driver = {
	.probe = mtk_qos_probe,
	.driver = {
		.name = "mt6877-qos",
		.of_match_table = mtk_qos_match,
		.suppress_bind_attrs = true,
	},
};

static int __init mtk_qos_init(void)
{
	return platform_driver_register(&mtk_qos_driver);
}
late_initcall(mtk_qos_init);
