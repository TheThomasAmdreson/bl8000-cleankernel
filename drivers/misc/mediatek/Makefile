# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_MTK_BL8000_CONNFEM) += connectivity/connfem/
obj-$(CONFIG_MTK_BL8000_CONNINFRA) += connectivity/conninfra/
obj-$(CONFIG_MTK_BL8000_WMT) += connectivity/wmt/

# Keep private MediaTek header paths local to the matching objects.
md1-dir := $(srctree)/drivers/misc/mediatek
ccflags-y += -DCCCI_PLATFORM_MT6877
ccflags-y += $(addprefix -I$(md1-dir)/,include ccci_util eccci eccci/inc \
	eccci/mt6853 eccci/fsm eccci/port eccci/hif ccmni)

obj-$(CONFIG_BL8000_MD1) += ccci_util/bl8000-lk.o ccci_util/ccci_util_md_rat.o \
	eccci/ccci_auxadc.o eccci/ccci_rtc.o eccci/ccci_bm.o \
	eccci/ccci_modem.o eccci/ccci_runtime.o eccci/modem_sys1.o \
	eccci/fsm/ccci_fsm.o eccci/port/port_proxy.o \
	eccci/port/port_rpc.o eccci/port/port_sysmsg.o \
	eccci/mt6853/md_sys1_platform.o eccci/mt6853/ccci_platform.o \
	eccci/mt6853/md_dbm.o eccci/hif/ccci_hif.o \
	eccci/hif/ccci_hif_ccif.o eccci/hif/ccci_ringbuf.o \
	eccci/hif/ccci_debug_info.o
obj-$(CONFIG_BL8000_MD_SCP) += eccci/fsm/ccci_fsm_scp.o
obj-$(CONFIG_BL8000_MD_VOICE) += eccci/port/bl8000-speech.o
obj-$(CONFIG_MTK_NET_CCMNI) += ccmni/ccmni.o eccci/hif/ccci_hif_dpmaif.o \
	eccci/hif/dpmaif_drv.o eccci/hif/net_speed_monitor.o
