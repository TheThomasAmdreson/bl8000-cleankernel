# SPDX-License-Identifier: GPL-2.0-only
cn-dir := $(srctree)/drivers/misc/mediatek/connectivity
ccflags-y += -I$(cn-dir)/wmt/include -I$(cn-dir)/conninfra/include
ccflags-$(CONFIG_MTK_BL8000_WLAN) += -I$(srctree)/drivers/net/wireless/mediatek/gen4m/include
obj-$(CONFIG_MTK_BL8000_WMT) += wifi_pwr_on.o
