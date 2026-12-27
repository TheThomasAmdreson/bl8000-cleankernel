// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * MT6297 register helpers checked against BL8000 vendor.Image.
 */

#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/sizes.h>
#include "bl8000-hif.h"
#include "ccci_hif_dpmaif.h"
#include "dpmaif_drv.h"

/* Image +0x8f8edc. */
void drv_dpmaif_set_dl_interrupt_mask(unsigned int mask)
{
	unsigned int value;

	value = DPMA_READ_AO_DL(DPMAIF_AO_DL_RDY_CHK_THRES);

	value &= ~(DPMAIF_AO_DL_ISR_MSK);
	value |= ((mask) & DPMAIF_AO_DL_ISR_MSK);

	DPMA_WRITE_AO_DL(DPMAIF_AO_DL_RDY_CHK_THRES, value);
}

/* Image +0x8f8f24. */
void drv_dpmaif_mask_dl_interrupt(unsigned char q_num)
{
	unsigned int ui_que_done_mask;

	/* set mask register: bit1s */
	DPMA_WRITE_AO_UL(NRL2_DPMAIF_AO_UL_APDL_L2TIMSR0, (
		DPMAIF_DL_INT_QDONE_MSK));

	ui_que_done_mask = DPMA_READ_AO_DL(DPMAIF_AO_DL_RDY_CHK_THRES);
	ui_que_done_mask |= DPMAIF_DL_INT_QDONE_MSK;
	drv_dpmaif_set_dl_interrupt_mask(ui_que_done_mask);
	/*check mask sts: should be 1s*/

}

/* Image +0x8f8fb8. */
void drv_dpmaif_unmask_dl_interrupt(unsigned char q_num)
{
	unsigned int ui_que_done_mask = DPMAIF_DL_INT_QDONE_MSK;

	/* set unmask/clear_mask register: bit0s */
	DPMA_WRITE_AO_UL(NRL2_DPMAIF_AO_UL_APDL_L2TIMCR0, (
		DPMAIF_DL_INT_QDONE_MSK));

	ui_que_done_mask = DPMA_READ_AO_DL(DPMAIF_AO_DL_RDY_CHK_THRES);
	ui_que_done_mask &= ~DPMAIF_DL_INT_QDONE_MSK;
	drv_dpmaif_set_dl_interrupt_mask(ui_que_done_mask);
	/*check mask sts: should be 0s */

}

/* Image +0x8f91ec. */
unsigned int drv_dpmaif_dl_idle_check(void)
{
	unsigned int ret;

	ret = (DPMA_READ_PD_DL(DPMAIF_PD_DL_DBG_STA1) & DPMAIF_DL_IDLE_STS);

	if (ret == DPMAIF_DL_IDLE_STS)
		ret = 0; /* idle */
	else
		ret = 1;

	return ret;
}

/* Image +0x8f9220. */
void drv_dpmaif_mask_ul_que_interrupt(unsigned char q_num)
{
	unsigned int ui_que_done_mask;

	ui_que_done_mask = DPMAIF_UL_INT_DONE(q_num) & DPMAIF_UL_INT_QDONE_MSK;

	DPMA_WRITE_AO_UL(NRL2_DPMAIF_AO_UL_AP_L2TIMSR0, ui_que_done_mask);

	/* check mask sts */

}

/* Image +0x8f9250. */
void drv_dpmaif_unmask_ul_interrupt(unsigned char q_num)
{
	unsigned int ui_que_done_mask;

	ui_que_done_mask = DPMAIF_UL_INT_DONE(q_num) & DPMAIF_UL_INT_QDONE_MSK;

	DPMA_WRITE_AO_UL(NRL2_DPMAIF_AO_UL_AP_L2TIMCR0, ui_que_done_mask);

	/*check mask sts*/

}

/* Image +0x8f9280. */
unsigned int drv_dpmaif_ul_get_ridx(unsigned char q_num)
{
	unsigned int ridx;

	ridx = (DPMA_READ_AO_UL(DPMAIF_ULQ_STA0_n(q_num)) >> 16) & 0x0000ffff;
	return ridx;
}

/* Image +0x8f950c. */
void drv_dpmaif_clear_ip_busy(void)
{
	if (DPMA_READ_PD_MISC(DPMAIF_PD_AP_IP_BUSY))
		DPMA_WRITE_PD_MISC(DPMAIF_PD_AP_IP_BUSY,
			DPMA_READ_PD_MISC(DPMAIF_PD_AP_IP_BUSY));
}

/* Image +0x8f9878. */
void drv_dpmaif_dl_set_bat_base_addr(unsigned char q_num,
	dma_addr_t base_addr)
{
	unsigned int value;

	/* 2.3 bit 31~0: bat base addr low 32bits, curr: lb_addr */
	DPMA_WRITE_PD_DL(DPMAIF_PD_DL_BAT_INIT_CON0, (unsigned int)base_addr);

	value = DPMA_READ_PD_DL(DPMAIF_PD_DL_BAT_INIT_CON1);

	value &= ~(DPMAIF_BAT_ADDRH_MSK);
	/* ((base_addr >> 32) << 24) = (base_addr >> 8) */
	value |= ((base_addr >> 8) & DPMAIF_BAT_ADDRH_MSK);
	/* 2.3 bit 31~24: bat base addr high 8bits, curr: hb_addr */
	DPMA_WRITE_PD_DL(DPMAIF_PD_DL_BAT_INIT_CON1, value);
}

