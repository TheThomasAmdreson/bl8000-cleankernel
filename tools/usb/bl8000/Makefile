# SPDX-License-Identifier: GPL-2.0
# Independent of the kernel build. No target writes images or devices.
# Set a static AArch64 Linux compiler and its sysroot explicitly.
TARGET_CC ?= clang
TARGET_TRIPLE ?= aarch64-linux-musl
OUT ?= out
INIT := $(OUT)/bl8000-init
FLAGS := -std=gnu89 -Os -Wall -Wextra -fno-ident -static
TARGET := --target=$(TARGET_TRIPLE) --sysroot=$(MUSL_SYSROOT) -fuse-ld=lld

.PHONY: all
all: $(INIT)

$(INIT): init.c Makefile
	@test -n "$(MUSL_SYSROOT)" || { echo "Set MUSL_SYSROOT for AArch64" >&2; exit 1; }
	mkdir -p "$(OUT)"
	$(TARGET_CC) $(TARGET) $(CPPFLAGS) $(FLAGS) $(CFLAGS) $< $(LDFLAGS) -o "$@"
