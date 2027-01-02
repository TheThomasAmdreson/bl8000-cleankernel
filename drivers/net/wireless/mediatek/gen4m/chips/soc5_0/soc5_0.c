/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2020 MediaTek Inc.
 */

/*
 * BL8000 AXI-only integration, Gen4m e98a79d085446a96344450da24282c2881fcef63.
 * Factory .data+9140 (54 address rows), +9900 (HIF), +b4d0 (FW),
 * +b688 (chip) and .text+1636a0..+1643f4 (DMA). The DEBUG_OPS container
 * is empty because shared core callers check individual fields.
 */
#include "precomp.h"
#include "soc5_0.h"
#include "coda/soc5_0/wf_wfdma_host_dma0.h"
#include "coda/soc5_0/wf_wfdma_mcu_dma0.h"
#include "coda/soc5_0/wf_pse_top.h"
#include "hal_dmashdl_soc5_0.h"
#include "bl8000_wlan.h"
#include <linux/mfd/syscon.h>
#include <linux/of_address.h>
#include <linux/regmap.h>

static uint8_t soc5_0SetRxRingHwAddr(struct RTMP_RX_RING *prRxRing,
		struct BUS_INFO *prBusInfo, uint32_t u4SwRingIdx);

static bool soc5_0WfdmaAllocRxRing(struct GLUE_INFO *prGlueInfo,
		bool fgAllocMem);

static void soc5_0asicConnac2xProcessTxInterrupt(
		struct ADAPTER *prAdapter);

static void soc5_0asicConnac2xProcessRxInterrupt(
	struct ADAPTER *prAdapter);

static void soc5_0asicConnac2xWfdmaManualPrefetch(
	struct GLUE_INFO *prGlueInfo);

static void soc5_0ReadIntStatus(struct ADAPTER *prAdapter,
		uint32_t *pu4IntStatus);

static void configIntMask(struct GLUE_INFO *prGlueInfo,
		u_int8_t enable);

static void soc5_0asicConnac2xWpdmaConfig(struct GLUE_INFO *prGlueInfo,
		u_int8_t enable, bool fgResetHif);

static void soc5_0_triggerInt(struct GLUE_INFO *prGlueInfo);
static void soc5_0_getIntSta(struct GLUE_INFO *prGlueInfo,  uint32_t *pu4Sta);

static int soc5_0_CheckBusHang(void *adapter, uint8_t ucWfResetEnable);
static bool soc5_0_get_sw_interrupt_status(struct ADAPTER *prAdapter,
	uint32_t *status);
static int wf_pwr_on_consys_mcu(void);
static int wf_pwr_off_consys_mcu(void);

struct ECO_INFO soc5_0_eco_table[] = {
	/* HW version,  ROM version,    Factory version */
	{0x00, 0x00, 0xA, 0x1},	/* E1 */
	{0x00, 0x00, 0x0, 0x0}	/* End of table */
};

struct PCIE_CHIP_CR_MAPPING soc5_0_bus2chip_cr_mapping[] = {
	/* chip addr, bus addr, range */
	{0x830c0000, 0x400000, 0x1000},    /* WF_MCU_BUS_CR_REMAP */
	{0x54000000, 0x402000, 0x1000},    /* WFDMA PCIE0 MCU DMA0 */
	{0x55000000, 0x403000, 0x1000},    /* WFDMA PCIE0 MCU DMA1 */
	{0x56000000, 0x404000, 0x1000},    /* WFDMA reserved */
	{0x57000000, 0x405000, 0x1000},    /* WFDMA MCU wrap CR */
	{0x58000000, 0x406000, 0x1000},    /* WFDMA PCIE1 MCU DMA0 (MEM_DMA) */
	{0x59000000, 0x407000, 0x1000},    /* WFDMA PCIE1 MCU DMA1 */
	{0x820c0000, 0x408000, 0x4000},    /* WF_UMAC_TOP (PLE) */
	{0x820c8000, 0x40c000, 0x2000},    /* WF_UMAC_TOP (PSE) */
	{0x820cc000, 0x40e000, 0x2000},    /* WF_UMAC_TOP (PP) */
	{0x83000000, 0x410000, 0x10000},   /* WF_PHY_MAP3 */
	{0x820e0000, 0x420000, 0x0400},    /* WF_LMAC_TOP BN0 (WF_CFG) */
	{0x820e1000, 0x420400, 0x0200},    /* WF_LMAC_TOP BN0 (WF_TRB) */
	{0x820e2000, 0x420800, 0x0400},    /* WF_LMAC_TOP BN0 (WF_AGG) */
	{0x820e3000, 0x420c00, 0x0400},    /* WF_LMAC_TOP BN0 (WF_ARB) */
	{0x820e4000, 0x421000, 0x0400},    /* WF_LMAC_TOP BN0 (WF_TMAC) */
	{0x820e5000, 0x421400, 0x0800},    /* WF_LMAC_TOP BN0 (WF_RMAC) */
	{0x820ce000, 0x421c00, 0x0200},    /* WF_LMAC_TOP (WF_SEC) */
	{0x820e7000, 0x421e00, 0x0200},    /* WF_LMAC_TOP BN0 (WF_DMA) */
	{0x820cf000, 0x422000, 0x1000},    /* WF_LMAC_TOP (WF_PF) */
	{0x820e9000, 0x423400, 0x0200},    /* WF_LMAC_TOP BN0 (WF_WTBLOFF) */
	{0x820ea000, 0x424000, 0x0200},    /* WF_LMAC_TOP BN0 (WF_ETBF) */
	{0x820eb000, 0x424200, 0x0400},    /* WF_LMAC_TOP BN0 (WF_LPON) */
	{0x820ec000, 0x424600, 0x0200},    /* WF_LMAC_TOP BN0 (WF_INT) */
	{0x820ed000, 0x424800, 0x0800},    /* WF_LMAC_TOP BN0 (WF_MIB) */
	{0x820ca000, 0x426000, 0x2000},    /* WF_LMAC_TOP BN0 (WF_MUCOP) */
	{0x820d0000, 0x430000, 0x10000},   /* WF_LMAC_TOP (WF_WTBLON) */
	{0x83080000, 0x450000, 0x10000},   /* WF_PHY_MAP1 */
	{0x83090000, 0x460000, 0x10000},   /* WF_PHY_MAP2 */
	{0xE0200000, 0x470000, 0x10000},   /* WF_UMAC_SYSRAM */
	{0x00400000, 0x480000, 0x10000},   /* WF_MCU_SYSRAM */
	{0x00410000, 0x490000, 0x10000},   /* WF_MCU_SYSRAM (config register) */
	{0x820f0000, 0x4a0000, 0x0400},    /* WF_LMAC_TOP BN1 (WF_CFG) */
	{0x820f1000, 0x4a0600, 0x0200},    /* WF_LMAC_TOP BN1 (WF_TRB) */
	{0x820f2000, 0x4a0800, 0x0400},    /* WF_LMAC_TOP BN1 (WF_AGG) */
	{0x820f3000, 0x4a0c00, 0x0400},    /* WF_LMAC_TOP BN1 (WF_ARB) */
	{0x820f4000, 0x4a1000, 0x0400},    /* WF_LMAC_TOP BN1 (WF_TMAC) */
	{0x820f5000, 0x4a1400, 0x0800},    /* WF_LMAC_TOP BN1 (WF_RMAC) */
	{0x820f7000, 0x4a1e00, 0x0200},    /* WF_LMAC_TOP BN1 (WF_DMA) */
	{0x820f9000, 0x4a3400, 0x0200},    /* WF_LMAC_TOP BN1 (WF_WTBLOFF) */
	{0x820fa000, 0x4a4000, 0x0200},    /* WF_LMAC_TOP BN1 (WF_ETBF) */
	{0x820fb000, 0x4a4200, 0x0400},    /* WF_LMAC_TOP BN1 (WF_LPON) */
	{0x820fc000, 0x4a4600, 0x0200},    /* WF_LMAC_TOP BN1 (WF_INT) */
	{0x820fd000, 0x4a4800, 0x0800},    /* WF_LMAC_TOP BN1 (WF_MIB) */
	{0x820cc000, 0x4a5000, 0x2000},    /* WF_LMAC_TOP BN1 (WF_MUCOP) */
	{0x820c4000, 0x4a8000, 0x4000},    /* WF_LMAC_TOP BN1 (WF_MIB) */
	{0x820b0000, 0x4ae000, 0x1000},    /* [APB2] WFSYS_ON */
	{0x80020000, 0x4b0000, 0x10000},   /* WF_TOP_MISC_OFF */
	{0x81020000, 0x4c0000, 0x10000},   /* WF_TOP_MISC_ON */
	{0x80010000, 0x4d4000, 0x1000},    /* WF_AXIDMA */
	{0x83010000, 0x4e0000, 0x10000},   /* WF_PHY_MAP4 */
	{0x88000000, 0x4f0000, 0x10000},   /* WF_MCU_CFG_LS */
	{0x7c000000, 0x000000, 0x1000000}, /* CONN_INFRA */
	{0x0, 0x0, 0x0} /* End */
};

