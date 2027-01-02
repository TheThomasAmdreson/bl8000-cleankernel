# SPDX-License-Identifier: GPL-2.0-only
# MediaTek Gen4m e98a79d08544. Linux 4.19.191, SOC5_0 AXI, one active role.
obj-$(CONFIG_MTK_BL8000_WLAN) += bl8000-gen4m.o

gen4m-dir := $(srctree)/$(src)
connectivity-dir := $(srctree)/drivers/misc/mediatek/connectivity
ccflags-y += -I$(gen4m-dir)/os
ccflags-y += -I$(gen4m-dir)/os/linux/include
ccflags-y += -I$(gen4m-dir)/include
ccflags-y += -I$(gen4m-dir)/include/nic
ccflags-y += -I$(gen4m-dir)/include/mgmt
ccflags-y += -I$(gen4m-dir)/include/chips
ccflags-y += -I$(gen4m-dir)/os/linux/hif/common/include
ccflags-y += -I$(gen4m-dir)/os/linux/hif/axi/include
ccflags-y += -I$(connectivity-dir)/wmt/include
ccflags-y += -I$(connectivity-dir)/conninfra/include
ccflags-y += -I$(connectivity-dir)/connfem/include
ccflags-y += -I$(srctree)/net

ccflags-y += -DLINUX -DSOC5_0 -D_HIF_AXI=1 -DDBG=0 -DBUILD_QA_DBG=0 \
	-DCFG_SUPPORT_CONNAC2X=1 -DCFG_SUPPORT_CONNAC2X_2x2=1 \
	-DCONFIG_NUM_OF_WFDMA_RX_RING=3 -DCONFIG_NUM_OF_WFDMA_TX_RING=0 \
	-DCFG_POWER_ON_DOWNLOAD_EMI_ROM_PATCH=1 -DCFG_ROM_PATCH_NO_SEM_CTRL=1 \
	-DCFG_DOWNLOAD_DYN_MEMORY_MAP=1 -DCFG_WIFI_IP_SET=1 \
	-DCFG_ANDORID_CONNINFRA_SUPPORT=1 -DCFG_SUPPORT_CONNINFRA=1 \
	-DCFG_SUPPORT_PRE_ON_PHY_ACTION=1 -DCFG_MTK_ANDROID_WMT=1 \
	-DCFG_MTK_ANDROID_EMI=1 -DCFG_SUPPORT_802_11AX=1 \
	-DCONFIG_MTK_WIFI_HE80 -DCFG_SUPPORT_TWT=1 -DCFG_TWT_SMART_STA=0 \
	-DCFG_TWT_STA_DIRECT_TEARDOWN=0 -DCFG_SUPPORT_802_11BE=0 \
	-DCFG_SUPPORT_WIFI_6G=0 -DCFG_SUPPORT_CHNL_CONFLICT_REVISE=0

# Integration choices. Start via mtk_wcn_wlan_gen4_init() from WMT.
# Leave the stock world regulatory policy intact. No Moto country/UTAG knobs.
ccflags-y += -DCFG_BUILT_IN_DRIVER=1 -DCONFIG_WLAN_DRV_BUILD_IN=1 \
	-DCFG_ANDORID_CONNINFRA_COREDUMP_SUPPORT=0 -DCFG_SUPPORT_POWER_THROTTLING=0 \
	-DCFG_SUPPORT_AEE=0 -DCFG_MTK_MDDP_SUPPORT=0 -DCFG_SUPPORT_PKT_OFLD=0 \
	-DCFG_SUPPORT_APF=0 -DCFG_SUPPORT_DUAL_STA=0 -DCFG_SUPPORT_NAN=0 \
	-DCFG_MET_PACKET_TRACE_SUPPORT=0 -DCFG_MET_TAG_SUPPORT=0 \
	-DCFG_SUPPORT_PERF_IND=0 -DCFG_SUPPORT_SET_IPV6_NETWORK=0 \
	-DCFG_SUPPORT_TSF_USING_BOOTTIME=1 -DCFG_ENABLE_HOST_BUS_TIMEOUT=0 \
	-DCFG_SUPPORT_PASSPOINT=1 -DCFG_HS20_DEBUG=0 -DCFG_SUPPORT_AGPS_ASSIST=0 \
	-DCFG_TC1_FEATURE=0 -DCFG_TC3_FEATURE=0 -DCFG_TC10_FEATURE=0