/* Image +0x8f98dc. */
void drv_dpmaif_dl_set_bat_size(unsigned char q_num, unsigned int size)
{
	unsigned int value;

	/* 2.5 bit 15~0: bat count, unit:8byte one BAT,
	 * curr: DPMAIF_DL_BAT_ENTRY_SIZE 128
	 */
	value = DPMA_READ_PD_DL(DPMAIF_PD_DL_BAT_INIT_CON1);

	value &= ~(DPMAIF_BAT_SIZE_MSK);
	value |= (size & DPMAIF_BAT_SIZE_MSK);

	DPMA_WRITE_PD_DL(DPMAIF_PD_DL_BAT_INIT_CON1, value);
}

/* Image +0x8f9924. */
void drv_dpmaif_dl_bat_en(unsigned char q_num, bool enable)
{
	unsigned int value;

	value = DPMA_READ_PD_DL(DPMAIF_PD_DL_BAT_INIT_CON1);

	if (enable == true)
		value |= DPMAIF_BAT_EN_MSK;
	else
		value &= ~DPMAIF_BAT_EN_MSK;

	DPMA_WRITE_PD_DL(DPMAIF_PD_DL_BAT_INIT_CON1, value);
}

/* Image +0x8f9978. */
void drv_dpmaif_dl_set_pit_base_addr(unsigned char q_num,
	dma_addr_t base_addr)
{
	unsigned int value;

	/* 2.4 bit 31~0: pit base addr low 32bits, curr: lb_addr */
	DPMA_WRITE_PD_DL(DPMAIF_PD_DL_PIT_INIT_CON0, (unsigned int)base_addr);

	value = DPMA_READ_PD_DL(DPMAIF_PD_DL_PIT_INIT_CON1);

	value &= ~(DPMAIF_PIT_ADDRH_MSK);
	/* ((base_addr >> 32) << 24) = (base_addr >> 8) */
	value |= ((base_addr >> 8) & DPMAIF_PIT_ADDRH_MSK);
	/* 2.4 bit 31~24: pit base addr high 8bits, curr: hb_addr */
	DPMA_WRITE_PD_DL(DPMAIF_PD_DL_PIT_INIT_CON1, value);
}

/* Image +0x8f99dc. */
void drv_dpmaif_dl_set_pit_size(unsigned char q_num, unsigned int size)
{
	unsigned int value;

	/* 2.6 bit 15~0: pit count, unit: 12byte one pit,
	 * curr: DPMAIF_DL_PIT_ENTRY_SIZE 256
	 */
	value = DPMA_READ_PD_DL(DPMAIF_PD_DL_PIT_INIT_CON1);

	value &= ~(DPMAIF_PIT_SIZE_MSK);
	value |= (size & DPMAIF_PIT_SIZE_MSK);

	DPMA_WRITE_PD_DL(DPMAIF_PD_DL_PIT_INIT_CON1, value);
}

/* Image +0x8f9a24. */
void drv_dpmaif_dl_set_apit_idx(unsigned char q_num, unsigned int idx)
{
	unsigned int value;

	value = DPMA_READ_PD_DL(DPMAIF_PD_DL_PIT_INIT_CON3);

	value &= ~((DPMAIF_DL_PIT_WRIDX_MSK) << 16);
	value |= ((idx & DPMAIF_DL_PIT_WRIDX_MSK) << 16);

	DPMA_WRITE_PD_DL(DPMAIF_PD_DL_PIT_INIT_CON3, value);
	/*notify MD idx*/
	DPMA_WRITE_PD_UL(NRL2_DPMAIF_UL_RESERVE_RW,
			(idx|DPMAIF_MD_DUMMYPIT_EN));
}

/* Image +0x8f9a8c. */
void drv_dpmaif_dl_pit_en(unsigned char q_num, bool enable)
{
	unsigned int value;

	value = DPMA_READ_PD_DL(DPMAIF_PD_DL_PIT_INIT_CON3);

	if (enable == true)
		value |= DPMAIF_PIT_EN_MSK;
	else
		value &= ~DPMAIF_PIT_EN_MSK;

	DPMA_WRITE_PD_DL(DPMAIF_PD_DL_PIT_INIT_CON3, value);
}

/* Image +0x8f9ae0. */
void drv_dpmaif_dl_set_bid_maxcnt(unsigned char q_num, unsigned int cnt)
{
	unsigned int value;

	/* 1.4 bit31~16: max pkt count in one BAT buffer, curr: 3 */
	value = DPMA_READ_AO_DL(DPMAIF_AO_DL_PKTINFO_CONO);

	value &= ~(DPMAIF_BAT_BID_MAXCNT_MSK);
	value |= ((cnt << 16) & DPMAIF_BAT_BID_MAXCNT_MSK);

	DPMA_WRITE_AO_DL(DPMAIF_AO_DL_PKTINFO_CONO, value);
}

/* Image +0x8f9b20. */
void drv_dpmaif_dl_set_remain_minsz(unsigned char q_num, unsigned int sz)
{
	unsigned int value;

	/* 1.1 bit 15~8: BAT remain size < sz, use next BAT, curr: 64 */
	value = DPMA_READ_AO_DL(DPMAIF_AO_DL_PKTINFO_CONO);

	value &= ~(DPMAIF_BAT_REMAIN_MINSZ_MSK);
	value |= (((sz/DPMAIF_BAT_REMAIN_SZ_BASE) << 8) &
		DPMAIF_BAT_REMAIN_MINSZ_MSK);

	DPMA_WRITE_AO_DL(DPMAIF_AO_DL_PKTINFO_CONO, value);
}