struct BUS_INFO soc5_0_bus_info = {
	.top_cfg_base = SOC5_0_TOP_CFG_BASE,

	/* host_dma0 for TXP */
	.host_dma0_base = WF_WFDMA_HOST_DMA0_BASE,
	.host_int_status_addr = WF_WFDMA_HOST_DMA0_HOST_INT_STA_ADDR,

	.host_int_txdone_bits =
		(CONNAC2X_WFDMA_TX_DONE_INT0 | CONNAC2X_WFDMA_TX_DONE_INT1 |
		CONNAC2X_WFDMA_TX_DONE_INT2 | CONNAC2X_WFDMA_TX_DONE_INT3 |
		CONNAC2X_WFDMA_TX_DONE_INT4 | CONNAC2X_WFDMA_TX_DONE_INT5 |
		CONNAC2X_WFDMA_TX_DONE_INT6 | CONNAC2X_WFDMA_TX_DONE_INT16 |
		CONNAC2X_WFDMA_TX_DONE_INT17),
	.host_int_rxdone_bits =
		(CONNAC2X_WFDMA_RX_DONE_INT0 |
		 CONNAC2X_WFDMA_RX_DONE_INT2 | CONNAC2X_WFDMA_RX_DONE_INT3 |
		 CONNAC2X_WFDMA_RX_DONE_INT4 | CONNAC2X_WFDMA_RX_DONE_INT5),

	.host_tx_ring_base = WF_WFDMA_HOST_DMA0_WPDMA_TX_RING0_CTRL0_ADDR,
	.host_tx_ring_ext_ctrl_base =
		WF_WFDMA_HOST_DMA0_WPDMA_TX_RING0_EXT_CTRL_ADDR,
	.host_tx_ring_cidx_addr = WF_WFDMA_HOST_DMA0_WPDMA_TX_RING0_CTRL2_ADDR,
	.host_tx_ring_didx_addr = WF_WFDMA_HOST_DMA0_WPDMA_TX_RING0_CTRL3_ADDR,
	.host_tx_ring_cnt_addr = WF_WFDMA_HOST_DMA0_WPDMA_TX_RING0_CTRL1_ADDR,

	.host_rx_ring_base = WF_WFDMA_HOST_DMA0_WPDMA_RX_RING0_CTRL0_ADDR,
	.host_rx_ring_ext_ctrl_base =
		WF_WFDMA_HOST_DMA0_WPDMA_RX_RING0_EXT_CTRL_ADDR,
	.host_rx_ring_cidx_addr = WF_WFDMA_HOST_DMA0_WPDMA_RX_RING0_CTRL2_ADDR,
	.host_rx_ring_didx_addr = WF_WFDMA_HOST_DMA0_WPDMA_RX_RING0_CTRL3_ADDR,
	.host_rx_ring_cnt_addr = WF_WFDMA_HOST_DMA0_WPDMA_RX_RING0_CTRL1_ADDR,

	.bus2chip = soc5_0_bus2chip_cr_mapping,
	.max_static_map_addr = 0x000f0000,

	.tx_ring_fwdl_idx = CONNAC2X_FWDL_TX_RING_IDX,
	.tx_ring_cmd_idx = CONNAC2X_CMD_TX_RING_IDX,
	.tx_ring0_data_idx = 0,
	.tx_ring1_data_idx = 1,
	.tx_ring2_data_idx = 2,
	.fw_own_clear_addr = CONNAC2X_BN0_IRQ_STAT_ADDR,
	.fw_own_clear_bit = PCIE_LPCR_FW_CLR_OWN,
	.fgCheckDriverOwnInt = FALSE,
	.u4DmaMask = 32,
	.ap2wf_remap_1 = CONN_INFRA_CFG_AP2WF_REMAP_1_ADDR,
	.prDmashdlCfg = &rSOC5_0_DmashdlCfg,
	.pdmaSetup = soc5_0asicConnac2xWpdmaConfig,
	.enableInterrupt = asicConnac2xEnablePlatformIRQ,
	.disableInterrupt = asicConnac2xDisablePlatformIRQ,
	.disableSwInterrupt = asicConnac2xDisablePlatformSwIRQ,
	.processTxInterrupt = soc5_0asicConnac2xProcessTxInterrupt,
	.processRxInterrupt = soc5_0asicConnac2xProcessRxInterrupt,
	.tx_ring_ext_ctrl = asicConnac2xWfdmaTxRingExtCtrl,
	.rx_ring_ext_ctrl = asicConnac2xWfdmaRxRingExtCtrl,
	/* null wfdmaManualPrefetch if want to disable manual mode */
	.wfdmaManualPrefetch = soc5_0asicConnac2xWfdmaManualPrefetch,
	.lowPowerOwnRead = asicConnac2xLowPowerOwnRead,
	.lowPowerOwnSet = asicConnac2xLowPowerOwnSet,
	.lowPowerOwnClear = asicConnac2xLowPowerOwnClear,
	.wakeUpWiFi = asicWakeUpWiFi,
	.processSoftwareInterrupt = asicConnac2xProcessSoftwareInterrupt,
	.softwareInterruptMcu = asicConnac2xSoftwareInterruptMcu,
	.hifRst = asicConnac2xHifRst,
	.initPcieInt = NULL,
	.devReadIntStatus = soc5_0ReadIntStatus,
	.DmaShdlInit = soc5_0DmashdlInit,
	.setRxRingHwAddr = soc5_0SetRxRingHwAddr,
	.wfdmaAllocRxRing = soc5_0WfdmaAllocRxRing,

