// SPDX-License-Identifier: GPL-2.0+
/*
 * Mediatek 8250 driver.
 *
 * Copyright (c) 2014 MundoReader S.L.
 * Author: Matthias Brugger <matthias.bgg@gmail.com>
 */
#include <linux/clk.h>
#include <linux/console.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of_irq.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/serial_8250.h>
#include <linux/serial_reg.h>
#include <linux/tty_flip.h>

#include "8250.h"

#define UART_MTK_HIGHS		0x09	/* Highspeed register */
#define UART_MTK_SAMPLE_COUNT	0x0a	/* Sample count register */
#define UART_MTK_SAMPLE_POINT	0x0b	/* Sample point register */
#define MTK_UART_RATE_FIX	0x0d	/* UART Rate Fix Register */
#define UART_MTK_ESCAPE_DAT	0x10
#define UART_MTK_ESCAPE_EN	0x11
#define UART_MTK_DMA_EN		0x13
#define UART_MTK_FRACDIV_L	0x15
#define UART_MTK_FRACDIV_H	0x16
#define UART_MTK_DEBUG0		0x18
#define UART_MTK_DLL		0x24
#define UART_MTK_DLH		0x25
#define UART_MTK_EFR		0x26
#define UART_MTK_FEATURE_SEL	0x27

#define MTK_DMA_EN_ALL		0x07
#define MTK_RX_SIZE		0x8000
#define MTK_IER_XOFF		BIT(5)
#define MTK_IER_RTS_CTS		(BIT(6) | BIT(7))
#define MTK_EFR_SW_MASK		GENMASK(3, 0)
#define MTK_EFR_SW_XON1_XOFF1	0x0a

enum mtk8250_rx_state {
	MTK_DMA_START,
	MTK_DMA_RUNNING,
	MTK_DMA_SHUTDOWN,
};

struct mtk8250_data {
	int			line;
	struct clk		*uart_clk;
	struct clk		*bus_clk;
	void __iomem		*membase;
	bool			mt6877;
	bool			bus_enabled;
	struct uart_8250_dma	*dma;
	enum mtk8250_rx_state	rx_state;
	unsigned int		rx_pos;
};

#ifdef CONFIG_SERIAL_8250_DMA
/* Only accept the channels assigned by the UART's dmas property. */
static bool mtk8250_dma_filter(struct dma_chan *chan, void *param)
{
	return false;
}

static void mtk8250_dma_rx_complete(void *param);

static int mtk8250_rx_dma(struct uart_8250_port *up)
{
	struct uart_8250_dma *dma = up->dma;
	struct dma_async_tx_descriptor *desc;

	desc = dmaengine_prep_slave_single(dma->rxchan, dma->rx_addr,
					   dma->rx_size, DMA_DEV_TO_MEM,
					   DMA_PREP_INTERRUPT | DMA_CTRL_ACK);
	if (!desc)
		return -EBUSY;
	desc->callback = mtk8250_dma_rx_complete;
	desc->callback_param = up;
	dma->rx_cookie = dmaengine_submit(desc);
	if (dma_submit_error(dma->rx_cookie))
		return dma->rx_cookie;
	dma_async_issue_pending(dma->rxchan);
	return 0;
}

/* APDMA owns the RX ring continuously. Do not start a second descriptor
 * from the generic 8250 RDI path or run its single-buffer completion.
 */
static int mtk8250_rx_irq(struct uart_8250_port *up)
{
	struct mtk8250_data *data = up->port.private_data;

	return data->rx_state == MTK_DMA_RUNNING ? 0 : -EAGAIN;
}

static void mtk8250_dma_rx_complete(void *param)
{
	struct uart_8250_port *up = param;
	struct mtk8250_data *data = up->port.private_data;
	struct tty_port *tty;
	struct dma_tx_state state;
	struct uart_8250_dma *dma;
	unsigned long flags;
	unsigned int first, count, copied;
	int ret;

	spin_lock_irqsave(&up->port.lock, flags);
	if (data->rx_state != MTK_DMA_RUNNING)
		goto out;
	tty = &up->port.state->port;
	dma = up->dma;
	dmaengine_tx_status(dma->rxchan, dma->rx_cookie, &state);
	if (state.residue > dma->rx_size)
		goto rearm;

	count = dma->rx_size - state.residue;
	first = min_t(unsigned int, count, dma->rx_size - data->rx_pos);
	dma_rmb();
	copied = tty_insert_flip_string(tty, dma->rx_buf + data->rx_pos, first);
	if (count > first)
		copied += tty_insert_flip_string(tty, dma->rx_buf, count - first);
	data->rx_pos = (data->rx_pos + count) % dma->rx_size;
	up->port.icount.rx += copied;
	up->port.icount.buf_overrun += count - copied;
	tty_flip_buffer_push(tty);
rearm:
	ret = mtk8250_rx_dma(up);
	if (ret) {
		data->rx_state = MTK_DMA_START;
		dev_err_ratelimited(up->port.dev, "cannot rearm UART RX: %d\n", ret);
	}
out:
	spin_unlock_irqrestore(&up->port.lock, flags);
}

