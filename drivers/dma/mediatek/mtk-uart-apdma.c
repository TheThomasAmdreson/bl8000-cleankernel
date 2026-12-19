// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek UART APDMA virtual FIFO controller on MT6877.
 * See Documentation/bl8000/uart.rst for the register sequence.
 */
#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_dma.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>

#include "../virt-dma.h"

#define VFF_INT_FLAG		0x00
#define VFF_INT_EN		0x04
#define VFF_EN			0x08
#define VFF_RST			0x0c
#define VFF_STOP		0x10
#define VFF_FLUSH		0x14
#define VFF_ADDR		0x1c
#define VFF_LEN			0x24
#define VFF_THRE		0x28
#define VFF_WPT			0x2c
#define VFF_RPT			0x30
#define VFF_VALID_SIZE		0x3c
#define VFF_LEFT_SIZE		0x40
#define VFF_DEBUG_STATUS	0x50
#define VFF_ADDR_HIGH		0x54
#define VFF_PTR_MASK		GENMASK(15, 0)
#define VFF_PTR_WRAP		BIT(16)
#define VFF_INT_RX		0x03
#define VFF_INT_TX		0x01
#define VFF_POLL_US		10
#define VFF_TIMEOUT_US		100

struct mtk_uart_apdma {
	struct dma_device ddev;
	struct clk *clk;
	u32 addr_bits;
};

struct mtk_uart_apdma_desc {
	struct virt_dma_desc vd;
	dma_addr_t addr;
	u32 len;
	enum dma_transfer_direction dir;
};

struct mtk_uart_apdma_chan {
	struct virt_dma_chan vc;
	struct dma_slave_config config;
	struct mtk_uart_apdma_desc *active;
	void __iomem *base;
	int irq;
	u32 residue;
	dma_cookie_t residue_cookie;
	bool paused;
	bool tx_waiting;
};

static inline struct mtk_uart_apdma_chan *to_mtk_chan(struct dma_chan *chan)
{
	return container_of(to_virt_chan(chan), struct mtk_uart_apdma_chan, vc);
}

static inline struct mtk_uart_apdma *to_mtk_dma(struct dma_chan *chan)
{
	return container_of(chan->device, struct mtk_uart_apdma, ddev);
}

static void mtk_uart_apdma_desc_free(struct virt_dma_desc *vd)
{
	kfree(container_of(vd, struct mtk_uart_apdma_desc, vd));
}

static int mtk_uart_apdma_slave_config(struct dma_chan *chan,
					struct dma_slave_config *config)
{
	struct mtk_uart_apdma_chan *c = to_mtk_chan(chan);
	unsigned long flags;

	spin_lock_irqsave(&c->vc.lock, flags);
	if (c->active) {
		spin_unlock_irqrestore(&c->vc.lock, flags);
		return -EBUSY;
	}
	c->config = *config;
	spin_unlock_irqrestore(&c->vc.lock, flags);
	return 0;
}

static struct dma_async_tx_descriptor *
mtk_uart_apdma_prep_slave_sg(struct dma_chan *chan, struct scatterlist *sg,
			     unsigned int nents, enum dma_transfer_direction dir,
			     unsigned long flags, void *context)
{
	struct mtk_uart_apdma_chan *c = to_mtk_chan(chan);
	struct mtk_uart_apdma_desc *desc;
	u32 window;

	if (nents != 1 || !sg || !sg_dma_len(sg))
		return NULL;
	if (dir == DMA_DEV_TO_MEM)
		window = c->config.src_port_window_size;
	else if (dir == DMA_MEM_TO_DEV)
		window = c->config.dst_port_window_size;
	else
		return NULL;
	if (!window || window > VFF_PTR_MASK || sg_dma_len(sg) > window)
		return NULL;

	desc = kzalloc(sizeof(*desc), GFP_NOWAIT);
	if (!desc)
		return NULL;
	desc->addr = sg_dma_address(sg);
	desc->len = sg_dma_len(sg);
	desc->dir = dir;
	return vchan_tx_prep(&c->vc, &desc->vd, flags);
}

static enum dma_status mtk_uart_apdma_tx_status(struct dma_chan *chan,
						dma_cookie_t cookie,
						struct dma_tx_state *state)
{
	struct mtk_uart_apdma_chan *c = to_mtk_chan(chan);
	enum dma_status status;
	unsigned long flags;