/* Image +0x8f9b64. */
void drv_dpmaif_dl_set_mtu(unsigned int mtu_sz)
{
	/* 1. 6 bit 31~0: MTU setting, curr: (3*1024 + 8) = 3080 */
	DPMA_WRITE_AO_DL(DPMAIF_AO_DL_PKTINFO_CON1, mtu_sz);
}

/* Image +0x8f9b88. */
void drv_dpmaif_dl_set_pit_chknum(unsigned char q_num, unsigned int number)
{
	unsigned int value;

	/* 2.1 bit 31~24: pit threadhold, < number will pit_err_irq, curr: 2 */
	value = DPMA_READ_AO_DL(DPMAIF_AO_DL_PKTINFO_CON2);

	value &= ~(DPMAIF_PIT_CHK_NUM_MSK);
	value |= ((number << 24) & DPMAIF_PIT_CHK_NUM_MSK);

	DPMA_WRITE_AO_DL(DPMAIF_AO_DL_PKTINFO_CON2, value);
}

/* Image +0x8f9bd0. */
void drv_dpmaif_dl_set_bat_bufsz(unsigned char q_num, unsigned int buf_sz)
{
	unsigned int value;

	/* 1.2 bit 16~8: BAT->buffer size: 128*28 = 3584 unit:? curr: 28 */
	value = DPMA_READ_AO_DL(DPMAIF_AO_DL_PKTINFO_CON2);

	value &= ~(DPMAIF_BAT_BUF_SZ_MSK);
	value |= (((buf_sz/DPMAIF_BAT_BUFFER_SZ_BASE) << 8) &
		DPMAIF_BAT_BUF_SZ_MSK);

	DPMA_WRITE_AO_DL(DPMAIF_AO_DL_PKTINFO_CON2, value);
}

/* Image +0x8f9c1c. */
void drv_dpmaif_dl_set_bat_rsv_len(unsigned char q_num, unsigned int length)
{
	unsigned int value;

	/* 1.3 bit7~0: BAT buffer reserve length, curr: 88 */
	value = DPMA_READ_AO_DL(DPMAIF_AO_DL_PKTINFO_CON2);

	value &= ~(DPMAIF_BAT_RSV_LEN_MSK);
	value |= (length & DPMAIF_BAT_RSV_LEN_MSK);

	DPMA_WRITE_AO_DL(DPMAIF_AO_DL_PKTINFO_CON2, value);
}

/* Image +0x8f9c64. */
void drv_dpmaif_dl_set_pkt_align(unsigned char q_num, bool enable,
	unsigned int mode)
{
	unsigned int value;

	if (mode >= 2)
		return;
	/* 1.5 bit 22: pkt align, curr: 0, 64B align */
	value = DPMA_READ_AO_DL(DPMAIF_AO_DL_RDY_CHK_THRES);

	value &= ~(DPMAIF_PKT_ALIGN_MSK);

	if (enable == true) {
		value |= DPMAIF_PKT_ALIGN_EN;
		value |= ((mode << 22) & DPMAIF_PKT_ALIGN_MSK);
	}

	DPMA_WRITE_AO_DL(DPMAIF_AO_DL_RDY_CHK_THRES, value);
}

/* Image +0x8f9cc8. */
void drv_dpmaif_dl_set_bat_chk_thres(unsigned char q_num, unsigned int size)
{
	unsigned int value;

	/* 2.2 bit 21~16: bat threadhold, < size will len_err_irq2, curr: 1 */
	value = DPMA_READ_AO_DL(DPMAIF_AO_DL_RDY_CHK_THRES);

	value &= ~(DPMAIF_BAT_CHECK_THRES_MSK);
	value |= ((size << 16) & DPMAIF_BAT_CHECK_THRES_MSK);

	DPMA_WRITE_AO_DL(DPMAIF_AO_DL_RDY_CHK_THRES, value);
}

/* Image +0x8f9d10. */
void drv_dpmaif_dl_set_ao_frag_check_thres(unsigned char q_num,
	unsigned int size)
{
	unsigned int value;

	/* 2.2 bit 21~16: bat threadhold, < size will len_err_irq2, curr: 1 */
	value = DPMA_READ_AO_DL(DPMAIF_AO_DL_RDY_CHK_FRG_THRES);
	value &= ~(DPMAIF_FRG_CHECK_THRES_MSK);

	value |= ((size) & DPMAIF_FRG_CHECK_THRES_MSK);

	DPMA_WRITE_AO_DL(DPMAIF_AO_DL_RDY_CHK_FRG_THRES, value);
}

/* Image +0x8f9d58. */
void drv_dpmaif_dl_set_ao_frg_bat_feature(unsigned char q_num, bool enable)
{
	unsigned int value;

	value = DPMA_READ_AO_DL(DPMAIF_AO_DL_RDY_CHK_FRG_THRES);
	value &= ~(DPMAIF_FRG_BAT_BUF_FEATURE_ON_MSK);

	if (enable == true)
		value |= (DPMAIF_FRG_BAT_BUF_FEATURE_EN &
			DPMAIF_FRG_BAT_BUF_FEATURE_ON_MSK);

	DPMA_WRITE_AO_DL(DPMAIF_AO_DL_RDY_CHK_FRG_THRES, value);
}