static int mtk8250_dma_enable(struct uart_8250_port *up)
{
	struct mtk8250_data *data = up->port.private_data;
	struct uart_8250_dma *dma = up->dma;
	unsigned long flags;
	u32 lcr;
	int ret;

	if (!dma || data->rx_state != MTK_DMA_START ||
	    !dma->rxchan || !dma->txchan)
		return 0;

	/* The 8250 core has now allocated both DMA buffers. The MTK virtual
	 * FIFO windows describe their full sizes, not a transfer length.
	 */
	dma->rxconf.src_addr = dma->rx_addr;
	dma->rxconf.src_port_window_size = dma->rx_size;
	dma->txconf.dst_addr = dma->tx_addr;
	dma->txconf.dst_port_window_size = UART_XMIT_SIZE;

	spin_lock_irqsave(&up->port.lock, flags);
	lcr = serial_in(up, UART_LCR);
	serial_out(up, UART_FCR, UART_FCR_ENABLE_FIFO | UART_FCR_CLEAR_RCVR |
		   UART_FCR_CLEAR_XMIT);
	serial_out(up, UART_MTK_DMA_EN, MTK_DMA_EN_ALL);
	serial_out(up, UART_LCR, UART_LCR_CONF_MODE_B);
	serial_out(up, UART_EFR, UART_EFR_ECB);
	serial_out(up, UART_LCR, lcr);
	spin_unlock_irqrestore(&up->port.lock, flags);

	ret = dmaengine_slave_config(dma->rxchan, &dma->rxconf);
	if (!ret)
		ret = dmaengine_slave_config(dma->txchan, &dma->txconf);
	spin_lock_irqsave(&up->port.lock, flags);
	if (!ret) {
		data->rx_state = MTK_DMA_RUNNING;
		data->rx_pos = 0;
		ret = mtk8250_rx_dma(up);
	}
	if (ret) {
		data->rx_state = MTK_DMA_SHUTDOWN;
		serial_out(up, UART_MTK_DMA_EN, 0);
	}
	spin_unlock_irqrestore(&up->port.lock, flags);
	return ret;
}
#endif

static int mtk8250_startup(struct uart_port *port)
{
	struct uart_8250_port *up = up_to_u8250p(port);
	struct mtk8250_data *data = port->private_data;

	/* A console must be able to transmit before DMA is available. */
	if (uart_console(port))
		up->dma = NULL;
	if (up->dma) {
		data->rx_state = MTK_DMA_START;
		port->state->xmit.head = 0;
		port->state->xmit.tail = 0;
	}
	memset(&port->icount, 0, sizeof(port->icount));
	return serial8250_do_startup(port);
}

static void mtk8250_shutdown(struct uart_port *port)
{
	struct uart_8250_port *up = up_to_u8250p(port);
	struct mtk8250_data *data = port->private_data;
	unsigned long flags;

	if (up->dma) {
		spin_lock_irqsave(&port->lock, flags);
		data->rx_state = MTK_DMA_SHUTDOWN;
		spin_unlock_irqrestore(&port->lock, flags);
	}
	serial8250_do_shutdown(port);
}

static int mtk8250_handle_irq(struct uart_port *port)
{
	struct uart_8250_port *up = up_to_u8250p(port);
	int ret;

	serial8250_rpm_get(up);
	ret = serial8250_handle_irq(port, serial_in(up, UART_IIR));
	serial8250_rpm_put(up);
	return ret;
}

static void mtk8250_set_divisor(struct uart_port *port, unsigned int baud,
				unsigned int quot, unsigned int quot_frac)
{
	serial_port_out(port, UART_MTK_FEATURE_SEL, 1);
	serial_port_out(port, UART_MTK_DLL, quot & 0xff);
	serial_port_out(port, UART_MTK_DLH, (quot >> 8) & 0xff);
	serial_port_out(port, UART_MTK_FEATURE_SEL, 0);
}

