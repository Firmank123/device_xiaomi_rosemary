// SPDX-License-Identifier: Apache-2.0
/*
 * ABI compatibility thunk for prebuilt libudf.so against Android 17
 * libunwindstack.so where unwindstack::Elf::GetRelPc became const.
 */

.text
.balign 4

.globl _ZN11unwindstack3Elf8GetRelPcEmPNS_7MapInfoE
.type _ZN11unwindstack3Elf8GetRelPcEmPNS_7MapInfoE, %function
_ZN11unwindstack3Elf8GetRelPcEmPNS_7MapInfoE:
	b _ZNK11unwindstack3Elf8GetRelPcEmPNS_7MapInfoE
.size _ZN11unwindstack3Elf8GetRelPcEmPNS_7MapInfoE, . - _ZN11unwindstack3Elf8GetRelPcEmPNS_7MapInfoE