/* Image +0x8f9dac. */
void drv_dpmaif_dl_set_ao_frg_bat_bufsz(unsigned char q_num,
	unsigned int buf_sz)
{
	unsigned int value;

	/* 1.2 bit 16~8: BAT->buffer size: 128*28 = 3584 unit:? curr: 28 */
	value = DPMA_READ_AO_DL(DPMAIF_AO_DL_RDY_CHK_FRG_THRES);

	value &= ~(DPMAIF_FRG_BAT_BUF_SZ_MSK);
	value |= (((buf_sz/DPMAIF_FRG_BAT_BUFFER_SZ_BASE) << 8) &
		DPMAIF_FRG_BAT_BUF_SZ_MSK);

	DPMA_WRITE_AO_DL(DPMAIF_AO_DL_RDY_CHK_FRG_THRES, value);

}

/* Image +0x8f9fb8. */
void drv_dpmaif_dl_set_ao_chksum_en(unsigned char q_num, bool enable)
{
	unsigned int value;

	value = DPMA_READ_AO_DL(DPMAIF_AO_DL_RDY_CHK_THRES);
	value &= ~(DPMAIF_CHKSUM_ON_MSK);

	if (enable == true)
		value |= (DPMAIF_CHKSUM_ON_MSK);

	DPMA_WRITE_AO_DL(DPMAIF_AO_DL_RDY_CHK_THRES, value);
}

/* Image +0x8fa00c. */
void drv_dpmaif_dl_set_performance(void)
{
	unsigned int value;

	/*BAT cache enable*/
	value = DPMA_READ_PD_DL(NRL2_DPMAIF_DL_BAT_INIT_CON1);
	value |= (1<<22);
	DPMA_WRITE_PD_DL(NRL2_DPMAIF_DL_BAT_INIT_CON1, value);

	/*PIT burst en*/
	value = DPMA_READ_AO_DL(NRL2_DPMAIF_AO_DL_RDY_CHK_THRES);
	value |= (1<<13);
	DPMA_WRITE_AO_DL(DPMAIF_AO_DL_RDY_CHK_THRES, value);
}

/* Image +0x8fa094. */
void drv_dpmaif_dl_set_wdma(void)
{
	unsigned int value;

	/*Set WDMA OSTD*/
	value = DPMA_READ_WDMA(NRL2_DPMAIF_WDMA_WR_CHNL_CMD_CON3);
	value &=
		~((u32)DPMAIF_DL_WDMA_CTRL_OSTD_MSK << DPMAIF_DL_WDMA_CTRL_OSTD_OFST);
	value |=
	((u32)DPMAIF_DL_WDMA_CTRL_OSTD_VALUE << DPMAIF_DL_WDMA_CTRL_OSTD_OFST);
	DPMA_WRITE_WDMA(NRL2_DPMAIF_WDMA_WR_CHNL_CMD_CON3, value);

	/*Set CTRL_INTVAL/INTAL_MIN*/
	value = DPMA_READ_WDMA(NRL2_DPMAIF_WDMA_WR_CMD_CON0);
	value &= (0xFFFF0000);
	DPMA_WRITE_WDMA(NRL2_DPMAIF_WDMA_WR_CMD_CON0, value);
}

/* Image +0x8fa114. */
void drv_dpmaif_dl_set_chk_rbnum(unsigned char q_num, unsigned int cnt)
{
	unsigned int value;

	/* bit0~7: chk rb pit number */
	value = DPMA_READ_AO_DL(DPMAIF_AO_DL_PKTINFO_CONO);

	value &= ~(DPMAIF_CHK_RB_PITNUM_MSK);
	value |= ((cnt) & DPMAIF_CHK_RB_PITNUM_MSK);

	DPMA_WRITE_AO_DL(DPMAIF_AO_DL_PKTINFO_CONO, value);
}

/* Image +0x8fa9d0. */
void drv_dpmaif_ul_update_drb_size(unsigned char q_num, unsigned int size)
{
	unsigned int old_size, set_size;
	/* 1. bit 15~0: DRB count, in word(4 bytes) curr: 512*8/4 */
	set_size = size/4;
	old_size = DPMA_READ_AO_UL(DPMAIF_UL_DRBSIZE_ADDRH_n(q_num));

	old_size &= ~DPMAIF_DRB_SIZE_MSK;
	old_size |= (set_size & DPMAIF_DRB_SIZE_MSK);

	DPMA_WRITE_AO_UL(DPMAIF_UL_DRBSIZE_ADDRH_n(q_num), old_size);
}

/* Image +0x8faa24. */
void drv_dpmaif_ul_update_drb_base_addr(unsigned char q_num,
	unsigned int lb_addr, unsigned int hb_addr)
{
	unsigned int old_addr;

	/* 2 bit 31~0: drb base addr low 32bits, curr: lb_addr */
	DPMA_WRITE_AO_UL(DPMAIF_ULQSAR_n(q_num), lb_addr);

	old_addr = DPMA_READ_AO_UL(DPMAIF_UL_DRBSIZE_ADDRH_n(q_num));

	old_addr &= ~DPMAIF_DRB_ADDRH_MSK;
	old_addr |= ((hb_addr<<24) & DPMAIF_DRB_ADDRH_MSK);
	/* 2. bit 31~24: drb base addr high 8bits, curr: hb_addr */
	DPMA_WRITE_AO_UL(DPMAIF_UL_DRBSIZE_ADDRH_n(q_num), old_addr);
}