static void mtk8250_set_flow(struct uart_8250_port *up, struct ktermios *termios)
{
	/* The factory uses the high input flag bit to select XON1/XOFF1. */
	bool sw = !!(termios->c_iflag & BIT(31));
	bool hw = !sw && (termios->c_cflag & CRTSCTS);
	u32 efr, ier;

	serial_out(up, UART_MTK_FEATURE_SEL, 1);
	serial_out(up, UART_MTK_EFR, UART_EFR_ECB);
	serial_out(up, UART_MTK_FEATURE_SEL, 0);
	serial_out(up, UART_MTK_ESCAPE_DAT, 0x77);
	serial_out(up, UART_MTK_ESCAPE_EN, sw);
	if (hw)
		serial_out(up, UART_MCR, UART_MCR_RTS);
	serial_out(up, UART_MTK_FEATURE_SEL, 1);
	efr = serial_in(up, UART_MTK_EFR) &
	      ~(UART_EFR_CTS | UART_EFR_RTS | MTK_EFR_SW_MASK);
	if (hw)
		efr |= UART_EFR_CTS | UART_EFR_RTS;
	else if (sw)
		efr |= MTK_EFR_SW_XON1_XOFF1;
	serial_out(up, UART_MTK_EFR, efr);
	if (sw) {
		serial_out(up, UART_XON1, termios->c_cc[VSTART]);
		serial_out(up, UART_XOFF1, termios->c_cc[VSTOP]);
	}
	serial_out(up, UART_MTK_FEATURE_SEL, 0);

	ier = serial_in(up, UART_IER);
	if (hw || sw) {
		ier &= ~(hw ? MTK_IER_XOFF : MTK_IER_RTS_CTS);
		serial_out(up, UART_IER, ier);
		ier = serial_in(up, UART_IER);
		ier |= hw ? MTK_IER_RTS_CTS : MTK_IER_XOFF;
	} else {
		ier &= ~(MTK_IER_RTS_CTS | MTK_IER_XOFF);
	}
	up->ier = ier;
	serial_out(up, UART_IER, up->ier);
}

static void mt6877_set_termios(struct uart_port *port, struct ktermios *termios,
			       struct ktermios *old)
{
	/* Two 11-entry u16 tables at Image+0x1962bc0 and +0x1962bd6. */
	static const u16 frac_l[] = {
		0, 1, 5, 0x15, 0x55, 0x57, 0x57, 0x77, 0x7f, 0xff, 0xff
	};
	static const u16 frac_h[] = { 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 3 };
	struct uart_8250_port *up = up_to_u8250p(port);
	unsigned int baud, quot, count, point, frac = 0;
	unsigned long flags;

#ifdef CONFIG_SERIAL_8250_DMA
	if (uart_console(port))
		up->dma = NULL;
	if (mtk8250_dma_enable(up)) {
		dev_warn(port->dev, "UART DMA setup failed, falling back to PIO\n");
		serial8250_release_dma(up);
		up->dma = NULL;
	}
#endif
	baud = tty_termios_baud_rate(termios);
	serial8250_do_set_termios(port, termios, NULL);
	tty_termios_encode_baud_rate(termios, baud, baud);
	baud = uart_get_baud_rate(port, termios, old,
				  port->uartclk / 16 / UART_DIV_MAX, port->uartclk);

	if (baud < 115200) {
		serial_out(up, UART_MTK_HIGHS, 0);
		quot = uart_get_divisor(port, baud);
		count = 0;
		point = 0xff;
	} else {
		serial_out(up, UART_MTK_HIGHS, 3);
		quot = DIV_ROUND_UP(DIV_ROUND_UP(port->uartclk, 256), baud);
		count = port->uartclk / (quot * baud) - 1;
		point = count >= 2 ? (count >> 1) - 1 : 0;
		frac = div_u64((u64)port->uartclk * 100, baud) / quot;
		frac = ((frac % 100) + 5) / 10;
	}