	spin_lock_irqsave(&c->vc.lock, flags);
	status = dma_cookie_status(chan, cookie, state);
	/* The serial completion callback needs the residue after completion. */
	if (cookie == c->residue_cookie)
		dma_set_residue(state, c->residue);
	spin_unlock_irqrestore(&c->vc.lock, flags);
	return status;
}

/* Once programmed, the FIFO base and both hardware cursors survive
 * descriptor completions. A descriptor describes one span of the ring.
 */
static void mtk_uart_apdma_init_fifo(struct mtk_uart_apdma_chan *c)
{
	struct mtk_uart_apdma_desc *desc = c->active;
	struct mtk_uart_apdma *dma = to_mtk_dma(&c->vc.chan);
	bool rx = desc->dir == DMA_DEV_TO_MEM;
	u32 size = rx ? c->config.src_port_window_size :
			c->config.dst_port_window_size;

	if (readl(c->base + VFF_LEN))
		return;
	writel(lower_32_bits(desc->addr), c->base + VFF_ADDR);
	writel(size, c->base + VFF_LEN);
	writel(rx ? (size * 3) / 4 : size, c->base + VFF_THRE);
	writel(0, c->base + (rx ? VFF_RPT : VFF_WPT));
	writel(rx ? VFF_INT_RX : 0, c->base + VFF_INT_FLAG);
	if (dma->addr_bits > 32)
		writel(upper_32_bits(desc->addr), c->base + VFF_ADDR_HIGH);
}

static void mtk_uart_apdma_post_tx(struct mtk_uart_apdma_chan *c)
{
	u32 size = c->config.dst_port_window_size;
	u32 wpt;

	if (readl(c->base + VFF_LEFT_SIZE) < c->active->len) {
		c->tx_waiting = true;
		writel(VFF_INT_TX, c->base + VFF_INT_EN);
		return;
	}
	c->tx_waiting = false;
	wpt = readl(c->base + VFF_WPT) + c->active->len;
	if ((wpt & VFF_PTR_MASK) == size)
		wpt = ~wpt & VFF_PTR_WRAP;
	writel(wpt, c->base + VFF_WPT);
	writel(VFF_INT_TX, c->base + VFF_INT_EN);
	if (!readl(c->base + VFF_FLUSH))
		writel(1, c->base + VFF_FLUSH);
}

/* Caller holds vc.lock. The active descriptor stays on desc_issued. */
static void mtk_uart_apdma_start(struct mtk_uart_apdma_chan *c)
{
	struct virt_dma_desc *vd;
	bool rx;

	if (c->active || c->paused)
		return;
	vd = vchan_next_desc(&c->vc);
	if (!vd)
		return;
	c->active = container_of(vd, struct mtk_uart_apdma_desc, vd);
	rx = c->active->dir == DMA_DEV_TO_MEM;
	mtk_uart_apdma_init_fifo(c);
	if (rx)
		writel(VFF_INT_RX, c->base + VFF_INT_EN);
	writel(1, c->base + VFF_EN);
	if (readl(c->base + VFF_EN) != 1)
		dev_err_ratelimited(c->vc.chan.device->dev,
				    "UART DMA channel %d enable failed\n",
				    c->vc.chan.chan_id);
	if (!rx)
		mtk_uart_apdma_post_tx(c);
}

static void mtk_uart_apdma_issue_pending(struct dma_chan *chan)
{
	struct mtk_uart_apdma_chan *c = to_mtk_chan(chan);
	unsigned long flags;

	spin_lock_irqsave(&c->vc.lock, flags);
	if (vchan_issue_pending(&c->vc))
		mtk_uart_apdma_start(c);
	spin_unlock_irqrestore(&c->vc.lock, flags);
}

static bool mtk_uart_apdma_complete_rx(struct mtk_uart_apdma_chan *c)
{
	u32 size = c->config.src_port_window_size;
	u32 rpt, wpt, received;

	writel(VFF_INT_RX, c->base + VFF_INT_FLAG);
	if (!readl(c->base + VFF_VALID_SIZE))
		return false;
	writel(0, c->base + VFF_EN);
	writel(0, c->base + VFF_INT_EN);
	rpt = readl(c->base + VFF_RPT);
	wpt = readl(c->base + VFF_WPT);
	received = (wpt & VFF_PTR_MASK) - (rpt & VFF_PTR_MASK);
	if ((wpt ^ rpt) & VFF_PTR_WRAP)
		received += size;

	if (received > c->active->len) {
		dev_err_ratelimited(c->vc.chan.device->dev,
				    "invalid UART DMA pointers %#x/%#x\n", rpt, wpt);
		received = 0;
	}
	c->residue = c->active->len - received;
	writel(wpt, c->base + VFF_RPT);
	return true;
}