	.rSwWfdmaInfo = {
		.rOps = {
			.init = halSwWfdmaInit,
			.uninit = halSwWfdmaUninit,
			.reset = halSwWfdmaReset,
			.backup = halSwWfdmaBackup,
			.restore = halSwWfdmaRestore,
			.getCidx = halSwWfdmaGetCidx,
			.setCidx = halSwWfdmaSetCidx,
			.getDidx = halSwWfdmaGetDidx,
			.writeCmd = halSwWfdmaWriteCmd,
			.processDmaDone = halSwWfdmaProcessDmaDone,
			.triggerInt = soc5_0_triggerInt,
			.getIntSta = soc5_0_getIntSta,

		},
		.fgIsEnSwWfdma = true,
		.fgIsEnAfterFwdl = false,
		.u4EmiOffsetAddr = 0x7c0537fc,
		.u4EmiOffsetBase = 0,
		.u4EmiOffsetMask = 0xFFFFFF,
		.u4EmiOffset = 0x2bcc00,
		.u4CcifStartAddr = 0x3D008,
		.u4CcifTchnumAddr = 0x3D00C,
		.u4CcifChlNum = 3,
		.u4CpuIdx = 0,
		.u4DmaIdx = 0,
		.u4MaxCnt = TX_RING_SIZE,
	},
};

struct FWDL_OPS_T soc5_0_fw_dl_ops = {
	.downloadFirmware = wlanConnacFormatDownload,
	.downloadByDynMemMap = downloadImgByDynMemMap,
	.getFwInfo = wlanGetConnacFwInfo,
	.phyAction = wlanPhyAction,
};

struct TX_DESC_OPS_T soc5_0_TxDescOps = {
	.fillNicAppend = fillNicTxDescAppend,
	.fillHifAppend = fillTxDescAppendByHostV2,
	.fillTxByteCount = fillConnac2xTxDescTxByteCount,
};

struct RX_DESC_OPS_T soc5_0_RxDescOps = {};

static struct CHIP_DBG_OPS soc5_0_DebugOps;

struct mt66xx_chip_info mt66xx_chip_info_soc5_0 = {
	.bus_info = &soc5_0_bus_info,
	.fw_dl_ops = &soc5_0_fw_dl_ops,
	.prTxDescOps = &soc5_0_TxDescOps,
	.prRxDescOps = &soc5_0_RxDescOps,
	.prDebugOps = &soc5_0_DebugOps,
	.chip_id = SOC5_0_CHIP_ID,
	.should_verify_chip_id = FALSE,
	.sw_sync0 = CONNAC2x_CONN_CFG_ON_CONN_ON_MISC_ADDR,
	.sw_ready_bits = WIFI_FUNC_NO_CR4_READY_BITS,
	.sw_ready_bit_offset =
		CONNAC2x_CONN_CFG_ON_CONN_ON_MISC_DRV_FM_STAT_SYNC_SHFT,
	.patch_addr = SOC5_0_PATCH_START_ADDR,
	.is_support_cr4 = FALSE,
	.is_support_wacpu = FALSE,
	.txd_append_size = SOC5_0_TX_DESC_APPEND_LENGTH,
	.rxd_size = SOC5_0_RX_DESC_LENGTH,
	.init_evt_rxd_size = SOC5_0_RX_DESC_LENGTH,
	.pse_header_length = CONNAC2X_NIC_TX_PSE_HEADER_LENGTH,
	.init_event_size = CONNAC2X_RX_INIT_EVENT_LENGTH,
	.eco_info = soc5_0_eco_table,
	.isNicCapV1 = FALSE,
	.top_hcr = CONNAC2X_TOP_HCR,
	.top_hvr = CONNAC2X_TOP_HVR,
	.top_fvr = CONNAC2X_TOP_FVR,
	.arb_ac_mode_addr = SOC5_0_ARB_AC_MODE_ADDR,
	.custom_oid_interface_version = MTK_CUSTOM_OID_INTERFACE_VERSION,
	.em_interface_version = MTK_EM_INTERFACE_VERSION,
	.asicCapInit = asicConnac2xCapInit,
	.asicEnableFWDownload = NULL,
	.asicGetChipID = asicGetChipID,
	.downloadBufferBin = NULL,
	.is_support_hw_amsdu = TRUE,
	.is_support_asic_lp = TRUE,
	.is_support_wfdma1 = FALSE,
	.is_support_nvram_fragment = TRUE,
	.asicWfdmaReInit = asicConnac2xWfdmaReInit,
	.asicWfdmaReInit_handshakeInit = asicConnac2xWfdmaDummyCrWrite,
	.group5_size = sizeof(struct HW_MAC_RX_STS_GROUP_5),
	.u4LmacWtblDUAddr = CONNAC2X_WIFI_LWTBL_BASE,
	.u4UmacWtblDUAddr = CONNAC2X_WIFI_UWTBL_BASE,
	.wmmcupwron = wf_pwr_on_consys_mcu,
	.wmmcupwroff = wf_pwr_off_consys_mcu,
	.coexpccifon = wlanConnacPccifon,
	.coexpccifoff = wlanConnacPccifoff,
	.get_sw_interrupt_status = soc5_0_get_sw_interrupt_status,
	.chip_capability = BIT(CHIP_CAPA_FW_LOG_TIME_SYNC),
	.checkbushang = soc5_0_CheckBusHang,
	.cmd_max_pkt_size = CFG_TX_MAX_PKT_SIZE, /* size 1600 */
};

struct mt66xx_hif_driver_data mt66xx_driver_data_soc5_0 = {
	.chip_info = &mt66xx_chip_info_soc5_0,
};

static uint8_t soc5_0SetRxRingHwAddr(struct RTMP_RX_RING *prRxRing,
		struct BUS_INFO *prBusInfo, uint32_t u4SwRingIdx)
{
	uint32_t offset = 0;

	/*
	 * RX_RING_EVT_IDX_1     (RX_Ring0) - Rx Event
	 * RX_RING_DATA_IDX_0    (RX_Ring2) - Band0 Rx Data
	 * RX_RING_DATA1_IDX_2   (RX_Ring3) - Band1 Rx Data
	 * RX_RING_TXDONE0_IDX_3 (RX_Ring4) - Band0 Tx Free Done Event
	 * RX_RING_TXDONE1_IDX_4 (RX_Ring5) - Band1 Tx Free Done Event
	*/
	switch (u4SwRingIdx) {
	case RX_RING_EVT_IDX_1:
		offset = 0;
		break;
	case RX_RING_DATA_IDX_0:
		offset = RX_DATA_RING_BASE_IDX * MT_RINGREG_DIFF;
		break;
	case RX_RING_DATA1_IDX_2:
	case RX_RING_TXDONE0_IDX_3:
	case RX_RING_TXDONE1_IDX_4:
		offset = (u4SwRingIdx + 1) * MT_RINGREG_DIFF;
		break;
	default:
		return FALSE;
	}

