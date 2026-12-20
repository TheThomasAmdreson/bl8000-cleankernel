/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BL8000_SPI1_H
#define _LINUX_BL8000_SPI1_H

#include <linux/types.h>

struct bl8000_spi1;
struct regmap;

/* NULL unless the passive display/DT check succeeded at boot. */
struct regmap *bl8000_touch_gpio_map(void);

/*
 * Private transport for the main BL8000 touchscreen. No SPI registration.
 * Call in sleepable context. The owner serializes all operations, including
 * closing the bus after draining the panel IRQ and any work. No flash mode.
 * Both buffers span len bytes, including any command/turnaround clocks.
 * Receive data is committed only on success.
 */
#define BL8000_SPI1_MAX_LEN	64

struct bl8000_spi1 *bl8000_spi1_open(void);
int bl8000_spi1_xfer(struct bl8000_spi1 *bus, const u8 *tx, u8 *rx, size_t len);
void bl8000_spi1_close(struct bl8000_spi1 *bus);

#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
/*
 * One complete AP, DATA or TUNING write, including the 5-byte prefix.
 * The owner checks the chip, image and CRC. Keep the kernel buffer
 * immutable and accessible in hard IRQ context until this call returns.
 */
int bl8000_spi1_iram_tx(struct bl8000_spi1 *bus, const u8 *data, size_t len);
#endif

#endif
