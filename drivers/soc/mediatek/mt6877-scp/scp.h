/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MT6877_SCP_INTERNAL_H
#define __MT6877_SCP_INTERNAL_H

#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/limits.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/soc/mediatek/mt6877-pm-qos.h>
#include <linux/soc/mediatek/mt6877-scp.h>

#define SCP_MBOXES		5
#define SCP_IPIS		39
#define SCP_MBOX_WORDS		64
#define SCP_MBOX_BITS		32
#define SCP_BLOCKS		13
#define SCP_LOG_BLOCK		3
#define SCP_CALI_COUNT		3
#define SCP_LEGACY_TX_WORDS	34
#define SCP_LEGACY_RX_WORDS	30
#define SCP_IPI_FREQ		4
#define SCP_OPP_COUNT		4

#define SCP_CFG_SPM_OPP		0x20
#define SCP_CFG_SPM_CLR		0x94
#define SCP_CFG_IRQ_SET		0x98
#define SCP_CORE_START		0x00
#define SCP_CORE_RESET		0x04
#define SCP_CORE_WDT		0x30
#define SCP_CORE_MEM_BASE	0x44
#define SCP_CORE_MEM_SIZE	0x48
#define SCP_CORE_EXPECTED	0x4c
#define SCP_CORE_CURRENT	0x50
#define SCP_CORE_WFI		0x54
#define SCP_CORE_SLEEP		0x70

struct mt6877_scp;

struct scp_block {
	phys_addr_t start;
	void __iomem *base;
	size_t size;
};

struct scp_pin {
	u8 id;
	u8 box;
	u8 words;
	u8 bit;
	bool ack;
};

struct scp_mailbox {
	struct mt6877_scp *scp;
	void __iomem *base;
	void __iomem *set;
	void __iomem *clear;
	void __iomem *init;
	struct scp_pin *rx[SCP_MBOX_BITS];
	u32 rx_mask;
	u32 used;
	int irq;
};

struct scp_cali {
	u32 target;
	u32 con[3];
	u16 trim;
};

/* The five fields actually consumed by the first non-VLP transition. */
struct scp_boot_opp {
	u32 boot_uv;
	u32 gear;
	u32 spm;
	u32 mhz;
	u32 vcore_index;
};

enum scp_state {
	SCP_STOPPED,
	SCP_BOOTING,
	SCP_SYNCING,
	SCP_ONLINE,
	SCP_RESETTING,
	SCP_FAILED,
};

enum scp_reset_reason {
	SCP_RESET_WDT = 0,
	SCP_RESET_AWAKE = 1,
	SCP_RESET_TIMEOUT = 3,
};

struct mt6877_scp {
	struct device *dev;
	void __iomem *sram;
	void __iomem *cfg;
	void __iomem *core[2];
	void __iomem *clkreg;
	void __iomem *infra;
	void __iomem *top;
	size_t tcm_size;

	struct scp_block shared;
	struct scp_block blocks[SCP_BLOCKS];
	struct scp_block image;
	u8 *loader;
	u8 *firmware;
	u8 *dram;
	size_t fw_size;
	size_t dram_size;

	struct scp_pin tx[SCP_IPIS];
	struct scp_pin rx[SCP_IPIS];
	struct scp_mailbox mbox[SCP_MBOXES];
	u32 legacy[6];
	struct mutex tx_lock;
#ifdef CONFIG_BL8000_MD_SCP
	u32 md_epoch;
	u32 md_submission;
#endif
	struct completion ack;
	int ack_id;

	struct regmap *apmixed;
	struct clk *mux;
	struct clk *clk26m;
	bool clk_on;
	bool resource;
	struct scp_cali cali[SCP_CALI_COUNT];
	struct regmap *pmic;
	struct scp_boot_opp opp;
	struct mtk_pm_qos_request vcore_req;
	bool settle_retried;

	struct workqueue_struct *wq;
	struct delayed_work timeout_work;
	struct delayed_work settle_work;
	struct delayed_work log_work;
	struct work_struct ready_work;
	struct work_struct reset_work;
	spinlock_t state_lock;
	enum scp_state state;
	enum scp_reset_reason reason;
	unsigned int timeouts;
	unsigned int resets;
	unsigned int log_attempts;
	bool logger_requested;
};

int scp_memory_init(struct mt6877_scp *scp);
int scp_restore_image(struct mt6877_scp *scp);
int scp_clocks_init(struct mt6877_scp *scp);
int scp_parse_opps(struct mt6877_scp *scp, struct device_node *np);
int scp_set_sshub(struct mt6877_scp *scp, u32 uv);
int scp_vcore_init(struct mt6877_scp *scp);
int scp_sync_boot_opp(struct mt6877_scp *scp);
int scp_boot_clock(struct mt6877_scp *scp, bool enable);
int scp_resource_req(struct mt6877_scp *scp, unsigned int req);
int scp_sync_calibration(struct mt6877_scp *scp);
int scp_ipi_init(struct platform_device *pdev, struct mt6877_scp *scp);
int scp_awake_locked(struct mt6877_scp *scp, bool lock);
int scp_ipi_freq_locked(struct mt6877_scp *scp);
int scp_ipi_send(struct mt6877_scp *scp, u32 id, const u32 *data,
		 unsigned int words, unsigned int timeout_ms);
int scp_request_irq(struct mt6877_scp *scp, int irq, irq_handler_t handler,
		    irq_handler_t thread, const char *name, void *data);
void scp_ready_ipi(struct mt6877_scp *scp, u32 size);
void scp_request_reset(struct mt6877_scp *scp, enum scp_reset_reason reason);
void scp_legacy_rx(struct mt6877_scp *scp, struct mt6877_scp_message *msg);

#ifdef CONFIG_BL8000_MD_SCP
#define SCP_MD_OUT	3
#define SCP_MD_IN	7
int scp_md_send_locked(struct mt6877_scp *scp, u32 epoch,
		       const u32 message[2]);
void scp_md_rx(struct mt6877_scp *scp, const u32 data[2]);
#endif

#ifdef CONFIG_BL8000_NANOHUB
#define SCP_SENSOR_BLOCK	2
#define SCP_SENSOR_CONFIG	4
#define SCP_SENSOR_PACKET	112
#define SCP_SENSOR_DATA		2
#define SCP_SENSOR_INFO		5
#define SCP_SENSOR_INIT		6
#define SCP_SENSOR_BYTES	48
#define SCP_SENSOR_NAME_ID	12

u32 scp_sensor_crc(const u8 *src, size_t len);
int scp_sensor_stream_locked(struct mt6877_scp *scp, u8 handle, bool enable,
			     u32 seq, u32 receipt, bool *sent);
int scp_sensor_send_locked(struct mt6877_scp *scp, u8 handle, u8 action);
void scp_sensors_restart(struct mt6877_scp *scp);
void scp_sensors_receive(struct mt6877_scp *scp,
			 const struct mt6877_scp_message *msg);
#endif

#endif