/* Image +0x8faa90. */
void drv_dpmaif_ul_rdy_en(unsigned char q_num, bool ready)
{
	unsigned int ul_rdy_en;

	ul_rdy_en = DPMA_READ_AO_UL(NRL2_DPMAIF_AO_UL_CHNL_ARB0);

	if (ready == true)
		ul_rdy_en |= (1<<q_num);
	else
		ul_rdy_en &= ~(1<<q_num);

	DPMA_WRITE_AO_UL(NRL2_DPMAIF_AO_UL_CHNL_ARB0, ul_rdy_en);
}

/* Image +0x8faaec. */
void drv_dpmaif_ul_arb_en(unsigned char q_num, bool enable)
{
	unsigned int ul_arb_en;

	ul_arb_en = DPMA_READ_AO_UL(NRL2_DPMAIF_AO_UL_CHNL_ARB0);

	if (enable == true)
		ul_arb_en |= (1<<(q_num+8));
	else
		ul_arb_en &= ~(1<<(q_num+8));

	DPMA_WRITE_AO_UL(NRL2_DPMAIF_AO_UL_CHNL_ARB0, ul_arb_en);
}

/* Image +0x8fab48. */
void drv_dpmaif_ul_all_queue_en(bool enable)
{
	unsigned long ul_arb_en;

	ul_arb_en = DPMA_READ_AO_UL(NRL2_DPMAIF_AO_UL_CHNL_ARB0);

	if (enable == true)
		ul_arb_en |= DPMAIF_UL_ALL_QUE_ARB_EN;
	else
		ul_arb_en &= ~DPMAIF_UL_ALL_QUE_ARB_EN;

	DPMA_WRITE_AO_UL(NRL2_DPMAIF_AO_UL_CHNL_ARB0, ul_arb_en);
}

/* Image +0x8fab9c. */
unsigned int drv_dpmaif_ul_idle_check(void)
{
	u32 value = DPMA_READ_PD_UL(DPMAIF_PD_UL_DBG_STA2);

	return (value >> DPMAIF_UL_STS_CUR_SHIFT) != DPMAIF_UL_IDLE_STS;
}

/*
 * +8fa250..8fa934. One enable bit per aligned 32 MiB window, two
 * windows per register. The hardware has 8-bit selectors, not a 36-bit
 * descriptor address here. A selector translates an address, not an
 * ownership grant. Require the LK layout and live domain-1 protections
 * over the entire 512 MiB, including every returned interval.
 */
int bl_dpmaif_banks(u32 windows[8])
{
	phys_addr_t base = 0;
	u32 i, checked[8] = {};
	int ret;

	memset(windows, 0, sizeof(checked));
	if (!bl8000_md_data_enabled())
		return -EOPNOTSUPP;
	ret = bl8000_md_verified_remap(&base);
	if (ret)
		return ret;
	if (!base || !IS_ALIGNED(base, SZ_32M) ||
	    base > U32_MAX || SZ_512M - 1 > U32_MAX - base)
		return -ERANGE;
	for (i = 0; i < 2 * ARRAY_SIZE(checked); i++) {
		phys_addr_t start = base + i * SZ_32M;
		u32 selector = (start >> 24) | 1;

		checked[i / 2] |= selector << ((i % 2) * 16);
	}
	memcpy(windows, checked, sizeof(checked));
	return 0;
}

/* Check for a previous owner before changing even the packet engine.
 * In particular a refused claim must never unmap another session.
 */
int bl_dpmaif_claimable(void)
{
	u32 cfg = DPMA_READ_AO_MD_DL(NRL2_DPMAIF_MISC_AO_CFG1);

	if (cfg == U32_MAX)
		return -EIO;
	return (cfg & DPMAIF_MD_AO_REMAP_ENABLE) ? -EBUSY : 0;
}

static int program_banks(const u32 windows[8])
{
	u32 value;
	int i;

	value = DPMA_READ_AO_MD_DL(NRL2_DPMAIF_MISC_AO_CFG1);
	if (value == U32_MAX)
		return -EIO;
	if (value & DPMAIF_MD_AO_REMAP_ENABLE)
		return -EBUSY;
	DPMA_WRITE_AO_MD_DL(NRL2_DPMAIF_MISC_AO_REMAP_DOMAIN, 0x101);
	DPMA_WRITE_AO_MD_DL(NRL2_DPMAIF_MISC_AO_REMAP_CACHE, 0x706);
	if (DPMA_READ_AO_MD_DL(NRL2_DPMAIF_MISC_AO_REMAP_DOMAIN) != 0x101 ||
	    DPMA_READ_AO_MD_DL(NRL2_DPMAIF_MISC_AO_REMAP_CACHE) != 0x706)
		return -EIO;
	for (i = 0; i < 8; i++) {
		DPMA_WRITE_AO_MD_DL(0x30 + 4 * i, windows[i]);
		if (DPMA_READ_AO_MD_DL(0x30 + 4 * i) != windows[i])
			return -EIO;
	}
	DPMA_WRITE_AO_MD_DL(NRL2_DPMAIF_MISC_AO_CFG1,
			    value | DPMAIF_MD_AO_REMAP_ENABLE);
	return DPMA_READ_AO_MD_DL(NRL2_DPMAIF_MISC_AO_CFG1) ==
		(value | DPMAIF_MD_AO_REMAP_ENABLE) ? 0 : -EIO;
}