	prRxRing->hw_desc_base = prBusInfo->host_rx_ring_base + offset;
	prRxRing->hw_cidx_addr = prBusInfo->host_rx_ring_cidx_addr + offset;
	prRxRing->hw_didx_addr = prBusInfo->host_rx_ring_didx_addr + offset;
	prRxRing->hw_cnt_addr = prBusInfo->host_rx_ring_cnt_addr + offset;

	return TRUE;
}

static bool soc5_0WfdmaAllocRxRing(struct GLUE_INFO *prGlueInfo,
		bool fgAllocMem)
{
	/* Band1 Data Rx path */
	if (!halWpdmaAllocRxRing(prGlueInfo,
			RX_RING_DATA1_IDX_2, RX_RING0_SIZE,
			RXD_SIZE, CFG_RX_MAX_PKT_SIZE, fgAllocMem)) {
		DBGLOG(HAL, ERROR, "AllocRxRing[0] fail\n");
		return false;
	}
	/* Band0 Tx Free Done Event */
	if (!halWpdmaAllocRxRing(prGlueInfo,
			RX_RING_TXDONE0_IDX_3, RX_RING1_SIZE,
			RXD_SIZE, RX_BUFFER_AGGRESIZE, fgAllocMem)) {
		DBGLOG(HAL, ERROR, "AllocRxRing[1] fail\n");
		return false;
	}
	/* Band1 Tx Free Done Event */
	if (!halWpdmaAllocRxRing(prGlueInfo,
			RX_RING_TXDONE1_IDX_4, RX_RING1_SIZE,
			RXD_SIZE, RX_BUFFER_AGGRESIZE, fgAllocMem)) {
		DBGLOG(HAL, ERROR, "AllocRxRing[1] fail\n");
		return false;
	}
	return true;
}

static void soc5_0asicConnac2xProcessTxInterrupt(
		struct ADAPTER *prAdapter)
{
	struct GL_HIF_INFO *prHifInfo = &prAdapter->prGlueInfo->rHifInfo;
	struct BUS_INFO *prBusInfo = prAdapter->chip_info->bus_info;
	struct SW_WFDMA_INFO *prSwWfdmaInfo = &prBusInfo->rSwWfdmaInfo;
	union WPDMA_INT_STA_STRUCT rIntrStatus;

	if (test_and_clear_bit(HIF_FLAG_SW_WFDMA_INT_BIT,
			       &prHifInfo->ulIntFlag)) {
		if (prSwWfdmaInfo->rOps.processDmaDone)
			prSwWfdmaInfo->rOps.
				processDmaDone(prAdapter->prGlueInfo);
		else
			DBGLOG(HAL, ERROR, "SwWfdma ops unsupported!");
	}

	rIntrStatus = (union WPDMA_INT_STA_STRUCT)prHifInfo->u4IntStatus;
	if (rIntrStatus.field_conn2x_single.wfdma0_tx_done_16)
		halWpdmaProcessCmdDmaDone(
			prAdapter->prGlueInfo, TX_RING_FWDL_IDX_4);

	if (rIntrStatus.field_conn2x_single.wfdma0_tx_done_17)
		halWpdmaProcessCmdDmaDone(
			prAdapter->prGlueInfo, TX_RING_CMD_IDX_3);

	if (rIntrStatus.field_conn2x_single.wfdma0_tx_done_0) {
		halWpdmaProcessDataDmaDone(
			prAdapter->prGlueInfo, TX_RING_DATA0_IDX_0);
		kalSetTxEvent2Hif(prAdapter->prGlueInfo);
	}

	if (rIntrStatus.field_conn2x_single.wfdma0_tx_done_1) {
		halWpdmaProcessDataDmaDone(
			prAdapter->prGlueInfo, TX_RING_DATA1_IDX_1);
		kalSetTxEvent2Hif(prAdapter->prGlueInfo);
	}

	if (rIntrStatus.field_conn2x_single.wfdma0_tx_done_2) {
		halWpdmaProcessDataDmaDone(
			prAdapter->prGlueInfo, TX_RING_DATA2_IDX_2);
		kalSetTxEvent2Hif(prAdapter->prGlueInfo);
	}
}

static void soc5_0asicConnac2xProcessRxInterrupt(
	struct ADAPTER *prAdapter)
{
	struct GL_HIF_INFO *prHifInfo = &prAdapter->prGlueInfo->rHifInfo;
	union WPDMA_INT_STA_STRUCT rIntrStatus;

	rIntrStatus = (union WPDMA_INT_STA_STRUCT)prHifInfo->u4IntStatus;
	if (rIntrStatus.field_conn2x_single.wfdma0_rx_done_0 ||
	    (prAdapter->u4NoMoreRfb & BIT(RX_RING_EVT_IDX_1)))
		halRxReceiveRFBs(prAdapter, RX_RING_EVT_IDX_1, FALSE);

	if (rIntrStatus.field_conn2x_single.wfdma0_rx_done_2 ||
		(prAdapter->u4NoMoreRfb & BIT(RX_RING_DATA_IDX_0)))
		halRxReceiveRFBs(prAdapter, RX_RING_DATA_IDX_0, TRUE);

	if (rIntrStatus.field_conn2x_single.wfdma0_rx_done_3 ||
		(prAdapter->u4NoMoreRfb & BIT(RX_RING_DATA1_IDX_2)))
		halRxReceiveRFBs(prAdapter, RX_RING_DATA1_IDX_2, TRUE);

	if (rIntrStatus.field_conn2x_single.wfdma0_rx_done_4 ||
		(prAdapter->u4NoMoreRfb & BIT(RX_RING_TXDONE0_IDX_3)))
		halRxReceiveRFBs(prAdapter, RX_RING_TXDONE0_IDX_3, TRUE);

	if (rIntrStatus.field_conn2x_single.wfdma0_rx_done_5 ||
		(prAdapter->u4NoMoreRfb & BIT(RX_RING_TXDONE1_IDX_4)))
		halRxReceiveRFBs(prAdapter, RX_RING_TXDONE1_IDX_4, TRUE);
}

static void soc5_0SetMDRXRingPriorityInterrupt(struct ADAPTER *prAdapter)
{
	u_int32_t val = 0;

	HAL_MCR_RD(prAdapter,
		WF_WFDMA_HOST_DMA0_WPDMA_INT_RX_PRI_SEL_ADDR, &val);
	val |= BIT(1) | BITS(6, 9);
	HAL_MCR_WR(prAdapter,
		WF_WFDMA_HOST_DMA0_WPDMA_INT_RX_PRI_SEL_ADDR, val);
}

