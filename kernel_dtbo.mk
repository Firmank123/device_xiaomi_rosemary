#
# Copyright (C) 2026 The Shinkai Project
#
# SPDX-License-Identifier: Apache-2.0
#

MTK_DTSTREE := kernel_device_modules-6.6/arch/$(KERNEL_ARCH)/boot/dts
MKDTBOIMG := $(HOST_OUT_EXECUTABLES)/mkdtboimg$(HOST_EXECUTABLE_SUFFIX)

$(DTBO_OUT):
	mkdir -p $(DTBO_OUT)

$(BOARD_PREBUILT_DTBOIMAGE): $(DTC) $(MKDTBOIMG) $(DTBO_OUT) $(ALL_KERNEL_DEFCONFIG_SRCS)
	@echo "Building rosemary dtbo.img"
	$(call make-kernel-config,$(DTBO_OUT),$(ALL_KERNEL_DEFCONFIG_SRCS))
	$(call make-dtbo-target,dtstree=$(MTK_DTSTREE) mediatek/rosemary.dtbo)
	mkdir -p $(dir $@)
	$(MKDTBOIMG) create $@ --page_size=$(BOARD_KERNEL_PAGESIZE) --id=0 $(DTBO_OUT)/$(MTK_DTSTREE)/mediatek/rosemary.dtbo
	$(hide) touch -c $(DTBO_OUT)