	spin_lock_irqsave(&port->lock, flags);
	uart_update_timeout(port, termios->c_cflag, baud);
	serial_out(up, UART_MTK_SAMPLE_COUNT, count);
	serial_out(up, UART_MTK_SAMPLE_POINT, point);
	serial_out(up, UART_MTK_FRACDIV_L, frac_l[frac]);
	serial_out(up, UART_MTK_FRACDIV_H, frac_h[frac]);
	mtk8250_set_divisor(port, baud, quot, frac);
	mtk8250_set_flow(up, termios);
	if (uart_console(port))
		port->cons->cflag = termios->c_cflag;
	spin_unlock_irqrestore(&port->lock, flags);
	if (tty_termios_baud_rate(termios))
		tty_termios_encode_baud_rate(termios, baud, baud);
}

static void
mtk8250_set_termios(struct uart_port *port, struct ktermios *termios,
			struct ktermios *old)
{
	struct uart_8250_port *up = up_to_u8250p(port);
	unsigned long flags;
	unsigned int baud, quot;

	/*
	 * Store the requested baud rate before calling the generic 8250
	 * set_termios method. Standard 8250 port expects bauds to be
	 * no higher than (uartclk / 16) so the baud will be clamped if it
	 * gets out of that bound. Mediatek 8250 port supports speed
	 * higher than that, therefore we'll get original baud rate back
	 * after calling the generic set_termios method and recalculate
	 * the speed later in this method.
	 */
	baud = tty_termios_baud_rate(termios);

	serial8250_do_set_termios(port, termios, NULL);

	tty_termios_encode_baud_rate(termios, baud, baud);

	/*
	 * Mediatek UARTs use an extra highspeed register (UART_MTK_HIGHS)
	 *
	 * We need to recalcualte the quot register, as the claculation depends
	 * on the vaule in the highspeed register.
	 *
	 * Some baudrates are not supported by the chip, so we use the next
	 * lower rate supported and update termios c_flag.
	 *
	 * If highspeed register is set to 3, we need to specify sample count
	 * and sample point to increase accuracy. If not, we reset the
	 * registers to their default values.
	 */
	baud = uart_get_baud_rate(port, termios, old,
				  port->uartclk / 16 / UART_DIV_MAX,
				  port->uartclk);

	if (baud <= 115200) {
		serial_port_out(port, UART_MTK_HIGHS, 0x0);
		quot = uart_get_divisor(port, baud);
	} else if (baud <= 576000) {
		serial_port_out(port, UART_MTK_HIGHS, 0x2);

		/* Set to next lower baudrate supported */
		if ((baud == 500000) || (baud == 576000))
			baud = 460800;
		quot = DIV_ROUND_UP(port->uartclk, 4 * baud);
	} else {
		serial_port_out(port, UART_MTK_HIGHS, 0x3);
		quot = DIV_ROUND_UP(port->uartclk, 256 * baud);
	}

	/*
	 * Ok, we're now changing the port state.  Do it with
	 * interrupts disabled.
	 */
	spin_lock_irqsave(&port->lock, flags);

	/*
	 * Update the per-port timeout.
	 */
	uart_update_timeout(port, termios->c_cflag, baud);

	/* set DLAB we have cval saved in up->lcr from the call to the core */
	serial_port_out(port, UART_LCR, up->lcr | UART_LCR_DLAB);
	serial_dl_write(up, quot);

	/* reset DLAB */
	serial_port_out(port, UART_LCR, up->lcr);

	if (baud > 460800) {
		unsigned int tmp;

		tmp = DIV_ROUND_CLOSEST(port->uartclk, quot * baud);
		serial_port_out(port, UART_MTK_SAMPLE_COUNT, tmp - 1);
		serial_port_out(port, UART_MTK_SAMPLE_POINT,
					(tmp - 2) >> 1);
	} else {
		serial_port_out(port, UART_MTK_SAMPLE_COUNT, 0x00);
		serial_port_out(port, UART_MTK_SAMPLE_POINT, 0xff);
	}

	spin_unlock_irqrestore(&port->lock, flags);
	/* Don't rewrite B0 */
	if (tty_termios_baud_rate(termios))
		tty_termios_encode_baud_rate(termios, baud, baud);
}

static int __maybe_unused mtk8250_runtime_suspend(struct device *dev)
{
	struct mtk8250_data *data = dev_get_drvdata(dev);
	u32 status;

	if (data->mt6877) {
		if (!data->bus_enabled)
			return 0;
		/* The factory waits for DEBUG0 to become idle before gating
		 * the bus. Keep the clock on if the port does not quiesce.
		 */
		if (readl_poll_timeout(data->membase + (UART_MTK_DEBUG0 << 2),
				       status, !status, 10, 100000))
			return -EBUSY;
		clk_disable_unprepare(data->bus_clk);
		data->bus_enabled = false;
		return 0;
	}
	clk_disable_unprepare(data->uart_clk);
	clk_disable_unprepare(data->bus_clk);

	return 0;
}