static void soc5_0asicConnac2xWfdmaManualPrefetch(
	struct GLUE_INFO *prGlueInfo)
{
	struct ADAPTER *prAdapter = prGlueInfo->prAdapter;
	u_int32_t val = 0;
	uint32_t u4WrVal = 0x00000004, u4Addr = 0;

	HAL_MCR_RD(prAdapter, WF_WFDMA_HOST_DMA0_WPDMA_GLO_CFG_ADDR, &val);
	/* disable prefetch offset calculation auto-mode */
	val &=
	~WF_WFDMA_HOST_DMA0_WPDMA_GLO_CFG_CSR_DISP_BASE_PTR_CHAIN_EN_MASK;
	HAL_MCR_WR(prAdapter, WF_WFDMA_HOST_DMA0_WPDMA_GLO_CFG_ADDR, val);

	/* Rx ring */
	HAL_MCR_WR(prAdapter, WF_WFDMA_HOST_DMA0_WPDMA_RX_RING0_EXT_CTRL_ADDR,
		   u4WrVal);
	u4WrVal += 0x00400000;
	for (u4Addr = WF_WFDMA_HOST_DMA0_WPDMA_RX_RING2_EXT_CTRL_ADDR;
	     u4Addr <= WF_WFDMA_HOST_DMA0_WPDMA_RX_RING5_EXT_CTRL_ADDR;
	     u4Addr += 0x4) {
		HAL_MCR_WR(prAdapter, u4Addr, u4WrVal);
		u4WrVal += 0x00400000;
	}

	/* MD Rx ring */
	HAL_MCR_WR(prAdapter,
		   WF_WFDMA_HOST_DMA0_WPDMA_RX_RING1_EXT_CTRL_ADDR,
		   u4WrVal);
	u4WrVal += 0x00400000;
	for (u4Addr = WF_WFDMA_HOST_DMA0_WPDMA_RX_RING6_EXT_CTRL_ADDR;
	     u4Addr <= WF_WFDMA_HOST_DMA0_WPDMA_RX_RING9_EXT_CTRL_ADDR;
	     u4Addr += 0x4) {
		HAL_MCR_WR(prAdapter, u4Addr, u4WrVal);
		u4WrVal += 0x00400000;
	}

	/* Tx ring */
	for (u4Addr = WF_WFDMA_HOST_DMA0_WPDMA_TX_RING0_EXT_CTRL_ADDR;
	     u4Addr <= WF_WFDMA_HOST_DMA0_WPDMA_TX_RING2_EXT_CTRL_ADDR;
	     u4Addr += 0x4) {
		HAL_MCR_WR(prAdapter, u4Addr, u4WrVal);
		u4WrVal += 0x00400000;
	}

	for (u4Addr = WF_WFDMA_HOST_DMA0_WPDMA_TX_RING16_EXT_CTRL_ADDR;
	     u4Addr <= WF_WFDMA_HOST_DMA0_WPDMA_TX_RING17_EXT_CTRL_ADDR;
	     u4Addr += 0x4) {
		HAL_MCR_WR(prAdapter, u4Addr, u4WrVal);
		u4WrVal += 0x00400000;
	}

	/* MD Tx ring */
	for (u4Addr = WF_WFDMA_HOST_DMA0_WPDMA_TX_RING8_EXT_CTRL_ADDR;
	     u4Addr <= WF_WFDMA_HOST_DMA0_WPDMA_TX_RING10_EXT_CTRL_ADDR;
	     u4Addr += 0x4) {
		HAL_MCR_WR(prAdapter, u4Addr, u4WrVal);
		u4WrVal += 0x00400000;
	}
	/* Factory .text+0x163d08..0x163d20. TX18 follows TX10 at
	 * 0x04800004. Rewinding to 0x04000004 would alias TX9. */
	HAL_MCR_WR(prAdapter,
		   WF_WFDMA_HOST_DMA0_WPDMA_TX_RING18_EXT_CTRL_ADDR,
		   u4WrVal);
	u4WrVal += 0x00400000;

	/* fill last dummy ring */
	HAL_MCR_WR(prAdapter, WF_WFDMA_HOST_DMA0_WPDMA_TX_RING19_EXT_CTRL_ADDR,
		   u4WrVal);

	soc5_0SetMDRXRingPriorityInterrupt(prAdapter);

	/* reset dma TRX idx */
	HAL_MCR_WR(prAdapter,
		WF_WFDMA_HOST_DMA0_WPDMA_RST_DTX_PTR_ADDR, 0xFFFFFFFF);
	HAL_MCR_WR(prAdapter,
		WF_WFDMA_HOST_DMA0_WPDMA_RST_DRX_PTR_ADDR, 0xFFFFFFFF);
}

static void soc5_0ReadIntStatus(struct ADAPTER *prAdapter,
		uint32_t *pu4IntStatus)
{
	uint32_t u4RegValue = 0, u4WrValue = 0;
	struct GL_HIF_INFO *prHifInfo = &prAdapter->prGlueInfo->rHifInfo;
	struct BUS_INFO *prBusInfo = prAdapter->chip_info->bus_info;

	*pu4IntStatus = 0;

	HAL_MCR_RD(prAdapter,
		WF_WFDMA_HOST_DMA0_HOST_INT_STA_ADDR, &u4RegValue);

	if (HAL_IS_CONNAC2X_EXT_RX_DONE_INTR(
		    u4RegValue, prBusInfo->host_int_rxdone_bits)) {
		*pu4IntStatus |= WHISR_RX0_DONE_INT;
		u4WrValue |= (u4RegValue & prBusInfo->host_int_rxdone_bits);
	}

	if (HAL_IS_CONNAC2X_EXT_TX_DONE_INTR(
		    u4RegValue, prBusInfo->host_int_txdone_bits)) {
		*pu4IntStatus |= WHISR_TX_DONE_INT;
		u4WrValue |= (u4RegValue & prBusInfo->host_int_txdone_bits);
	}

	if (prHifInfo->ulIntFlag & HIF_FLAG_SW_WFDMA_INT)
		*pu4IntStatus |= WHISR_TX_DONE_INT;

	if (u4RegValue & CONNAC_MCU_SW_INT) {
		*pu4IntStatus |= WHISR_D2H_SW_INT;
		u4WrValue |= (u4RegValue & CONNAC_MCU_SW_INT);
	}

	prHifInfo->u4IntStatus = u4RegValue;

	/* clear interrupt */
	HAL_MCR_WR(prAdapter,
		WF_WFDMA_HOST_DMA0_HOST_INT_STA_ADDR, u4WrValue);
}