bl8000-gen4m-y += chips/common/cmm_asic_connac.o
bl8000-gen4m-y += chips/common/cmm_asic_connac2x.o
bl8000-gen4m-y += chips/common/fw_dl.o
bl8000-gen4m-y += chips/common/pre_cal.o
bl8000-gen4m-y += chips/soc5_0/hal_dmashdl_soc5_0.o
bl8000-gen4m-y += chips/soc5_0/soc5_0.o
bl8000-gen4m-y += common/wlan_lib.o
bl8000-gen4m-y += common/wlan_oid.o
bl8000-gen4m-y += mgmt/ais_fsm.o
bl8000-gen4m-y += mgmt/bl8000_n9.o
bl8000-gen4m-y += mgmt/ap_selection.o
bl8000-gen4m-y += mgmt/assoc.o
bl8000-gen4m-y += mgmt/auth.o
bl8000-gen4m-y += mgmt/bss.o
bl8000-gen4m-y += mgmt/cnm.o
bl8000-gen4m-y += mgmt/cnm_mem.o
bl8000-gen4m-y += mgmt/cnm_timer.o
bl8000-gen4m-y += mgmt/he_rlm.o
bl8000-gen4m-y += mgmt/hem_mbox.o
bl8000-gen4m-y += mgmt/hs20.o
bl8000-gen4m-y += mgmt/ie_sort.o
bl8000-gen4m-y += mgmt/mib.o
bl8000-gen4m-y += mgmt/privacy.o
bl8000-gen4m-y += mgmt/qosmap.o
bl8000-gen4m-y += mgmt/rate.o
bl8000-gen4m-y += mgmt/reg_rule.o
bl8000-gen4m-y += mgmt/rlm.o
bl8000-gen4m-y += mgmt/rlm_domain.o
bl8000-gen4m-y += mgmt/rlm_obss.o
bl8000-gen4m-y += mgmt/roaming_fsm.o
bl8000-gen4m-y += mgmt/rrm.o
bl8000-gen4m-y += mgmt/rsn.o
bl8000-gen4m-y += mgmt/saa_fsm.o
bl8000-gen4m-y += mgmt/scan.o
bl8000-gen4m-y += mgmt/scan_fsm.o
bl8000-gen4m-y += mgmt/tkip_mic.o
bl8000-gen4m-y += mgmt/twt.o
bl8000-gen4m-y += mgmt/twt_planner.o
bl8000-gen4m-y += mgmt/twt_req_fsm.o
bl8000-gen4m-y += mgmt/wmm.o
bl8000-gen4m-y += mgmt/wnm.o
bl8000-gen4m-y += nic/cmd_buf.o
bl8000-gen4m-y += nic/nic.o
bl8000-gen4m-y += nic/nic_cmd_event.o
bl8000-gen4m-y += nic/nic_pwr_mgt.o
bl8000-gen4m-y += nic/nic_rate.o
bl8000-gen4m-y += nic/nic_rx.o
bl8000-gen4m-y += nic/nic_rxd_v1.o
bl8000-gen4m-y += nic/nic_rxd_v2.o
bl8000-gen4m-y += nic/nic_tx.o
bl8000-gen4m-y += nic/nic_txd_v1.o
bl8000-gen4m-y += nic/nic_txd_v2.o
bl8000-gen4m-y += nic/que_mgt.o
bl8000-gen4m-y += os/linux/bl8000_fw.o
bl8000-gen4m-y += os/linux/gl_cfg80211.o
bl8000-gen4m-y += os/linux/gl_init.o
bl8000-gen4m-y += os/linux/gl_kal.o
bl8000-gen4m-y += os/linux/gl_rst.o
bl8000-gen4m-y += os/linux/hif/axi/axi.o
bl8000-gen4m-y += os/linux/hif/common/hal_pdma.o
bl8000-gen4m-y += os/linux/hif/common/kal_pdma.o
bl8000-gen4m-y += os/linux/hif/common/sw_wfdma.o

# One active role, shared Gen4m firmware and WMT lifetime.
bl8000-gen4m-y += mgmt/aaa_fsm.o
bl8000-gen4m-y += mgmt/p2p_assoc.o
bl8000-gen4m-y += mgmt/p2p_dev_fsm.o
bl8000-gen4m-y += mgmt/p2p_dev_state.o
bl8000-gen4m-y += mgmt/p2p_fsm.o
bl8000-gen4m-y += mgmt/p2p_func.o
bl8000-gen4m-y += mgmt/p2p_ie.o
bl8000-gen4m-y += mgmt/p2p_rlm.o
bl8000-gen4m-y += mgmt/p2p_rlm_obss.o
bl8000-gen4m-y += mgmt/p2p_role_fsm.o
bl8000-gen4m-y += mgmt/p2p_role_state.o
bl8000-gen4m-y += mgmt/p2p_scan.o
bl8000-gen4m-y += os/linux/gl_p2p.o
bl8000-gen4m-y += os/linux/gl_p2p_cfg80211.o
bl8000-gen4m-y += os/linux/gl_p2p_kal.o
