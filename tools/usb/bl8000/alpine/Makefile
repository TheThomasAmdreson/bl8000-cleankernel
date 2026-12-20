# SPDX-License-Identifier: GPL-2.0
# External Alpine tools; independent of the kernel build.
TARGET_CC ?= aarch64-linux-gnu-gcc
HOSTCC ?= cc
OUT ?= out
WARN := -Wall -Wextra -Wformat=2 -Werror
SOURCES := phone.c keys.c supervise.c display.c kms.c devices.c monitor.c peripherals.c
DRM_HEADERS := $(addprefix ../../../../include/uapi/drm/,drm.h drm_mode.h drm_fourcc.h)

.PHONY: all check
all: $(OUT)/phone

$(OUT)/phone: $(SOURCES) $(DRM_HEADERS) phone.h press.h pixels.h idle_policy.h Makefile
	mkdir -p "$(OUT)"
	$(TARGET_CC) -std=gnu11 -Os $(WARN) $(CFLAGS) -static -s $(SOURCES) $(LDFLAGS) -o "$@"

check: $(OUT)/press-test
	"$(OUT)/press-test"
	sh -n init
	sh -n phone-collect
	python3 -B tests/test_collect.py
	sh -n usb.sh
	sh -n ssh.sh
	bash -n arch-link.sh
	bash -n build-release.sh
	python3 -B check_image.py --help >/dev/null
	python3 -B tests/test_host.py
	python3 -B tests/test_report.py
	python3 -B tests/test_idle_report.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_keypad.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_init.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_usb_diag.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_monitor.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_idle_registers.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_devices.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_touch_report.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_touch_spi.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_ili.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_iram.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_peripherals.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_display.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_preview.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_panel.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_scanout.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_kms.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_scp.py
	HOSTCC="$(HOSTCC)" python3 -B tests/test_nanohub.py
	HOSTCC="$(HOSTCC)" python3 -B ../../../../scripts/bl8000/check_battery.py
	HOSTCC="$(HOSTCC)" python3 -B ../../../../scripts/bl8000/check_charger.py
	HOSTCC="$(HOSTCC)" python3 -B ../../../../scripts/bl8000/check_divider.py
	python3 -B test_pack.py -v

$(OUT)/press-test: test_press.c press.h Makefile
	mkdir -p "$(OUT)"
	$(HOSTCC) -std=c11 -O2 $(WARN) test_press.c -o "$@"