static irqreturn_t mtk_uart_apdma_irq_handler(int irq, void *data)
{
	struct mtk_uart_apdma_chan *c = data;
	struct mtk_uart_apdma_desc *desc;
	unsigned long flags;

	spin_lock_irqsave(&c->vc.lock, flags);
	desc = c->active;
	if (!desc || c->paused)
		goto out;

	if (desc->dir == DMA_DEV_TO_MEM) {
		if (!mtk_uart_apdma_complete_rx(c))
			goto out;
	} else {
		/* TX interrupt flags clear on zero, RX flags clear on one. */
		writel(0, c->base + VFF_INT_FLAG);
		if (c->tx_waiting) {
			mtk_uart_apdma_post_tx(c);
			goto out;
		}
		writel(0, c->base + VFF_INT_EN);
		writel(0, c->base + VFF_EN);
		c->residue = 0;
	}
	c->residue_cookie = desc->vd.tx.cookie;
	c->active = NULL;
	list_del(&desc->vd.node);
	vchan_cookie_complete(&desc->vd);
	mtk_uart_apdma_start(c);
out:
	spin_unlock_irqrestore(&c->vc.lock, flags);
	return IRQ_HANDLED;
}

static int mtk_uart_apdma_alloc_chan_resources(struct dma_chan *chan)
{
	struct mtk_uart_apdma_chan *c = to_mtk_chan(chan);
	struct device *dev = chan->device->dev;
	u32 value;
	int ret;

	ret = pm_runtime_get_sync(dev);
	if (ret < 0) {
		pm_runtime_put_noidle(dev);
		return ret;
	}

	writel(0, c->base + VFF_ADDR);
	writel(0, c->base + VFF_THRE);
	writel(0, c->base + VFF_LEN);
	writel(1, c->base + VFF_RST);
	ret = readl_poll_timeout(c->base + VFF_EN, value, !value,
				 VFF_POLL_US, VFF_TIMEOUT_US);
	if (ret)
		goto put_pm;
	c->paused = false;
	c->residue_cookie = 0;
	ret = request_irq(c->irq, mtk_uart_apdma_irq_handler, 0,
			  "mtk_uart_apdma", c);
	if (ret)
		goto put_pm;
	if (to_mtk_dma(chan)->addr_bits > 32)
		writel(0, c->base + VFF_ADDR_HIGH);
	return 0;

put_pm:
	pm_runtime_put_sync(dev);
	return ret;
}

static int mtk_uart_apdma_device_pause(struct dma_chan *chan)
{
	struct mtk_uart_apdma_chan *c = to_mtk_chan(chan);
	unsigned long flags;

	spin_lock_irqsave(&c->vc.lock, flags);
	c->paused = true;
	writel(0, c->base + VFF_EN);
	writel(0, c->base + VFF_INT_EN);
	spin_unlock_irqrestore(&c->vc.lock, flags);
	return 0;
}

static int mtk_uart_apdma_terminate_all(struct dma_chan *chan)
{
	struct mtk_uart_apdma_chan *c = to_mtk_chan(chan);
	struct device *dev = chan->device->dev;
	unsigned long flags;
	u32 value;
	int ret;
	LIST_HEAD(head);

	/* DMAengine also allows terminate_async from an interrupt. */
	spin_lock_irqsave(&c->vc.lock, flags);
	writel(1, c->base + VFF_FLUSH);
	ret = readl_poll_timeout_atomic(c->base + VFF_FLUSH, value, value != 1,
					VFF_POLL_US, VFF_TIMEOUT_US);
	if (ret)
		dev_warn_ratelimited(dev, "flush timed out, status %#x\n",
				     readl(c->base + VFF_DEBUG_STATUS));
	writel(1, c->base + VFF_STOP);
	ret = readl_poll_timeout_atomic(c->base + VFF_EN, value, !value,
					VFF_POLL_US, VFF_TIMEOUT_US);
	if (ret) {
		dev_err_ratelimited(dev, "stop timed out, status %#x\n",
				    readl(c->base + VFF_DEBUG_STATUS));
		writel(0, c->base + VFF_EN);
	}
	writel(0, c->base + VFF_STOP);
	writel(0, c->base + VFF_INT_EN);
	writel(c->config.direction == DMA_DEV_TO_MEM ? VFF_INT_RX : 0,
	       c->base + VFF_INT_FLAG);

	c->active = NULL;
	c->paused = false;
	c->tx_waiting = false;
	vchan_get_all_descriptors(&c->vc, &head);
	spin_unlock_irqrestore(&c->vc.lock, flags);
	vchan_dma_desc_free_list(&c->vc, &head);
	return 0;
}