static void configIntMask(struct GLUE_INFO *prGlueInfo,
		u_int8_t enable)
{
	union WPDMA_INT_MASK IntMask;
	uint32_t u4Addr = 0, u4Val = 0;

	u4Addr = enable ? WF_WFDMA_HOST_DMA0_HOST_INT_ENA_SET_ADDR :
		WF_WFDMA_HOST_DMA0_HOST_INT_ENA_CLR_ADDR;

	IntMask.word = 0;
	IntMask.field_conn2x_single.wfdma0_rx_done_0 = 1;
	IntMask.field_conn2x_single.wfdma0_rx_done_2 = 1;
	IntMask.field_conn2x_single.wfdma0_rx_done_3 = 1;
	IntMask.field_conn2x_single.wfdma0_rx_done_4 = 1;
	IntMask.field_conn2x_single.wfdma0_rx_done_5 = 1;
	IntMask.field_conn2x_single.wfdma0_tx_done_0 = 1;
	IntMask.field_conn2x_single.wfdma0_tx_done_1 = 1;
	IntMask.field_conn2x_single.wfdma0_tx_done_2 = 1;
	IntMask.field_conn2x_single.wfdma0_tx_done_16 = 1;
	IntMask.field_conn2x_single.wfdma0_tx_done_17 = 1;
	IntMask.field_conn2x_single.wfdma0_mcu2host_sw_int_en = 1;

	HAL_MCR_WR(prGlueInfo->prAdapter, u4Addr, IntMask.word);

	HAL_MCR_RD(prGlueInfo->prAdapter,
		   WF_WFDMA_HOST_DMA0_HOST_INT_ENA_ADDR, &u4Val);

	DBGLOG(HAL, TRACE,
	       "HOST_INT_STA(0x%08x):0x%08x, En:%u, Word:0x%08x\n",
	       WF_WFDMA_HOST_DMA0_HOST_INT_ENA_ADDR,
	       u4Val,
	       enable,
	       IntMask.word);
}

static void configWfdmaRxRingThreshold(struct ADAPTER *prAdapter)
{
	uint32_t u4OldVal = 0, u4NewVal = 0;

	if (!prAdapter)
		return;

	HAL_MCR_RD(prAdapter, WF_WFDMA_HOST_DMA0_WPDMA_PAUSE_RX_Q_TH10_ADDR,
		&u4OldVal);
	u4NewVal = u4OldVal &
		WF_WFDMA_HOST_DMA0_WPDMA_PAUSE_RX_Q_TH10_RX_DMAD_TH1_MASK;
	u4NewVal += (4 <<
		WF_WFDMA_HOST_DMA0_WPDMA_PAUSE_RX_Q_TH10_RX_DMAD_TH0_SHFT);
	HAL_MCR_WR(prAdapter, WF_WFDMA_HOST_DMA0_WPDMA_PAUSE_RX_Q_TH10_ADDR,
		u4NewVal);
	DBGLOG(HAL, TRACE, "RX_RING[0, 1] TH(0x%x) from 0x%x to 0x%x\n",
			WF_WFDMA_HOST_DMA0_WPDMA_PAUSE_RX_Q_TH10_ADDR,
			u4OldVal,
			u4NewVal);
}

static void soc5_0asicConnac2xWpdmaConfig(struct GLUE_INFO *prGlueInfo,
		u_int8_t enable, bool fgResetHif)
{
	struct ADAPTER *prAdapter = prGlueInfo->prAdapter;
	union WPDMA_GLO_CFG_STRUCT GloCfg;
	uint32_t u4DmaCfgCr;
	struct BUS_INFO *prBusInfo =
			prGlueInfo->prAdapter->chip_info->bus_info;

	asicConnac2xWfdmaControl(prGlueInfo, 0, enable);
	u4DmaCfgCr = asicConnac2xWfdmaCfgAddrGet(prGlueInfo, 0);
	HAL_MCR_RD(prAdapter, u4DmaCfgCr, &GloCfg.word);

	configIntMask(prGlueInfo, enable);

	if (enable) {
		u4DmaCfgCr = asicConnac2xWfdmaCfgAddrGet(prGlueInfo, 0);
		GloCfg.field_conn2x.tx_dma_en = 1;
		GloCfg.field_conn2x.rx_dma_en = 1;
		GloCfg.field_conn2x.pdma_addr_ext_en =
			(prBusInfo->u4DmaMask > 32) ? 1 : 0;
		HAL_MCR_WR(prAdapter, u4DmaCfgCr, GloCfg.word);
		configWfdmaRxRingThreshold(prAdapter);
	}
	/* Both paths in V10 and EEA converge at .text+0x16388c.
	 * +0x1638b4..0x1638bc writes 0x0f14 at 0x7c024260 + 0x88. */
	HAL_MCR_WR(prAdapter, WF_WFDMA_HOST_DMA0_HOST_PER_DLY_INT_CFG_ADDR,
		   0x00000f14);
}

static void soc5_0_triggerInt(struct GLUE_INFO *prGlueInfo)
{
	struct mt66xx_chip_info *prChipInfo;
	struct BUS_INFO *prBusInfo;
	struct SW_WFDMA_INFO *prSwWfdmaInfo;

	prChipInfo = prGlueInfo->prAdapter->chip_info;
	prBusInfo = prChipInfo->bus_info;
	prSwWfdmaInfo = &prBusInfo->rSwWfdmaInfo;

	HAL_MCR_WR(prGlueInfo->prAdapter,
		   prSwWfdmaInfo->u4CcifTchnumAddr,
		   prSwWfdmaInfo->u4CcifChlNum);
}

static void soc5_0_getIntSta(struct GLUE_INFO *prGlueInfo,  uint32_t *pu4Sta)
{
	struct mt66xx_chip_info *prChipInfo;
	struct BUS_INFO *prBusInfo;
	struct SW_WFDMA_INFO *prSwWfdmaInfo;

	prChipInfo = prGlueInfo->prAdapter->chip_info;
	prBusInfo = prChipInfo->bus_info;
	prSwWfdmaInfo = &prBusInfo->rSwWfdmaInfo;

	HAL_MCR_RD(prGlueInfo->prAdapter,
		   prSwWfdmaInfo->u4CcifStartAddr,
		   pu4Sta);
}

/* Power and coexistence are serialized by WMT. Only the SW IRQ thread
 * also accesses the force-wake bit. No power transition overlaps a live
 * IRQ, since the owner frees both IRQs before calling wmmcupwroff.
 */
static bool wf_requested;
static bool wf_cleanup;
static bool vfe_owned;
static bool pccif_owned;

static void __iomem *wf_reg(u32 addr)
{
	return (u8 __iomem *)mt66xx_chip_info_soc5_0.CSRBaseAddress +
	       (addr - 0x18000000);
}

/* The addresses below are compile-time members of the factory sequence.
 * No externally supplied offset is accepted.
 */
static int wf_rmw(u32 addr, u32 clear, u32 set)
{
	void __iomem *reg = wf_reg(addr);
	u32 old = readl(reg);

	if (old == ~0U || old == HIF_DEADFEED_VALUE)
		return -EIO;
	writel((old & ~clear) | set, reg);
	return 0;
}

