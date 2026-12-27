/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2020 MediaTek Inc.
 * BL8000 Wi-Fi subset of the MT6877 conninfra interface. */
#ifndef __BL8000_CONNINFRA_H
#define __BL8000_CONNINFRA_H

#include <linux/io.h>
#include <linux/types.h>

/* Keep the modem-facing enum values; only Wi-Fi may request power. */
enum consys_drv_type {
	CONNDRV_TYPE_BT = 0,
	CONNDRV_TYPE_FM = 1,
	CONNDRV_TYPE_GPS = 2,
	CONNDRV_TYPE_WIFI = 3,
	CONNDRV_TYPE_CONNINFRA = 4,
	CONNDRV_TYPE_MAX
};

#define CONNINFRA_CB_RET_CAL_PASS_POWER_OFF 0x0
#define CONNINFRA_CB_RET_CAL_PASS_POWER_ON  0x2
#define CONNINFRA_CB_RET_CAL_FAIL_POWER_OFF 0x1
#define CONNINFRA_CB_RET_CAL_FAIL_POWER_ON  0x3

/* bus hang error define */
#define CONNINFRA_INFRA_BUS_HANG			0x1
#define CONNINFRA_AP2CONN_RX_SLP_PROT_ERR	0x2
#define CONNINFRA_AP2CONN_TX_SLP_PROT_ERR	0x4
#define CONNINFRA_AP2CONN_CLK_ERR			0x8
#define CONNINFRA_INFRA_BUS_HANG_IRQ		0x10

#define CONNINFRA_ERR_RST_ONGOING			-0x7788
#define CONNINFRA_ERR_WAKEUP_FAIL			-0x5566

#define CONNINFRA_POWER_ON_D_DIE_FAIL	-0x1111
#define CONNINFRA_POWER_ON_A_DIE_FAIL	-0x2222
#define CONNINFRA_POWER_ON_CONFIG_FAIL (-0x3333)

struct whole_chip_rst_cb {
	int (*pre_whole_chip_rst)(enum consys_drv_type drv, char *reason);
	int (*post_whole_chip_rst)(void);
};

struct pre_calibration_cb {
	int (*pwr_on_cb)(void);
	int (*do_cal_cb)(void);
	int (*get_cal_result_cb)(unsigned int *offset, unsigned int *size);
};

struct sub_drv_ops_cb {
	/* chip reset */
	struct whole_chip_rst_cb rst_cb;

	/* calibration */
	struct pre_calibration_cb pre_cal_cb;

	/* thermal query */
	int (*thermal_qry)(void);

	/* UTC time change callback */
	void (*time_change_notify)(void);
};

int conninfra_sub_drv_ops_register(enum consys_drv_type drv_type,
				  struct sub_drv_ops_cb *cb);
int conninfra_sub_drv_ops_unregister(enum consys_drv_type drv_type);
void conninfra_get_phy_addr(phys_addr_t *addr, unsigned int *size);
int conninfra_reg_readable(void);
int conninfra_is_bus_hang(void);
int conninfra_pwr_on(enum consys_drv_type drv_type);
int conninfra_pwr_off(enum consys_drv_type drv_type);
/* Snapshot after quiesce. One means active, zero fully released. */
int conninfra_wlan_power_state(void);
int conninfra_trigger_whole_chip_rst(enum consys_drv_type drv, char *reason);
void conninfra_cancel_whole_chip_rst(void);
int conninfra_reset_status(void);
bool conninfra_reset_stop_only(void);
int conninfra_emi_write_fw(unsigned int offset, const void *data, size_t len);
/* Borrowed until the matching pwr_off. Quiesce all users first.
 * The client must not iounmap this pointer or expose it to userspace.
 */
int conninfra_wlan_cmd_window(unsigned int offset, size_t len, void __iomem **out);
int connectivity_export_pmic_ldo_vfe28_lp(unsigned int user, unsigned int mode,
					  unsigned int enable, unsigned int config);
#endif