static void mtk_uart_apdma_synchronize(struct dma_chan *chan)
{
	struct mtk_uart_apdma_chan *c = to_mtk_chan(chan);

	synchronize_irq(c->irq);
	vchan_synchronize(&c->vc);
}

static void mtk_uart_apdma_free_chan_resources(struct dma_chan *chan)
{
	struct mtk_uart_apdma_chan *c = to_mtk_chan(chan);

	if (c->active)
		mtk_uart_apdma_terminate_all(chan);
	free_irq(c->irq, c);
	vchan_synchronize(&c->vc);
	vchan_free_chan_resources(&c->vc);
	pm_runtime_put_sync(chan->device->dev);
}

static int mtk_uart_apdma_runtime_suspend(struct device *dev)
{
	struct mtk_uart_apdma *dma = dev_get_drvdata(dev);

	clk_disable_unprepare(dma->clk);
	return 0;
}

static int mtk_uart_apdma_runtime_resume(struct device *dev)
{
	struct mtk_uart_apdma *dma = dev_get_drvdata(dev);

	return clk_prepare_enable(dma->clk);
}

static int __maybe_unused mtk_uart_apdma_suspend(struct device *dev)
{
	if (pm_runtime_suspended(dev))
		return 0;
	return mtk_uart_apdma_runtime_suspend(dev);
}

static int __maybe_unused mtk_uart_apdma_resume(struct device *dev)
{
	if (pm_runtime_suspended(dev))
		return 0;
	return mtk_uart_apdma_runtime_resume(dev);
}

static const struct dev_pm_ops mtk_uart_apdma_pm_ops = {
	SET_RUNTIME_PM_OPS(mtk_uart_apdma_runtime_suspend,
			   mtk_uart_apdma_runtime_resume, NULL)
	SET_SYSTEM_SLEEP_PM_OPS(mtk_uart_apdma_suspend, mtk_uart_apdma_resume)
};

static void mtk_uart_apdma_free_channels(struct mtk_uart_apdma *dma)
{
	struct dma_chan *chan, *next;

	list_for_each_entry_safe(chan, next, &dma->ddev.channels, device_node) {
		list_del(&chan->device_node);
		tasklet_kill(&to_virt_chan(chan)->task);
	}
}

static void mtk_uart_apdma_disable_pm(struct device *dev)
{
	pm_runtime_disable(dev);
	if (!pm_runtime_status_suspended(dev))
		mtk_uart_apdma_runtime_suspend(dev);
	pm_runtime_set_suspended(dev);
}

