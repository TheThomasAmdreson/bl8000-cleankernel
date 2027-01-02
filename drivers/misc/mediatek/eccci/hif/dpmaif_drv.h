/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2016 MediaTek Inc.
 * MT6297 register helpers checked against BL8000 vendor.Image.
 */
#ifndef BL8000_DPMAIF_DRV_H
#define BL8000_DPMAIF_DRV_H

#include "dpmaif_reg.h"
void drv_dpmaif_set_dl_interrupt_mask(unsigned int mask);
void drv_dpmaif_mask_dl_interrupt(unsigned char q_num);
void drv_dpmaif_unmask_dl_interrupt(unsigned char q_num);
unsigned int drv_dpmaif_dl_idle_check(void);
void drv_dpmaif_mask_ul_que_interrupt(unsigned char q_num);
void drv_dpmaif_unmask_ul_interrupt(unsigned char q_num);
unsigned int drv_dpmaif_ul_get_ridx(unsigned char q_num);
void drv_dpmaif_clear_ip_busy(void);
void drv_dpmaif_dl_set_bat_base_addr(unsigned char q_num,
	dma_addr_t base_addr);
void drv_dpmaif_dl_set_bat_size(unsigned char q_num, unsigned int size);
void drv_dpmaif_dl_bat_en(unsigned char q_num, bool enable);
void drv_dpmaif_dl_set_pit_base_addr(unsigned char q_num,
	dma_addr_t base_addr);
void drv_dpmaif_dl_set_pit_size(unsigned char q_num, unsigned int size);
void drv_dpmaif_dl_set_apit_idx(unsigned char q_num, unsigned int idx);
void drv_dpmaif_dl_pit_en(unsigned char q_num, bool enable);
void drv_dpmaif_dl_set_bid_maxcnt(unsigned char q_num, unsigned int cnt);
void drv_dpmaif_dl_set_remain_minsz(unsigned char q_num, unsigned int sz);
void drv_dpmaif_dl_set_mtu(unsigned int mtu_sz);
void drv_dpmaif_dl_set_pit_chknum(unsigned char q_num, unsigned int number);
void drv_dpmaif_dl_set_bat_bufsz(unsigned char q_num, unsigned int buf_sz);
void drv_dpmaif_dl_set_bat_rsv_len(unsigned char q_num, unsigned int length);
void drv_dpmaif_dl_set_pkt_align(unsigned char q_num, bool enable,
	unsigned int mode);
void drv_dpmaif_dl_set_bat_chk_thres(unsigned char q_num, unsigned int size);
void drv_dpmaif_dl_set_ao_frag_check_thres(unsigned char q_num,
	unsigned int size);
void drv_dpmaif_dl_set_ao_frg_bat_feature(unsigned char q_num, bool enable);
void drv_dpmaif_dl_set_ao_frg_bat_bufsz(unsigned char q_num,
	unsigned int buf_sz);
void drv_dpmaif_dl_set_ao_chksum_en(unsigned char q_num, bool enable);
void drv_dpmaif_dl_set_performance(void);
void drv_dpmaif_dl_set_wdma(void);
void drv_dpmaif_dl_set_chk_rbnum(unsigned char q_num, unsigned int cnt);
void drv_dpmaif_ul_update_drb_size(unsigned char q_num, unsigned int size);
void drv_dpmaif_ul_update_drb_base_addr(unsigned char q_num,
	unsigned int lb_addr, unsigned int hb_addr);
void drv_dpmaif_ul_rdy_en(unsigned char q_num, bool ready);
void drv_dpmaif_ul_arb_en(unsigned char q_num, bool enable);
void drv_dpmaif_ul_all_queue_en(bool enable);
unsigned int drv_dpmaif_ul_idle_check(void);

int bl_dpmaif_banks(u32 windows[8]);
int bl_dpmaif_claimable(void);
int bl_dpmaif_hw_start(struct hif_dpmaif_ctrl *ctrl, const u32 windows[8],
			bool *touched);
int bl_dpmaif_hw_idle(void);
int bl_dpmaif_hw_reset(struct regmap *infra);
int bl_dpmaif_doorbell(unsigned int q, unsigned int count);
int bl_dpmaif_refill(u32 frag, u32 bat, u32 pit);
int bl_dpmaif_reload(u32 count);

#endif