/* Never report success after the second handshake timed out. */
static int post(void __iomem *reg, u32 bits)
{
	u32 value;
	int ret;

	ret = readl_poll_timeout_atomic(reg, value, !(value & BIT(31)), 1, 1000);
	if (ret)
		return ret;
	writel(bits | BIT(31), reg);
	mb();
	return readl_poll_timeout_atomic(reg, value, !(value & BIT(31)), 1, 1000);
}

static int dl_post(u32 reg, u32 bits)
{
	return post(dpmaif_ctrl->dpmaif_pd_dl_base + reg, bits);
}

int bl_dpmaif_doorbell(unsigned int q, unsigned int count)
{
	if (q >= DPMAIF_TXQ_NUM || !count || count >= DPMAIF_UL_DRB_ENTRY_SIZE)
		return -EINVAL;
	dma_wmb();
	return post(dpmaif_ctrl->dpmaif_pd_ul_base + DPMAIF_ULQ_ADD_DESC_CH_n(q),
		    count * DPMAIF_UL_DRB_ENTRY_WORD);
}

/* +8f0cc0, +8f0d3c, +8f8d40. Payloads are not credited twice. */
int bl_dpmaif_refill(u32 frag, u32 bat, u32 pit)
{
	int ret = 0;

	if (frag >= DPMAIF_DL_BAT_ENTRY_SIZE || bat >= DPMAIF_DL_BAT_ENTRY_SIZE ||
	    pit >= DPMAIF_DL_PIT_ENTRY_SIZE)
		return -EINVAL;
	dma_wmb();
	if (frag)
		ret = dl_post(DPMAIF_PD_DL_BAT_ADD, frag | DPMAIF_DL_BAT_FRG_ADD);
	if (!ret && bat)
		ret = dl_post(DPMAIF_PD_DL_BAT_ADD, bat);
	if (!ret && pit)
		ret = dl_post(DPMAIF_PD_DL_PIT_ADD, pit);
	return ret;
}

static int set_bat(bool frag, bool enable)
{
	drv_dpmaif_dl_bat_en(0, enable);
	return dl_post(DPMAIF_PD_DL_BAT_INIT, frag ? DPMAIF_DL_BAT_FRG_INIT : 0);
}

static int start_irqs(void)
{
	void __iomem *base = dpmaif_ctrl->dpmaif_ao_ul_base;
	u32 status;
	int ret;

	/* +8fabf0: the BL8000 enables only the five UL done bits. */
	DPMA_WRITE_PD_MISC(DPMAIF_PD_AP_UL_L2TISAR0, U32_MAX);
	DPMA_WRITE_AO_UL(NRL2_DPMAIF_AO_UL_AP_L2TIMCR0, 0x1f);
	DPMA_WRITE_AO_UL(NRL2_DPMAIF_AO_UL_AP_L2TIMSR0, ~0x1fU);
	ret = readl_poll_timeout(base + NRL2_DPMAIF_AO_UL_AP_L2TIMR0,
				 status, !(status & GENMASK(3, 0)), 10, 20000);
	if (ret)
		return ret;
	DPMA_WRITE_PD_MISC(DPMAIF_PD_AP_DL_L2TISAR0, U32_MAX);
	DPMA_WRITE_AO_UL(NRL2_DPMAIF_AO_UL_APDL_L2TIMCR0, 0x43);
	DPMA_WRITE_AO_UL(NRL2_DPMAIF_AO_UL_APDL_L2TIMSR0, ~0x43U);
	drv_dpmaif_set_dl_interrupt_mask(~0x43U);
	ret = readl_poll_timeout(base + NRL2_DPMAIF_AO_UL_APDL_L2TIMR0,
				 status, !(status & 0x43), 10, 20000);
	if (ret)
		return ret;
	DPMA_WRITE_PD_MISC(DPMAIF_PD_AP_IP_BUSY, U32_MAX);
	DPMA_WRITE_AO_UL(NRL2_DPMAIF_AO_UL_AP_DL_UL_IP_BUSY_MASK, 0);
	return 0;
}

