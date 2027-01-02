# SPDX-License-Identifier: GPL-2.0
# The Mali UAPI needs the matching generated autoconf.h for IS_ENABLED.
TARGET_CC ?= aarch64-linux-gnu-gcc
HOSTCC ?= cc
OUT ?= out
WARN := -Wall -Wextra -Wformat=2 -Werror
KERNEL_INCLUDE ?= $(abspath $(OUT)/../linux/include)
KERNEL_KCONFIG := $(abspath ../../../../include/linux/kconfig.h)
KERNEL_CONFIG_FLAGS := -I"$(KERNEL_INCLUDE)" -include "$(KERNEL_KCONFIG)"
SOURCES := phone.c keys.c supervise.c display.c kms.c devices.c monitor.c peripherals.c trial.c sleep.c wireless.c
SOURCES += mobile/modem.c mobile/bl_fs.c mobile/bl_mux.c mobile/bl_radio.c \
	   mobile/session.c mobile/radio.c mobile/client.c
MOBILE_HEADERS := mobile/bl_fs.h mobile/bl_mux.h mobile/bl_radio.h mobile/session.h
MOBILE_HEADERS += ../../../../include/uapi/linux/bl8000-nvdata.h
SOURCES += mobile/bl_pdn.c mobile/bl_link.c mobile/resolver.c mobile/data.c
MOBILE_HEADERS += mobile/bl_pdn.h mobile/bl_link.h mobile/resolver.h mobile/data.h
SOURCES += mobile/bl_sms.c mobile/messages.c mobile/ussd.c
MOBILE_HEADERS += mobile/bl_sms.h mobile/messages.h
SOURCES += mobile/handset.c mobile/bl_voice.c
MOBILE_HEADERS += mobile/handset.h mobile/bl_voice.h ../../../../include/uapi/linux/bl8000-speech.h
SOURCES += audio/audio.c audio/card.c audio/pcm.c audio/clip.c
AUDIO_HEADERS := audio/audio.h
SOURCES += gpu.c gpu-info.c gpu-frame.c
JM_UAPI := ../../../../drivers/gpu/mediatek/bl8000/jm/include/uapi/gpu/arm/midgard
GPU_HEADERS := gpu-chart.h gpu-jm.h gpu-prime.h gpu-prime.inc $(JM_UAPI)/mali_kbase_ioctl.h $(JM_UAPI)/jm/mali_kbase_jm_ioctl.h
GPU_HEADERS += $(JM_UAPI)/mali_base_kernel.h $(JM_UAPI)/mali_base_mem_priv.h $(JM_UAPI)/jm/mali_base_jm_kernel.h
GPU_HEADERS += $(JM_UAPI)/gpu/mali_kbase_gpu_id.h $(JM_UAPI)/gpu/mali_kbase_gpu_coherency.h
GPU_HEADERS += $(KERNEL_KCONFIG) $(KERNEL_INCLUDE)/generated/autoconf.h
SOURCES += wlan/station.c wlan/lease.c wlan/ipv4.c wlan/progress.c
SOURCES += wlan/lan/lan.c wlan/lan/dhcp.c wlan/lan/mobile.c wlan/lan/nft.c wlan/lan/filter.c
WLAN_HEADERS := wlan/wlan.h wlan/lan/lan.h wlan/lan/internal.h wlan/lan/nft.h
WLAN_HEADERS += wlan/roles/role.h wlan/roles/guard.h wlan/roles/roles.inc
DRM_HEADERS := kms-native.inc $(addprefix ../../../../include/uapi/drm/,drm.h drm_mode.h drm_fourcc.h)

.PHONY: all check
all: $(OUT)/phone

$(OUT)/phone: $(SOURCES) $(DRM_HEADERS) $(MOBILE_HEADERS) $(AUDIO_HEADERS) $(WLAN_HEADERS) \
              $(GPU_HEADERS) char-node.h phone.h version.h press.h pixels.h idle_policy.h trial.h Makefile
	mkdir -p "$(OUT)"
	$(TARGET_CC) -std=gnu11 -Os $(WARN) $(KERNEL_CONFIG_FLAGS) $(CFLAGS) -static -s $(SOURCES) $(LDFLAGS) -o "$@"