static int __maybe_unused mtk8250_runtime_resume(struct device *dev)
{
	struct mtk8250_data *data = dev_get_drvdata(dev);
	int err;

	if (data->mt6877) {
		if (data->bus_enabled)
			return 0;
		err = clk_prepare_enable(data->bus_clk);
		if (!err)
			data->bus_enabled = true;
		return err;
	}

	err = clk_prepare_enable(data->uart_clk);
	if (err) {
		dev_warn(dev, "Can't enable clock\n");
		return err;
	}

	err = clk_prepare_enable(data->bus_clk);
	if (err) {
		dev_warn(dev, "Can't enable bus clock\n");
		clk_disable_unprepare(data->uart_clk);
		return err;
	}

	return 0;
}

static void
mtk8250_do_pm(struct uart_port *port, unsigned int state, unsigned int old)
{
	struct mtk8250_data *data = port->private_data;
	int ret;

	if (data->mt6877) {
		if (!state) {
			ret = mtk8250_runtime_resume(port->dev);
			if (ret)
				return;
			ret = pm_runtime_get_sync(port->dev);
			if (ret < 0) {
				pm_runtime_put_noidle(port->dev);
				return;
			}
		}
		serial8250_do_pm(port, state, old);
		if (state && !pm_runtime_put_sync_suspend(port->dev))
			mtk8250_runtime_suspend(port->dev);
		return;
	}

	if (!state)
		pm_runtime_get_sync(port->dev);

	serial8250_do_pm(port, state, old);

	if (state)
		pm_runtime_put_sync_suspend(port->dev);
}

static int mtk8250_probe_of(struct platform_device *pdev, struct uart_port *p,
			   struct mtk8250_data *data)
{
	data->uart_clk = devm_clk_get(&pdev->dev, "baud");
	if (IS_ERR(data->uart_clk)) {
		/*
		 * For compatibility with older device trees try unnamed
		 * clk when no baud clk can be found.
		 */
		data->uart_clk = devm_clk_get(&pdev->dev, NULL);
		if (IS_ERR(data->uart_clk)) {
			dev_warn(&pdev->dev, "Can't get uart clock\n");
			return PTR_ERR(data->uart_clk);
		}

		return 0;
	}

	data->bus_clk = devm_clk_get(&pdev->dev, "bus");
	if (IS_ERR(data->bus_clk))
		return PTR_ERR(data->bus_clk);

#ifdef CONFIG_SERIAL_8250_DMA
	if (data->mt6877 &&
	    of_property_count_strings(pdev->dev.of_node, "dma-names") == 2) {
		data->dma = devm_kzalloc(&pdev->dev, sizeof(*data->dma),
					 GFP_KERNEL);
		if (!data->dma)
			return -ENOMEM;
		data->dma->fn = mtk8250_dma_filter;
		data->dma->rx_dma = mtk8250_rx_irq;
		data->dma->rx_size = MTK_RX_SIZE;
		data->dma->rxconf.src_maxburst = MTK_RX_SIZE;
		data->dma->txconf.dst_maxburst = 1;
	}
#endif
	return 0;
}