/* +8f0948..8f0be4. Program initial descriptors before publishing BAT. */
static int start_rx(struct dpmaif_rx_queue *rx)
{
	int ret;

	drv_dpmaif_dl_set_remain_minsz(0, DPMAIF_HW_BAT_REMAIN);
	drv_dpmaif_dl_set_bat_bufsz(0, DPMAIF_HW_BAT_PKTBUF);
	drv_dpmaif_dl_set_bat_rsv_len(0, DPMAIF_HW_BAT_RSVLEN);
	drv_dpmaif_dl_set_bid_maxcnt(0, DPMAIF_HW_PKT_BIDCNT);
	drv_dpmaif_dl_set_pkt_align(0, true, DPMAIF_PKT_ALIGN64_MODE);
	drv_dpmaif_dl_set_mtu(DPMAIF_HW_MTU_SIZE);
	drv_dpmaif_dl_set_pit_chknum(0, DPMAIF_HW_CHK_PIT_NUM);
	drv_dpmaif_dl_set_bat_chk_thres(0, DPMAIF_HW_CHK_BAT_NUM);
	drv_dpmaif_dl_set_chk_rbnum(0, DPMAIF_HW_CHK_RB_PIT_NUM);
	drv_dpmaif_dl_set_performance();
	drv_dpmaif_dl_set_apit_idx(0, DPMAIF_DUMMY_PIT_AIDX);
	drv_dpmaif_dl_set_bat_base_addr(0, rx->bat_req.bat_phy_addr);
	drv_dpmaif_dl_set_pit_base_addr(0, rx->pit_phy_addr);
	drv_dpmaif_dl_set_bat_size(0, DPMAIF_DL_BAT_ENTRY_SIZE);
	drv_dpmaif_dl_set_pit_size(0, DPMAIF_DL_PIT_ENTRY_SIZE);
	drv_dpmaif_dl_pit_en(0, true);
	drv_dpmaif_dl_bat_en(0, false);
	ret = dl_post(DPMAIF_PD_DL_BAT_INIT, DPMAIF_DL_BAT_INIT_ALLSET);
	if (!ret)
		ret = dl_post(DPMAIF_PD_DL_PIT_INIT, DPMAIF_DL_PIT_INIT_ALLSET);
	if (ret)
		return ret;
	drv_dpmaif_dl_set_ao_frg_bat_feature(0, true);
	drv_dpmaif_dl_set_ao_frg_bat_bufsz(0, DPMAIF_HW_FRG_PKTBUF);
	drv_dpmaif_dl_set_ao_frag_check_thres(0, DPMAIF_HW_CHK_FRG_NUM);
	drv_dpmaif_dl_set_bat_base_addr(0, rx->bat_frag.bat_phy_addr);
	drv_dpmaif_dl_set_bat_size(0, DPMAIF_DL_BAT_ENTRY_SIZE);
	drv_dpmaif_dl_bat_en(0, false);
	ret = dl_post(DPMAIF_PD_DL_BAT_INIT, DPMAIF_DL_BAT_INIT_ALLSET |
		      DPMAIF_DL_BAT_FRG_INIT);
	if (ret)
		return ret;
	drv_dpmaif_dl_set_ao_chksum_en(0, true);
	ret = bl_dpmaif_refill(DPMAIF_DL_BAT_ENTRY_SIZE - 1,
			      DPMAIF_DL_BAT_ENTRY_SIZE - 1, 0);
	if (!ret)
		ret = set_bat(true, true);
	if (!ret)
		ret = set_bat(false, true);
	return ret;
}

int bl_dpmaif_hw_start(struct hif_dpmaif_ctrl *ctrl, const u32 windows[8],
			bool *touched)
{
	u32 checked[8];
	int i, ret;

	ret = bl_dpmaif_banks(checked);
	if (ret)
		return ret;
	if (memcmp(checked, windows, sizeof(checked)))
		return -ESTALE;
	ret = bl_dpmaif_claimable();
	if (ret)
		return ret;
	ret = bl8000_md_start_permit(MD_SYS1);
	if (ret)
		return ret;
	/* A failed recheck before the first write must not cause a later
	 * stop to idle or reset an engine we did not start programming. */
	*touched = true;
	DPMA_WRITE_PD_MISC(NRL2_DPMAIF_AP_MISC_CG_EN, 0x7f);
	drv_dpmaif_dl_set_wdma();
	ret = program_banks(checked);
	if (ret)
		return ret;
	DPMA_WRITE_AO_UL(NRL2_DPMAIF_AO_UL_AP_L1TIMR0, 0x18600);
	DPMA_WRITE_PD_DL(NRL2_DPMAIF_DL_RESERVE_RW, 0xff);
	ret = start_irqs();
	if (!ret)
		ret = start_rx(&ctrl->rxq[0]);
	if (ret)
		return ret;
	for (i = 0; i < DPMAIF_TXQ_NUM; i++) {
		dma_addr_t a = ctrl->txq[i].drb_phy_addr;

		drv_dpmaif_ul_update_drb_size(i, DPMAIF_UL_DRB_SIZE);
		drv_dpmaif_ul_update_drb_base_addr(i, lower_32_bits(a), upper_32_bits(a));
		drv_dpmaif_ul_rdy_en(i, true);
		drv_dpmaif_ul_arb_en(i, true);
	}
	return 0;
}

static int wait_dl_idle(bool reloading)
{
	void __iomem *base = dpmaif_ctrl->dpmaif_pd_dl_base;
	u32 value;
	int ret;

	ret = readl_poll_timeout(base + DPMAIF_PD_DL_DBG_STA1, value,
				 value != U32_MAX && (value & DPMAIF_DL_IDLE_STS),
				 10, 20000);
	if (ret || !reloading)
		return ret;
	ret = readl_poll_timeout(base + DPMAIF_PD_DL_DBG_STA7, value,
				 value != U32_MAX &&
				 ((value & DPMAIF_DL_FIFO_IDLE_STS) ==
				  DPMAIF_DL_FIFO_IDLE_STS) &&
				 (((value >> 20) & 63) == ((value >> 5) & 63)),
				 10, 20000);
	if (ret)
		return ret;
	return readl_poll_timeout(base + 0x258, value,
				  value != U32_MAX && (value & 1), 10, 20000);
}

/* +8fb048..+8fb7cc: re-credit ignored PIT entries only while the pipeline
 * is idle. Recover the PIT base from our own validated DMA allocation.
 * Return zero to postpone the adjustment when the ring has too little room.
 */