check: $(OUT)/press-test
	"$(OUT)/press-test"
	$(HOSTCC) -std=gnu11 -O2 $(WARN) -x c tests/md_fs.c.in -o "$(OUT)/md-fs-check"
	"$(OUT)/md-fs-check"
	$(HOSTCC) -std=gnu11 -O2 $(WARN) -x c tests/md_sbp.c.in -o "$(OUT)/md-sbp-check"
	"$(OUT)/md-sbp-check"
	$(HOSTCC) -std=gnu11 -O2 $(WARN) -Imobile tests/eea-radio.c mobile/bl_radio.c mobile/bl_sms.c -o "$(OUT)/eea-radio-check"
	"$(OUT)/eea-radio-check"
	$(HOSTCC) -std=gnu11 -O2 $(WARN) -Imobile tests/eea-data.c mobile/bl_pdn.c mobile/bl_radio.c -o "$(OUT)/eea-data-check"
	"$(OUT)/eea-data-check"
	sh -n init
	sh -n phone-collect
	sh -n phone-check
	sh -n phone-refresh-check
	python3 -B tests/test_collect.py
	sh -n usb.sh
	sh -n ssh.sh
	bash -n arch-link.sh
	bash -n build-release.sh
	python3 -B check_image.py --help >/dev/null
	python3 -B tests/test_host.py
	python3 -B tests/test_arch_phone.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_acm_host.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_gpu_chart.py
	HOSTCC="$(HOSTCC)" KERNEL_INCLUDE="$(KERNEL_INCLUDE)" python3 -B tests/test_gpu_prime.py
	HOSTCC="$(HOSTCC)" python3 -B ../../../../scripts/bl8000/check_native_layout.py
	HOSTCC="$(HOSTCC)" python3 -B ../../../../scripts/bl8000/check_native_route.py
	HOSTCC="$(HOSTCC)" python3 -B ../../../../scripts/bl8000/check_display_irq.py
	HOSTCC="$(HOSTCC)" python3 -B ../../../../scripts/bl8000/check_display_gce.py
	HOSTCC="$(HOSTCC)" python3 -B ../../../../scripts/bl8000/check_native_gem.py
	HOSTCC="$(HOSTCC)" python3 -B ../../../../scripts/bl8000/check_native_prime.py
	HOSTCC="$(HOSTCC)" python3 -I -B ../../../../scripts/bl8000/check_gbm.py
	HOSTCC="$(HOSTCC)" python3 -I -B ../graphics/tests/test_jm.py
	HOSTCC="$(HOSTCC)" python3 -I -B ../../../../scripts/bl8000/check_panel_sleep.py
	HOSTCC="$(HOSTCC)" python3 -B ../../../../scripts/bl8000/check_native_kms.py
	python3 -B tests/test_report.py
	python3 -B tests/test_idle_report.py
	python3 -B tests/test_bench_report.py
	python3 -B tests/test_check_report.py
	python3 -B tests/test_direct_report.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_wifi_progress.py
	$(HOSTCC) -std=gnu11 -O2 $(WARN) -x c wlan/lan/check.c.in -o "$(OUT)/lan-check"
	"$(OUT)/lan-check"
	$(HOSTCC) -std=gnu11 -O2 $(WARN) -x c wlan/roles/check.c.in wlan/progress.c -o "$(OUT)/role-check"
	"$(OUT)/role-check"
	HOSTCC="$(HOSTCC)" python3 -B tests/test_keypad.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_init.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_usb_diag.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_otg.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_gauge.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_gm30.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_tcpc.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_charge_session.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_charge_port.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_trial.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_trial_hid.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_board_resources.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_monitor.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_idle_registers.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_devices.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_touch_report.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_touch_spi.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_ili.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_legacy_touch.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_legacy_spi.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_iram.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_peripherals.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_display.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_preview.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_panel.py
	sh -n panel-sleep-test.sh
	python3 -I -B tests/test_panel_sleep_bench.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_rate.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_refresh_cmd.py
	HOSTCC="$(HOSTCC)" python3 -I -B tests/test_refresh_check.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_scanout.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_kms.py
	$(HOSTCC) -std=gnu11 -O2 $(WARN) -UNDEBUG -I. -x c tests/native_io.c.in -o "$(OUT)/native-kms-check"
	"$(OUT)/native-kms-check" >"$(OUT)/native-kms-check.log"
	tail -n 1 "$(OUT)/native-kms-check.log"
	HOSTCC="$(HOSTCC)" python3 -B tests/test_scp.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_nanohub.py
	HOSTCC="$(HOSTCC)" python3 -B ../../../../scripts/bl8000/check_battery.py
	HOSTCC="$(HOSTCC)" python3 -B ../../../../scripts/bl8000/check_charger.py
	HOSTCC="$(HOSTCC)" python3 -B ../../../../scripts/bl8000/check_divider.py
	HOSTCC="$(HOSTCC)" python3 -B ../../../../scripts/bl8000/check_rails.py
	HOSTCC="$(HOSTCC)" python3 -B ../../../../scripts/bl8000/check_usb_meter.py
	python3 -B test_pack.py -v

$(OUT)/press-test: test_press.c press.h Makefile
	mkdir -p "$(OUT)"
	$(HOSTCC) -std=c11 -O2 $(WARN) test_press.c -o "$@"