static int mtk8250_probe(struct platform_device *pdev)
{
	struct uart_8250_port uart = {};
	struct resource *regs = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	struct resource *irq = platform_get_resource(pdev, IORESOURCE_IRQ, 0);
	struct mtk8250_data *data;
	int err;

	if (!regs || !irq) {
		dev_err(&pdev->dev, "no registers/irq defined\n");
		return -EINVAL;
	}

	uart.port.membase = devm_ioremap(&pdev->dev, regs->start,
					 resource_size(regs));
	if (!uart.port.membase)
		return -ENOMEM;

	data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	if (pdev->dev.of_node) {
		data->mt6877 = IS_ENABLED(CONFIG_MACH_MT6877) &&
				 of_machine_is_compatible("mediatek,MT6877");
		err = mtk8250_probe_of(pdev, &uart.port, data);
		if (err)
			return err;
	} else
		return -ENODEV;

	spin_lock_init(&uart.port.lock);
	uart.port.mapbase = regs->start;
	uart.port.irq = irq->start;
	uart.port.pm = mtk8250_do_pm;
	uart.port.type = PORT_16550;
	uart.port.flags = UPF_BOOT_AUTOCONF | UPF_FIXED_PORT;
	uart.port.dev = &pdev->dev;
	uart.port.iotype = UPIO_MEM32;
	uart.port.regshift = 2;
	uart.port.private_data = data;
	uart.port.set_termios = mtk8250_set_termios;
	uart.port.uartclk = clk_get_rate(data->uart_clk);

	if (data->mt6877) {
		if (!uart.port.uartclk)
			return -EINVAL;
		data->membase = uart.port.membase;
		uart.port.startup = mtk8250_startup;
		uart.port.shutdown = mtk8250_shutdown;
		uart.port.handle_irq = mtk8250_handle_irq;
		uart.port.set_divisor = mtk8250_set_divisor;
		uart.port.set_termios = mt6877_set_termios;
		uart.dma = data->dma;
		platform_set_drvdata(pdev, data);
		pm_runtime_enable(&pdev->dev);
		err = mtk8250_runtime_resume(&pdev->dev);
		if (err) {
			pm_runtime_disable(&pdev->dev);
			return err;
		}
		writel(0, data->membase + (MTK_UART_RATE_FIX << 2));
		data->line = serial8250_register_8250_port(&uart);
		if (data->line < 0) {
			pm_runtime_disable(&pdev->dev);
			mtk8250_runtime_suspend(&pdev->dev);
			return data->line;
		}
		return 0;
	}

	/* Disable Rate Fix function */
	writel(0x0, uart.port.membase +
			(MTK_UART_RATE_FIX << uart.port.regshift));

	platform_set_drvdata(pdev, data);

	err = mtk8250_runtime_resume(&pdev->dev);
	if (err)
		return err;

	data->line = serial8250_register_8250_port(&uart);
	if (data->line < 0)
		return data->line;

	pm_runtime_set_active(&pdev->dev);
	pm_runtime_enable(&pdev->dev);

	return 0;
}

static int mtk8250_remove(struct platform_device *pdev)
{
	struct mtk8250_data *data = platform_get_drvdata(pdev);

	pm_runtime_get_sync(&pdev->dev);

	serial8250_unregister_port(data->line);
	if (!data->mt6877)
		mtk8250_runtime_suspend(&pdev->dev);

	pm_runtime_disable(&pdev->dev);
	pm_runtime_put_noidle(&pdev->dev);
	if (data->mt6877)
		mtk8250_runtime_suspend(&pdev->dev);

	return 0;
}

static int __maybe_unused mtk8250_suspend(struct device *dev)
{
	struct mtk8250_data *data = dev_get_drvdata(dev);

	serial8250_suspend_port(data->line);

	return 0;
}

static int __maybe_unused mtk8250_resume(struct device *dev)
{
	struct mtk8250_data *data = dev_get_drvdata(dev);

	serial8250_resume_port(data->line);

	return 0;
}

static const struct dev_pm_ops mtk8250_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(mtk8250_suspend, mtk8250_resume)
	SET_RUNTIME_PM_OPS(mtk8250_runtime_suspend, mtk8250_runtime_resume,
				NULL)
};

static const struct of_device_id mtk8250_of_match[] = {
	{ .compatible = "mediatek,mt6577-uart" },
	{ /* Sentinel */ }
};
MODULE_DEVICE_TABLE(of, mtk8250_of_match);

static struct platform_driver mtk8250_platform_driver = {
	.driver = {
		.name		= "mt6577-uart",
		.pm		= &mtk8250_pm_ops,
		.of_match_table	= mtk8250_of_match,
	},
	.probe			= mtk8250_probe,
	.remove			= mtk8250_remove,
};
module_platform_driver(mtk8250_platform_driver);

#ifdef CONFIG_SERIAL_8250_CONSOLE
static int __init early_mtk8250_setup(struct earlycon_device *device,
					const char *options)
{
	if (!device->port.membase)
		return -ENODEV;

	device->port.iotype = UPIO_MEM32;
	if (IS_ENABLED(CONFIG_MACH_MT6877))
		device->port.regshift = 2;

	return early_serial8250_setup(device, NULL);
}

OF_EARLYCON_DECLARE(mtk8250, "mediatek,mt6577-uart", early_mtk8250_setup);
#endif

MODULE_AUTHOR("Matthias Brugger");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Mediatek 8250 serial port driver");