static int mtk_uart_apdma_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mtk_uart_apdma *dma;
	struct dma_device *ddev;
	u32 requests = 8;
	unsigned int i;
	int ret;

	dma = devm_kzalloc(dev, sizeof(*dma), GFP_KERNEL);
	if (!dma)
		return -ENOMEM;
	dma->clk = devm_clk_get(dev, NULL);
	if (IS_ERR(dma->clk))
		return PTR_ERR(dma->clk);

	dma->addr_bits = 32;
	of_property_read_u32(dev->of_node, "dma-bits", &dma->addr_bits);
	if (dma->addr_bits < 32 || dma->addr_bits > 64)
		return -EINVAL;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(dma->addr_bits));
	if (ret)
		return ret;

	ddev = &dma->ddev;
	ddev->dev = dev;
	INIT_LIST_HEAD(&ddev->channels);
	dma_cap_set(DMA_SLAVE, ddev->cap_mask);
	ddev->src_addr_widths = BIT(DMA_SLAVE_BUSWIDTH_1_BYTE);
	ddev->dst_addr_widths = BIT(DMA_SLAVE_BUSWIDTH_1_BYTE);
	ddev->directions = BIT(DMA_DEV_TO_MEM) | BIT(DMA_MEM_TO_DEV);
	ddev->residue_granularity = DMA_RESIDUE_GRANULARITY_SEGMENT;
	ddev->device_alloc_chan_resources = mtk_uart_apdma_alloc_chan_resources;
	ddev->device_free_chan_resources = mtk_uart_apdma_free_chan_resources;
	ddev->device_prep_slave_sg = mtk_uart_apdma_prep_slave_sg;
	ddev->device_config = mtk_uart_apdma_slave_config;
	ddev->device_pause = mtk_uart_apdma_device_pause;
	ddev->device_terminate_all = mtk_uart_apdma_terminate_all;
	ddev->device_synchronize = mtk_uart_apdma_synchronize;
	ddev->device_tx_status = mtk_uart_apdma_tx_status;
	ddev->device_issue_pending = mtk_uart_apdma_issue_pending;

	of_property_read_u32(dev->of_node, "dma-requests", &requests);
	if (!requests)
		return -EINVAL;
	for (i = 0; i < requests; i++) {
		struct mtk_uart_apdma_chan *c;
		struct resource *res;

		c = devm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
		if (!c) {
			ret = -ENOMEM;
			goto free_channels;
		}
		res = platform_get_resource(pdev, IORESOURCE_MEM, i);
		if (!res || resource_size(res) < VFF_ADDR_HIGH + sizeof(u32)) {
			ret = -ENODEV;
			goto free_channels;
		}
		c->base = devm_ioremap_resource(dev, res);
		if (IS_ERR(c->base)) {
			ret = PTR_ERR(c->base);
			goto free_channels;
		}
		c->vc.desc_free = mtk_uart_apdma_desc_free;
		vchan_init(&c->vc, ddev);
		c->irq = platform_get_irq(pdev, i);
		if (c->irq < 0) {
			ret = c->irq;
			goto free_channels;
		}
	}

	platform_set_drvdata(pdev, dma);
	/* Registers are first accessed under the channel's runtime PM ref. */
	pm_runtime_set_suspended(dev);
	pm_runtime_enable(dev);
	if (!pm_runtime_enabled(dev)) {
		ret = mtk_uart_apdma_runtime_resume(dev);
		if (ret)
			goto free_channels;
	}
	ret = dma_async_device_register(ddev);
	if (ret)
		goto disable_pm;
	ret = of_dma_controller_register(dev->of_node, of_dma_xlate_by_chan_id,
					 ddev);
	if (ret)
		goto unregister_dma;
	dev_info(dev, "%u UART APDMA channels, %u-bit addressing\n",
		 requests, dma->addr_bits);
	return 0;

unregister_dma:
	dma_async_device_unregister(ddev);
disable_pm:
	mtk_uart_apdma_disable_pm(dev);
free_channels:
	mtk_uart_apdma_free_channels(dma);
	return ret;
}

static int mtk_uart_apdma_remove(struct platform_device *pdev)
{
	struct mtk_uart_apdma *dma = platform_get_drvdata(pdev);

	of_dma_controller_free(pdev->dev.of_node);
	dma_async_device_unregister(&dma->ddev);
	mtk_uart_apdma_free_channels(dma);
	mtk_uart_apdma_disable_pm(&pdev->dev);
	return 0;
}

static const struct of_device_id mtk_uart_apdma_match[] = {
	{ .compatible = "mediatek,mt6577-uart-dma" },
	{}
};
MODULE_DEVICE_TABLE(of, mtk_uart_apdma_match);

static struct platform_driver mtk_uart_apdma_driver = {
	.probe = mtk_uart_apdma_probe,
	.remove = mtk_uart_apdma_remove,
	.driver = {
		.name = "mtk_uart_apdma",
		.of_match_table = mtk_uart_apdma_match,
		.pm = &mtk_uart_apdma_pm_ops,
	},
};
module_platform_driver(mtk_uart_apdma_driver);

MODULE_DESCRIPTION("MediaTek UART APDMA virtual FIFO controller");
MODULE_LICENSE("GPL v2");