static int wf_poll(u32 addr, u32 mask, u32 expected, unsigned int delay,
		   unsigned int retries, bool any_set)
{
	u32 v;

	for (;;) {
		v = readl(wf_reg(addr));
		if (v != ~0U && v != HIF_DEADFEED_VALUE &&
		    (any_set ? (v & mask) != 0 : (v & mask) == expected))
			return 0;
		if (!retries--)
			return -ETIMEDOUT;
		usleep_range(delay, delay + 50);
	}
}

static int wf_force(bool enable)
{
	int ret;

	if (!bl8000_wlan_owns_power() ||
	    !mt66xx_chip_info_soc5_0.CSRBaseAddress)
		return -EHOSTDOWN;
	ret = wf_rmw(CONN_INFRA_WAKEUP_WF_ADDR, BIT(0), enable ? BIT(0) : 0);
	if (ret || !enable)
		return ret;
	return wf_poll(CONN_HW_VER_ADDR, ~0U, CONNSYS_VERSION_ID, 1000, 11, false);
}

/* .text+1648b4..164ad8 enables the MCU and infra bus timeout detectors.
 * Preserve the pulse edges and order even for bits in the same register.
 */
static int wf_timeout_setup(void)
{
	static const struct {
		u32 reg, clear, set;
	} seq[] = {
		{ DEBUG_CTRL_AO_WFMCU_PWA_CTRL0, 0, BIT(3) },
		{ DEBUG_CTRL_AO_WFMCU_PWA_CTRL0, 0, BIT(9) },
		{ DEBUG_CTRL_AO_WFMCU_PWA_CTRL0, BIT(9), 0 },
		{ DEBUG_CTRL_AO_WFMCU_PWA_CTRL0, 0xffff0000, 0x04f50000 },
		{ DEBUG_CTRL_AO_WFMCU_PWA_CTRL3, 0, BIT(16) },
		{ DEBUG_CTRL_AO_WFMCU_PWA_CTRL0, 0, 0x1c },
		{ DEBUG_CTRL_AO_CONN_INFRA_CTRL0, 0, BIT(9) },
		{ DEBUG_CTRL_AO_CONN_INFRA_CTRL0, 0xffff0000, 0x30e00000 },
		{ DEBUG_CTRL_AO_CONN_INFRA_CTRL0, 0, BIT(2) },
		{ DEBUG_CTRL_AO_CONN_INFRA_CTRL0, 0, BIT(3) },
		{ DEBUG_CTRL_AO_CONN_INFRA_CTRL0, 0, BIT(4) },
		{ DEBUG_CTRL_AO_CONN_INFRA_CTRL0, BIT(9), 0 },
	};
	unsigned int i;
	int ret;

	ret = wf_rmw(BUSHANGCR_BUS_HANG, 0xff, 3);
	if (!ret)
		ret = wf_rmw(BUSHANGCR_BUS_HANG, 0, 0x90000000);
	if (ret)
		return ret;
	writel(WF_MCUSYS_INFRA_BUS_FULL_U_DEBUG_CTRL_AO_BASE,
	       wf_reg(WF_MCU_BUS_CR_AP2WF_REMAP_1));
	for (i = 0; i < ARRAY_SIZE(seq); ++i) {
		ret = wf_rmw(seq[i].reg, seq[i].clear, seq[i].set);
		if (ret)
			return ret;
	}
	return 0;
}

/* .text+164464. Both firmware hashes were verified before conninfra
 * activation. Keep the WM CPU in reset until both WMMCU writes complete.
 */
static int wf_pwr_on_consys_mcu(void)
{
	enum bl8000_wlan_stage stage = BL_WLAN_WM_POWER;
	int ret, release;

	bl8000_wlan_stage(BL_WLAN_WM_POWER);
	if (wf_requested || wf_cleanup)
		return bl8000_wlan_fail(BL_WLAN_WM_POWER, -EBUSY);
	ret = wf_force(true);
	if (!ret)
		ret = wf_rmw(WFSYS_CPU_SW_RST_B_ADDR, BIT(0), 0);
	if (!ret)
		ret = wf_rmw(CONN_INFRA_WF_SLP_CTRL, BIT(0), 0);
	if (ret)
		goto out;
	wf_requested = true;
	stage = BL_WLAN_WM_DOMAIN;
	ret = wf_rmw(WFSYS_ON_TOP_PWR_CTL_ADDR, 0xffff0080, 0x57460080);
	if (!ret)
		ret = wf_poll(TOP_DBG_DUMMY_3_CONNSYS_PWR_STATUS_ADDR,
			      BIT(30), BIT(30), 500, 11, false);
	if (!ret) {
		stage = BL_WLAN_WM_SLEEP;
		ret = wf_poll(CONN_INFRA_WF_SLP_STATUS, 0xa0000000, 0, 500, 101, false);
	}
	if (!ret)
		ret = wf_poll(WF_TOP_SLPPROT_ON_STATUS, BIT(23), 0, 500, 101, false);
	if (!ret)
		ret = wf_poll(WF_TOP_SLPPROT_ON_STATUS, BIT(21), 0, 500, 101, false);
	if (!ret) {
		stage = BL_WLAN_WM_VERSION;
		ret = wf_poll(WFSYS_VERSION_ID_ADDR, ~0U, WFSYS_VERSION_ID, 500, 11, false);
	}
	if (!ret) {
		stage = BL_WLAN_WM_POWER;
		ret = wf_timeout_setup();
	}
	if (!ret)
		ret = bl8000_wlan_wmmcu_load();
	if (!ret) {
		bl8000_wlan_stage(BL_WLAN_WM_POWER);
		wmb();
		ret = wf_rmw(WFSYS_CPU_SW_RST_B_ADDR, 0, BIT(0));
	}
	if (!ret) {
		stage = BL_WLAN_WM_ROM;
		ret = wf_poll(CONNAC2X_MAILBOX_DBG_ADDR, ~0U,
			      CONNSYS_ROM_DONE_CHECK, 1000, 1000, false);
	}
out:
	release = wf_force(false);
	if (ret)
		return bl8000_wlan_fail(stage, ret);
	return release ? bl8000_wlan_fail(BL_WLAN_WM_POWER, release) : 0;
}

static int wf_emi_pulse(u32 mask)
{
	void __iomem *reg = wf_reg(CONN_INFRA_WFSYS_EMI_REQ_ADDR);
	u32 old = readl(reg);

	if (old == ~0U || old == HIF_DEADFEED_VALUE)
		return -EIO;
	writel(old | mask, reg);
	writel(old & ~mask, reg);
	return 0;
}

/* .text+164d3c. A timeout cannot be treated as a clean PG edge.
 * Retain enough state to retry without re-entering an already-off MCU.
 */
