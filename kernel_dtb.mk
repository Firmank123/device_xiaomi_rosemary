#
# Copyright (C) 2026 The Shinkai Project
#
# SPDX-License-Identifier: Apache-2.0
#

MTK_DTSTREE := kernel_device_modules-6.6/arch/$(KERNEL_ARCH)/boot/dts

$(DTB_OUT):
	mkdir -p $(DTB_OUT)

$(INSTALLED_DTBIMAGE_TARGET): $(DTC) $(DTB_OUT) $(ALL_KERNEL_DEFCONFIG_SRCS)
	@echo "Building MT6785 dtb.img"
	$(call make-kernel-config,$(DTB_OUT),$(ALL_KERNEL_DEFCONFIG_SRCS))
	$(call make-dtb-target,dtstree=$(MTK_DTSTREE) mediatek/mt6785.dtb)
	cp $(DTB_OUT)/$(MTK_DTSTREE)/mediatek/mt6785.dtb $@
	$(hide) touch -c $(DTB_OUT)