int bl_dpmaif_reload(u32 count)
{
	struct dpmaif_rx_queue *rx = &dpmaif_ctrl->rxq[0];
	u32 indices, size, r, w, a, space, offset, md_count;
	int ret;

	if (!count || count >= DPMAIF_DL_PIT_ENTRY_SIZE)
		return -ERANGE;
	DPMA_WRITE_MD_MISC_DL(NRL2_DPMAIF_PD_MD_DL_RB_PIT_INIT, 0);
	drv_dpmaif_dl_pit_en(0, false);
	ret = dl_post(DPMAIF_PD_DL_PIT_INIT, 0);
	if (!ret)
		ret = wait_dl_idle(true);
	if (ret)
		goto out;
	indices = DPMA_READ_AO_DL(DPMAIF_AO_DL_PIT_STA2);
	r = indices >> 16;
	w = indices & 0xffff;
	a = DPMA_READ_AO_DL(DPMAIF_AO_DL_PIT_STA3) >> 16;
	size = DPMA_READ_AO_DL(DPMAIF_AO_DL_PIT_STA1) & 0xffff;
	if (size != DPMAIF_DL_PIT_ENTRY_SIZE || r >= size || a >= size || w >= size) {
		ret = -EIO;
		goto out;
	}
	space = r <= a ? size - a + r : r - a;
	if (count + DPMAIF_HW_CHK_PIT_NUM >= space) {
		drv_dpmaif_dl_pit_en(0, true);
		ret = dl_post(DPMAIF_PD_DL_PIT_INIT, 0);
		goto out;
	}
	offset = (a + count) % size;
	drv_dpmaif_dl_set_pit_base_addr(0, rx->pit_phy_addr);
	drv_dpmaif_dl_set_pit_size(0, size);
	DPMA_WRITE_PD_DL(NRL2_DPMAIF_DL_PIT_INIT_CON2, indices);
	DPMA_WRITE_PD_DL(NRL2_DPMAIF_DL_PIT_INIT_CON3, offset << 16 | 1);
	ret = dl_post(DPMAIF_PD_DL_PIT_INIT, DPMAIF_DL_PIT_INIT_ALLSET | (w << 4));
	if (ret)
		goto out;
	md_count = DPMA_READ_PD_UL(NRL2_DPMAIF_UL_RESERVE_RW) & ~BIT(31);
	if (md_count >= DPMAIF_DUMMY_PIT_MAX_NUM) {
		ret = -EIO;
		goto out;
	}
	md_count = (md_count + count) % DPMAIF_DUMMY_PIT_MAX_NUM;
	DPMA_WRITE_PD_UL(NRL2_DPMAIF_UL_RESERVE_RW, md_count | BIT(31));
	DPMA_WRITE_PD_UL(NRL2_DPMAIF_UL_RESERVE_AO_RW, 0xff);
	DPMA_WRITE_MD_MISC_DL(NRL2_DPMAIF_PD_MD_MISC_MD_L1TIMSR0, 1);
	ret = count;
out:
	DPMA_WRITE_MD_MISC_DL(NRL2_DPMAIF_PD_MD_DL_RB_PIT_INIT, 0x80);
	return ret;
}

int bl_dpmaif_hw_idle(void)
{
	void __iomem *ul = dpmaif_ctrl->dpmaif_pd_ul_base;
	u32 value;
	int ret;

	DPMA_WRITE_AO_UL(NRL2_DPMAIF_AO_UL_AP_L2TIMSR0, U32_MAX);
	DPMA_WRITE_AO_UL(NRL2_DPMAIF_AO_UL_APDL_L2TIMSR0, U32_MAX);
	drv_dpmaif_ul_all_queue_en(false);
	/* Image +8fabc4..8fabcc: UL field 1 means idle. */
	ret = readl_poll_timeout(ul + DPMAIF_PD_UL_DBG_STA2, value,
				 (value >> DPMAIF_UL_STS_CUR_SHIFT) == DPMAIF_UL_IDLE_STS,
				 10, 20000);
	if (!ret)
		ret = set_bat(true, false);
	if (!ret)
		ret = set_bat(false, false);
	if (!ret) {
		drv_dpmaif_dl_pit_en(0, false);
		ret = dl_post(DPMAIF_PD_DL_PIT_INIT, 0);
	}
	if (!ret)
		ret = wait_dl_idle(false);
	if (ret)
		return ret;
	value = DPMA_READ_AO_MD_DL(NRL2_DPMAIF_MISC_AO_CFG1);
	if (value == U32_MAX)
		return -EIO;
	DPMA_WRITE_AO_MD_DL(NRL2_DPMAIF_MISC_AO_CFG1, value & ~DPMAIF_MD_AO_REMAP_ENABLE);
	return DPMA_READ_AO_MD_DL(NRL2_DPMAIF_MISC_AO_CFG1) &
		DPMAIF_MD_AO_REMAP_ENABLE ? -EIO : 0;
}

/* +8f251c..8f26fc. Write-one reset lines only. */
int bl_dpmaif_hw_reset(struct regmap *infra)
{
	int ret, clear;

	ret = regmap_write(infra, INFRA_RST0_REG_AO, DPMAIF_AO_RST_MASK);
	clear = regmap_write(infra, INFRA_RST1_REG_AO, DPMAIF_AO_RST_MASK);
	if (ret || clear)
		return ret ?: clear;
	ret = regmap_write(infra, INFRA_RST0_REG_PD, DPMAIF_PD_RST_MASK);
	clear = regmap_write(infra, INFRA_RST1_REG_PD, DPMAIF_PD_RST_MASK);
	return ret ?: clear;
}