static int wf_pwr_off_consys_mcu(void)
{
	int ret, release;

	if (!wf_requested && !wf_cleanup)
		return 0;
	bl8000_wlan_stage(BL_WLAN_WM_OFF);
	ret = wf_force(true);
	if (ret)
		goto out;
	if (wf_requested) {
		ret = wf_rmw(CONN_INFRA_WF_SLP_CTRL, 0, BIT(0));
		if (!ret)
			ret = wf_poll(CONN_INFRA_WF_SLP_STATUS, BIT(25), BIT(25),
				      500, 101, false);
		if (!ret)
			ret = wf_poll(CONN_INFRA_WF_SLP_STATUS, 0xa0000000, 0,
				      500, 101, true);
		if (!ret)
			ret = wf_rmw(WFSYS_ON_TOP_PWR_CTL_ADDR, 0xffff0080, 0x57460000);
		if (!ret)
			ret = wf_poll(TOP_DBG_DUMMY_3_CONNSYS_PWR_STATUS_ADDR,
				      BIT(30), 0, 500, 11, false);
		if (ret)
			goto out;
		wf_requested = false;
		wf_cleanup = true;
	}
	ret = wf_rmw(WFSYS_SW_RST_B_ADDR, BIT(0), 0);
	if (!ret)
		ret = wf_rmw(WFSYS_SW_RST_B_ADDR, 0, BIT(0));
	if (!ret)
		ret = wf_rmw(WB_SLP_TOP_CK_1, BIT(0), 0);
	if (!ret)
		ret = wf_poll(WB_SLP_TOP_CK_1, BIT(1), 0, 500, 101, false);
	if (!ret)
		ret = wf_emi_pulse(BIT(0));
	if (!ret)
		ret = wf_emi_pulse(BIT(5));
	if (!ret)
		udelay(50);
out:
	release = wf_force(false);
	ret = ret ?: release;
	if (ret)
		return bl8000_wlan_fail(BL_WLAN_WM_OFF, ret);
	wf_cleanup = false;
	return 0;
}

static bool soc5_0_get_sw_interrupt_status(struct ADAPTER *ad, u32 *status)
{
	u32 bits = 0;
	int ret, release;

	if (!status || !ad || !bl8000_wlan_owns_power())
		return false;
	ret = wf_force(true);
	if (!ret) {
		bits = readl(wf_reg(AP2WF_PCCIF_RCHNUM));
		if (bits == ~0U || bits == HIF_DEADFEED_VALUE)
			ret = -EIO;
		else
			writel(bits, wf_reg(AP2WF_PCCIF_ACK));
	}
	release = wf_force(false);
	if (ret || release)
		return false;
	*status = bits;
	return true;
}

static int soc5_0_CheckBusHang(void *adapter, u8 allow_reset)
{
	if (!bl8000_wlan_owns_power())
		return 1;
	if (conninfra_reg_readable() &&
	    !(readl(wf_reg(CONN_INFRA_WF_SLP_STATUS)) & BIT(31)) &&
	    readl(wf_reg(WF_MCU_CFG_LS_BASE_ADDR)) == 0x02050000 &&
	    !(readl(wf_reg(0x1806016c)) & BIT(0)))
		return 0;
	if (allow_reset && conninfra_is_bus_hang() != CONNINFRA_ERR_RST_ONGOING) {
		glSetRstReason(RST_ACCESS_REG_FAIL);
		kalSetRstEvent();
	}
	return 1;
}

/* +165a08 and +165a64 use the PMIC provider on this image, not a
 * register map from an unrelated PMIC. A failed vote is also unwound.
 */
int bl8000_wlan_vfe_enable(struct ADAPTER *ad)
{
	struct WIFI_CFG_PARAM_STRUCT *cfg;
	int ret;

	bl8000_wlan_stage(BL_WLAN_VFE28);
	if (!ad || !ad->prGlueInfo || !bl8000_wlan_owns_power() ||
	    READ_ONCE(g_NvramFsm) != NVRAM_STATE_READY)
		return bl8000_wlan_fail(BL_WLAN_VFE28, -ENODATA);
	cfg = ad->prGlueInfo->rRegInfo.prNvramSettings;
	if (!cfg || (u8 *)cfg != g_aucNvram)
		return bl8000_wlan_fail(BL_WLAN_VFE28, -EINVAL);
	if (!cfg->ucSupportCoAnt)
		return 0;
	WRITE_ONCE(vfe_owned, true);
	ret = connectivity_export_pmic_ldo_vfe28_lp(8, 0, 1, 0);
	if (ret)
		return bl8000_wlan_fail(BL_WLAN_VFE28, ret);
	return 0;
}

static struct device_node *wf_of_node(const char *compat, phys_addr_t base)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, compat);
	struct resource res;

	if (!np || !of_device_is_available(np) || of_address_to_resource(np, 0, &res) ||
	    res.start != base || resource_size(&res) != 0x1000) {
		of_node_put(np);
		return NULL;
	}
	return np;
}

static int wf_pericfg(void)
{
	struct device_node *node = wf_of_node("mediatek,pericfg", 0x10003000);
	struct regmap *map;

	if (!node)
		return -ENODEV;
	map = syscon_node_to_regmap(node);
	of_node_put(node);
	if (IS_ERR(map))
		return PTR_ERR(map);
	return regmap_write(map, 0x220, 0);
}

/* Factory uses AP CCIF4 co-existence only. Never address MD CCIF4,
 * AP CCIF0 or shared modem memory. */
int wlanConnacPccifon(void)
{
	struct device_node *node;
	int ret;

	bl8000_wlan_stage(BL_WLAN_PCCIF);
	if (!bl8000_wlan_owns_power())
		return bl8000_wlan_fail(BL_WLAN_PCCIF, -EHOSTDOWN);
	node = wf_of_node("mediatek,ap_ccif4", 0x1024c000);
	if (!node)
		return bl8000_wlan_fail(BL_WLAN_PCCIF, -ENODEV);
	of_node_put(node);
	ret = wf_pericfg();
	if (ret)
		return bl8000_wlan_fail(BL_WLAN_PCCIF, ret);
	WRITE_ONCE(pccif_owned, true);
	return 0;
}

int wlanConnacPccifoff(void)
{
	struct device_node *node;
	void __iomem *base;
	int ret;

	if (!pccif_owned)
		return 0;
	if (!bl8000_wlan_owns_power())
		return -EHOSTDOWN;
	node = wf_of_node("mediatek,ap_ccif4", 0x1024c000);
	if (!node)
		return -ENODEV;
	base = of_iomap(node, 0);
	of_node_put(node);
	if (!base)
		return -ENOMEM;
	ret = wf_pericfg();
	if (!ret) {
		writel(0xff, base + 0x14);
		WRITE_ONCE(pccif_owned, false);
	}
	iounmap(base);
	return ret;
}

bool bl8000_wlan_owns_rf(void)
{
	return READ_ONCE(pccif_owned) || READ_ONCE(vfe_owned);
}

int bl8000_wlan_rf_off(void)
{
	int ccif, ret = 0;

	ccif = wlanConnacPccifoff();
	if (ccif)
		bl8000_wlan_fail(BL_WLAN_PCCIF, ccif);
	if (vfe_owned) {
		ret = connectivity_export_pmic_ldo_vfe28_lp(8, 0, 0, 0);
		if (!ret)
			WRITE_ONCE(vfe_owned, false);
		else
			bl8000_wlan_fail(BL_WLAN_VFE28, ret);
	}
	return ccif ?: ret;
}
