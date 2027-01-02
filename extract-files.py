#!/usr/bin/env -S PYTHONPATH=../../../tools/extract-utils python3
#
# SPDX-FileCopyrightText: 2024 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

from extract_utils.fixups_blob import (
    BlobFixupCtx,
    File,
    blob_fixup,
    blob_fixups_user_type,
)
from extract_utils.fixups_lib import (
    lib_fixup_remove,
    lib_fixups,
    lib_fixups_user_type,
)
from extract_utils.main import (
    ExtractUtils,
    ExtractUtilsModule,
)

from extract_utils.tools import (
    llvm_objdump_path,
)

from extract_utils.utils import (
    run_cmd,
)

namespace_imports = [
    'device/xiaomi/rosemary',
    'hardware/mediatek',
    'hardware/mediatek/libmtkperf_client',
    'hardware/xiaomi',
    'vendor/xiaomi/rosemary'
]

def blob_fixup_graphic_buffer_size(
    ctx: BlobFixupCtx,
    file: File,
    file_path: str,
    *args,
    **kwargs,
):
    for line in run_cmd(
        [
            llvm_objdump_path,
            '--disassemble-all',
            file_path,
        ]
    ).splitlines():
        line = line.split(maxsplit=5)
        if len(line) != 6:
            continue
        # The size of GraphicBuffer changed from 0x100 to 0xd30
        offset, _, instruction, register, value, _ = line
        if instruction == 'mov' and register[:-1] == 'w0' and value == '#0x100':
            with open(file_path, 'rb+') as f:
                f.seek(int(offset[:-1], 16))
                f.write(b'\x00\xa6\x81\x52')  # AArch64 mov w0, #0xd30

def blob_fixup_dpframework_pq_stubs(
    ctx: BlobFixupCtx,
    file: File,
    file_path: str,
    *args,
    **kwargs,
):
    with open(file_path, 'rb') as f:
        data = bytearray(f.read())

    # PQConfig::updatePQServiceStatus(): skip dead HIDL pq@2.0::tryGetService()
    # lookup (only AIDL IPictureQuality_AIDL is registered on Linux 6.6) and
    # report m_PQServiceStatus = 3 (matching constructor when m_PQSupport == 0).
    upd_orig = bytes.fromhex(
        'ffc302d1fd7b08a9fd030291f54b00f9'
        'f44f0aa955d03bd5f30300aaa81640f9'
    )
    upd_patch = bytes.fromhex('68008052080400b960008052c0035fd6')
    if data.count(upd_orig) == 1:
        pos = data.index(upd_orig)
        data[pos : pos + len(upd_patch)] = upd_patch
    elif upd_patch not in data:
        raise ValueError(f'{file_path}: PQConfig::updatePQServiceStatus pattern not found')

    # PQTuningBuffer::isValid(): return 0 silently when PQ service is unavailable
    # instead of spamming E/PQ: [PQ][PQTuningBuffer] PQ Service is not ready.
    val_orig = bytes.fromhex('680200359dc802940001003461fbff90a2fbffd021741891')
    val_patch = bytes.fromhex('680200359dc802942002003507000014a2fbffd021741891')
    if data.count(val_orig) == 1:
        pos = data.index(val_orig)
        data[pos : pos + len(val_patch)] = val_patch
    elif data.count(val_patch) != 1:
        raise ValueError(f'{file_path}: PQTuningBuffer::isValid pattern not found')

    with open(file_path, 'wb') as f:
        f.write(data)


def blob_fixup_gpu_aux_refbase(
    ctx: BlobFixupCtx,
    file: File,
    file_path: str,
    *args,
    **kwargs,
):
    import struct

    with open(file_path, 'rb') as f:
        data = bytearray(f.read())

    # GuiExtAuxDestroyBufferQueue() destroys an embedded GPUAUXBufferQueue
    # (RefBase) in-place without sp<>, triggering W/RefBase explicit-destruction
    # 16-frame CallStack unwind every ~40ms during GPU RenderEngine fallback.
    # Redirect `bl RefBase::RefBase()` to a trampoline in the trailing zero-pad
    # of PT_LOAD[4] that sets mRefs->mFlags |= OBJECT_LIFETIME_WEAK (1).
    call_orig = bytes.fromhex('f30300aae80700f95a240094480000d0')
    call_patch = bytes.fromhex('f30300aae80700f93e250014480000d0')
    trampoline_off = 0x1b9f0
    trampoline = bytes.fromhex('1cffff97680640f9091140b929010032091100b9bedaff17')

    if data.count(call_orig) == 1:
        pos = data.index(call_orig)
        if data[trampoline_off : trampoline_off + len(trampoline)] != bytes(len(trampoline)):
            raise ValueError(f'{file_path}: trampoline slot at 0x{trampoline_off:x} is not empty')
        p_off, _, _, p_filesz, p_memsz = struct.unpack_from('<QQQQQ', data, 0x128)
        if p_off != 0xb000 or p_filesz != 0x109f0 or p_memsz != 0x109f0:
            raise ValueError(
                f'{file_path}: unexpected PT_LOAD[4] off=0x{p_off:x} '
                f'filesz=0x{p_filesz:x} memsz=0x{p_memsz:x}'
            )
        data[pos : pos + len(call_patch)] = call_patch
        data[trampoline_off : trampoline_off + len(trampoline)] = trampoline
        struct.pack_into('<Q', data, 0x140, 0x10a10)
        struct.pack_into('<Q', data, 0x148, 0x10a10)
    elif data.count(call_patch) != 1:
        raise ValueError(f'{file_path}: GPUAUXBufferQueue RefBase call pattern not found')

    with open(file_path, 'wb') as f:
        f.write(data)


def lib_fixup_vendor_suffix(lib: str, partition: str, *args, **kwargs):
    return f'{lib}_{partition}' if partition == 'vendor' else None


lib_fixups: lib_fixups_user_type = {
    **lib_fixups,
    ('vendor.mediatek.hardware.videotelephony@1.0',): lib_fixup_vendor_suffix,
}

blob_fixups: blob_fixups_user_type = {
    'system_ext/lib64/libimsma.so': blob_fixup()
        .replace_needed('libsink.so', 'libsink-mtk.so'),
    'system_ext/lib64/libsink-mtk.so': blob_fixup()
        .add_needed('libaudioclient_shim.so')
        .add_needed('libstagefright_surface_utils.so'),
    'vendor/lib64/libudf.so': blob_fixup()
        .add_needed('libudf_shim.so'),
    'system_ext/priv-app/ImsService/ImsService.apk': blob_fixup()
        .apktool_patch('blob-patches'),
    ('vendor/bin/hw/android.hardware.gnss-service.mediatek', 'vendor/lib64/hw/android.hardware.gnss-impl-mediatek.so'): blob_fixup()
        .replace_needed('android.hardware.gnss-V1-ndk_platform.so', 'android.hardware.gnss-V1-ndk.so'),
    'vendor/bin/hw/android.hardware.media.c2@1.2-mediatek-64b': blob_fixup()
        .replace_needed('libavservices_minijail_vendor.so', 'libavservices_minijail.so')
        .replace_needed('libcodec2_hidl@1.0.so', 'libcodec2_hidl@1.0-v31.so')
        .replace_needed('libcodec2_hidl@1.1.so', 'libcodec2_hidl@1.1-v31.so')
        .replace_needed('libcodec2_hidl@1.2.so', 'libcodec2_hidl@1.2-v31.so')
        .replace_needed('libcodec2_vndk.so', 'libcodec2_vndk-v31.so'),
    'vendor/bin/mnld' : blob_fixup()
        .replace_needed('libsensorndkbridge.so', 'android.hardware.sensors@1.0-convert-shared.so')
        .replace_needed('libmnl.so', 'libmnl_mtk.so'),
    'vendor/lib64/libcodec2_hidl@1.0-v31.so': blob_fixup()
        .replace_needed('libstagefright_bufferqueue_helper.so', 'libstagefright_bufferqueue_helper-v33.so')
        .replace_needed('libcodec2_hidl_plugin.so', 'libcodec2_hidl_plugin-v31.so')
        .replace_needed('libcodec2_vndk.so', 'libcodec2_vndk-v31.so')
        .replace_needed('libui.so', 'libui-v32.so')
        .add_needed('libbase_shim.so'),
    'vendor/lib64/libcodec2_hidl@1.1-v31.so': blob_fixup()
        .replace_needed('libstagefright_bufferqueue_helper.so', 'libstagefright_bufferqueue_helper-v33.so')
        .replace_needed('libcodec2_hidl@1.0.so', 'libcodec2_hidl@1.0-v31.so')
        .replace_needed('libcodec2_hidl_plugin.so', 'libcodec2_hidl_plugin-v31.so')
        .replace_needed('libcodec2_vndk.so', 'libcodec2_vndk-v31.so')
        .replace_needed('libui.so', 'libui-v32.so')
        .add_needed('libbase_shim.so'),
    'vendor/lib64/libcodec2_hidl@1.2-v31.so': blob_fixup()
        .replace_needed('libstagefright_bufferqueue_helper.so', 'libstagefright_bufferqueue_helper-v33.so')
        .replace_needed('libcodec2_hidl@1.0.so', 'libcodec2_hidl@1.0-v31.so')
        .replace_needed('libcodec2_hidl@1.1.so', 'libcodec2_hidl@1.1-v31.so')
        .replace_needed('libcodec2_hidl_plugin.so', 'libcodec2_hidl_plugin-v31.so')
        .replace_needed('libcodec2_vndk.so', 'libcodec2_vndk-v31.so')
        .replace_needed('libui.so', 'libui-v32.so')
        .add_needed('libbase_shim.so'),
    'vendor/lib64/libcodec2_hidl_plugin-v31.so': blob_fixup()
        .replace_needed('libcodec2_vndk.so', 'libcodec2_vndk-v31.so'),
    'vendor/lib64/libcodec2_soft_common-v31.so': blob_fixup()
        .replace_needed('libcodec2_vndk.so', 'libcodec2_vndk-v31.so')
        .replace_needed('libstagefright_foundation.so', 'libstagefright_foundation-v33.so')
        .replace_needed('libsfplugin_ccodec_utils.so', 'libsfplugin_ccodec_utils-v31.so'),
    'vendor/lib64/libcodec2_vndk-v31.so': blob_fixup()
        .replace_needed('libui.so', 'libui-v32.so')
        .replace_needed('libstagefright_foundation.so', 'libstagefright_foundation-v33.so')
        .replace_needed('libion.so', 'libion_mtk.so'),
    'vendor/lib64/libsfplugin_ccodec_utils-v31.so': blob_fixup()
        .replace_needed('libcodec2_vndk.so', 'libcodec2_vndk-v31.so'),
    'vendor/bin/hw/mtkfusionrild' : blob_fixup()
        .add_needed('libutils-v32.so'),
    'vendor/lib64/libmtkcam_featurepolicy.so': blob_fixup()
        .binary_regex_replace(b'\x34\xE8\x87\x40\xB9', b'\x34\x28\x02\x80\x52'),
    'vendor/lib/hw/audio.primary.mt6785.so' : blob_fixup()
        .add_needed('libstagefright_foundation-v33.so')
        .replace_needed('libalsautils.so', 'libalsautils-v31.so'),
    ('vendor/lib64/libmtkcam_stdutils.so', 'vendor/lib64/hw/android.hardware.camera.provider@2.6-impl-mediatek.so'): blob_fixup()
        .replace_needed('libutils.so', 'libutils-v32.so'),
    ('vendor/lib64/libcam.utils.sensorprovider.so', 'vendor/lib64/librgbwlightsensor.so'): blob_fixup()
        .replace_needed('libsensorndkbridge.so', 'android.hardware.sensors@1.0-convert-shared.so'),
    'vendor/etc/init/networksetting.rc': blob_fixup()
        .regex_replace(
            r'    # Change AOSP default tcp congestion control from cubic to bic\.\n'
            r'    write /proc/sys/net/ipv4/tcp_congestion_control bic\n\n',
            '',
        )
        .regex_replace(
            r'    # turn off hybrid slow start algorithm\n'
            r'    write /sys/module/tcp_cubic/parameters/hystart 0\n'
            r'\n    # Change the slow start threshold from 0 to 1400\n'
            r'    write /sys/module/tcp_cubic/parameters/initial_ssthresh 1400\n\n',
            '',
        )
        .regex_replace(
            r'    # When ftp is active mode, if nf_conntrack_helper is default value--0,\n'
            r'    # ftp download/upload session will fail with usb tethering, because ftp\n'
            r'    # response msg doesnot change ip to 192\.168\.42\.xx manually\n'
            r'    write /proc/sys/net/netfilter/nf_conntrack_helper 1\n\n',
            '',
        ),
    'vendor/lib64/libgf_hal.so': blob_fixup()
        .binary_regex_replace(b'\xFF\xC3\x01\xD1\xFD\x7B\x06\xA9', b'\x00\x00\x80\xD2\xC0\x03\x5F\xD6'),
    'vendor/lib64/hw/fingerprint.fpc.default.so': blob_fixup()
        .binary_regex_replace(b'\xFF\x43\x01\xD1\xFD\x7B\x02\xA9', b'\xC0\x03\x5F\xD6\xFD\x7B\x02\xA9'),
    ('vendor/lib64/libteei_daemon_vfs.so', 'vendor/lib64/lib3a.flash.so'): blob_fixup()
         .add_needed('liblog.so'),
     'vendor/lib64/libmnl_mtk.so' : blob_fixup()
         .add_needed('libcutils.so'),
    ('vendor/lib/libnvram.so', 'vendor/lib64/libnvram.so', 'vendor/lib64/libsysenv.so'): blob_fixup()
         .add_needed('libbase_shim.so'),
    'vendor/bin/hw/android.hardware.neuralnetworks@1.3-service-mtk-neuron': blob_fixup()
         .add_needed('libbase_shim.so')
         .remove_needed('libion.so'),
    'vendor/lib64/libgoodixhwfingerprint.so': blob_fixup()
        .replace_needed('libvendor.goodix.hardware.biometrics.fingerprint@2.1.so', 'vendor.goodix.hardware.biometrics.fingerprint@2.1.so'),
    ('vendor/lib64/libMiVideoFilter.so'): blob_fixup()
        .clear_symbol_version('AHardwareBuffer_allocate')
        .clear_symbol_version('AHardwareBuffer_describe')
        .clear_symbol_version('AHardwareBuffer_lock')
        .clear_symbol_version('AHardwareBuffer_lockPlanes')
        .clear_symbol_version('AHardwareBuffer_release')
        .clear_symbol_version('AHardwareBuffer_unlock'),
    (
        'vendor/lib/hw/audio.primary.mt6785.so',
        'vendor/lib/librt_extamp_intf.so',
        'vendor/lib64/hw/vendor.mediatek.hardware.pq@2.15-impl.so',
    ): blob_fixup()
        .replace_needed('libtinyxml2.so', 'libtinyxml2-v34.so'),
    'vendor/lib64/libcam.hal3a.v3.so': blob_fixup()
        .call(blob_fixup_graphic_buffer_size)
        .remove_needed('libion.so'),
    'vendor/lib64/libmtkcam_3rdparty.customer.so': blob_fixup()
        .call(blob_fixup_graphic_buffer_size),
    'vendor/lib64/hw/mapper.mediatek.so': blob_fixup()
        # NOP __android_log_print in GrallocMapperV5::getMetadata() to silence
        # unsupported metadata query (Mapper error: 7) log spam.
        .binary_regex_replace(
            b'\xe3\x03\x15\x2a\x1f\x59\x00\x94\xbf\x1a\x00\x71\xc2\x01\x00\x54',
            b'\xe3\x03\x15\x2a\x1f\x20\x03\xd5\xbf\x1a\x00\x71\xc2\x01\x00\x54',
        ),
    'vendor/lib64/hw/vulkan.mt6785.so': blob_fixup()
        .fix_soname()
        # Relocate DT_RELR from 0x3b8 to 0x40000 after patchelf SONAME update
        .binary_regex_replace(
            b'\x24\x00\x00\x00\x00\x00\x00\x00\xb8\x03\x00\x00\x00\x00\x00\x00',
            b'\x24\x00\x00\x00\x00\x00\x00\x00\x00\x00\x04\x00\x00\x00\x00\x00',
        ),
    (
        'vendor/lib/libJpgEncPipe.so',
        'vendor/lib/libvcodec_utility.so',
        'vendor/lib/libvpu.so',
        'vendor/lib/libvpud_vcodec.so',
        'vendor/lib64/APUWareUtilsServer.so',
        'vendor/lib64/APUWareXrpServer.so',
        'vendor/lib64/AVCSecureVdecCA.so',
        'vendor/lib64/VP9SecureVdecCA.so',
        'vendor/lib64/hw/android.hardware.graphics.allocator@4.0-impl-mediatek.so',
        'vendor/lib64/hw/android.hardware.graphics.mapper@4.0-impl-mediatek.so',
        'vendor/lib64/hw/vendor.mediatek.hardware.camera.lomoeffect@1.0-impl.so',
        'vendor/lib64/hw/vendor.mediatek.hardware.mms@1.6-impl.so',
        'vendor/lib64/lib3a.af.so',
        'vendor/lib64/lib3a.ccudrv.so',
        'vendor/lib64/lib3a.ccuif.so',
        'vendor/lib64/libJpgEncPipe.so',
        'vendor/lib64/libcamalgo.platform2.so',
        'vendor/lib64/libcamalgo.vpunr.so',
        'vendor/lib64/libcamdrv_imem.so',
        'vendor/lib64/libcamdrv_isp.so',
        'vendor/lib64/libdip_imem.so',
        'vendor/lib64/libformatter_mtk.so',
        'vendor/lib64/libheichal.so',
        'vendor/lib64/libmmagent.so',
        'vendor/lib64/libmtkcam.featurepipe.depthmap.so',
        'vendor/lib64/libmtkcam.featurepipe.vsdof_util.so',
        'vendor/lib64/libmtkcam_hwnode.so',
        'vendor/lib64/libmtkcam_imgbuf.so',
        'vendor/lib64/libneuron_adapter.so',
        'vendor/lib64/libneuron_platform.so',
        'vendor/lib64/libtlcWidevineModularDrm.so',
        'vendor/lib64/liburee_meta_drmkeyinstall.so',
        'vendor/lib64/libvpu.so',
        'vendor/lib64/mt6785/libneuron_runtime.so',
    ): blob_fixup()
        .remove_needed('libion.so'),
    (
        'vendor/lib/libapusys_edma.so',
        'vendor/lib/libvcodecdrv.so',
        'vendor/lib64/egl/libGLES_mali.so',
        'vendor/lib64/libanc_dc_plugin_xiaomi_v2.so',
        'vendor/lib64/libapusys_edma.so',
        'vendor/lib64/libdpfw_mt6768.so',
        'vendor/lib64/libgralloc_metadata.so',
        'vendor/lib64/libgralloctypes_mtk.so',
        'vendor/lib64/libmiStereoFactoryRemapLib.so',
        'vendor/lib64/libmialgoengine.so',
        'vendor/lib64/libmtkcam.featurepipe.streaming.so',
    ): blob_fixup()
        .replace_needed('libion.so', 'libion_mtk.so'),
    'vendor/etc/mtk_platform_codecs_config.xml': blob_fixup()
        .regex_replace(
            r'canSwapWidthHeight="true" />',
            'canSwapWidthHeight="true"\n               reencodeSupported="false" />',
        ),
    'vendor/lib64/libcodec2_mtk_c2store.so': blob_fixup()
        .remove_needed('libion.so'),
    (
        'vendor/lib64/libcodec2_mtk_vdec.so',
        'vendor/lib64/libcodec2_mtk_venc.so',
    ): blob_fixup()
        .remove_needed('libion.so')
        .add_needed('libdpfw_mms_66.so')
        .replace_needed('libpqparamparser.so', 'libpqparam_hwc68.so'),
    'vendor/bin/hw/vendor.mediatek.hardware.mms-service': blob_fixup()
        .remove_needed('libion.so')
        .add_needed('libdpframework.so')
        .binary_regex_replace(
            b'\xe0\x03\x14\xaa\x21\x00\x80\x52\x74\x3e\x00\xf9',
            b'\xe0\x03\x14\xaa\x41\x00\x80\x52\x74\x3e\x00\xf9',
        )
        .binary_regex_replace(
            b'\xe0\x03\x13\xaa\x21\x00\x80\x52\x13\x3d\x00\xf9',
            b'\xe0\x03\x13\xaa\x41\x00\x80\x52\x13\x3d\x00\xf9',
        ),
    'vendor/lib64/hw/hwcomposer.mt6785.so': blob_fixup()
        .replace_needed('libdpfw_mt6768.so', 'libdpframework.so')
        .add_needed('libdpfw_mms_66.so')
        .remove_needed('libpq_s68.so')
        .binary_regex_replace(
            b'\xa1\x00\x80\x52\xe0\x03\x13\xaa\xbe\x42\x03\x94',
            b'\xc1\x00\x80\x52\xe0\x03\x13\xaa\xbe\x42\x03\x94',
        )
        .binary_regex_replace(
            b'\xa1\x00\x80\x52\x8a\xf5\x02\x94\x08\x17\x40\xf9',
            b'\xc1\x00\x80\x52\x8a\xf5\x02\x94\x08\x17\x40\xf9',
        )
        # Keep worst-case YUV alignment probe even (srcW-2, srcH-2) so mt6785
        # libdpframework DpAsyncBlitStream::queryHWSupport does not reject odd
        # dimensions with "invalid src width alignment" (NSET:10505).
        .binary_regex_replace(
            b'\xc8\x02\x05\x2a\x1f\x05\x0d\x72\x80\x01\x00\x54\xa0\x06\x00\x51\x61\x06\x00\x51\x22\x0b\x00\x11\x43\x0b\x00\x11',
            b'\xc8\x02\x05\x2a\x1f\x05\x0d\x72\x80\x01\x00\x54\xa0\x0a\x00\x51\x61\x0a\x00\x51\x22\x0b\x00\x11\x43\x0b\x00\x11',
        )
        # Route non-protected HDR layers to SurfaceFlinger GPU client
        # composition in DeviceCapability::isMMLayerValid() while keeping
        # HWCMediator::displayGetHdrCapability() intact so apps (DevCheck,
        # YouTube, Netflix) still detect HDR10/HDR10+/HLG/Dolby Vision support.
        # On Linux 6.6 MT6785 HWC device composition lacks HLG/BT2020 tone
        # mapping (causing washed-out colors), whereas GPU composition applies
        # the HLG/PQ transfer correctly. Protected/secure Widevine L1 buffers
        # (bit 14 BufferUsage::PROTECTED or bit 28 MTK GRALLOC_USAGE_SECURE)
        # remain on HWC device composition since RenderEngine has no protected
        # context.
        .binary_regex_replace(
            b'\x88\x00\x00\x36\x89\x18\x00\x34\xc8\x02\x1c\x32\x04\x00\x00\x14',
            b'\x88\x00\x00\x36\x48\x9b\x40\xb9\x08\x39\x48\x2a\x48\x18\x70\x36',
        ),
    'vendor/lib64/libgpu_aux.so': blob_fixup()
        .replace_needed('libdpfw_mt6768.so', 'libdpframework.so')
        .add_needed('libdpfw_mms_66.so')
        .binary_regex_replace(
            b'\xbb\x39\x00\x94\xe0\x03\x14\xaa\x21\x00\x80\x52\xb4\x02\x00\xf9',
            b'\xbb\x39\x00\x94\xe0\x03\x14\xaa\x41\x00\x80\x52\xb4\x02\x00\xf9',
        )
        .call(blob_fixup_gpu_aux_refbase),
    'vendor/lib64/libgralloc_extra.so': blob_fixup()
        .replace_needed('libion.so', 'libion_mtk.so')
        # ge_perform_ion_debug(): stub direct ION ioctl (0xc0104906, ENOTTY on 6.6)
        .binary_regex_replace(
            b'\x01\x02\xb8\x72\xf8\xdb\x00\xa9\x58\x0d\x00\x94\xf4\x03\x00\x2a',
            b'\x01\x02\xb8\x72\xf8\xdb\x00\xa9\xe0\x03\x1f\x2a\xf4\x03\x00\x2a',
        ),
    'vendor/bin/hw/android.hardware.media.c2-mediatek': blob_fixup()
        # Load libion_mtk.so before libcodec2_vndk.so so static libion_legacy
        # exports in libcodec2_vndk.so cannot preempt ion_* in C2/dpframework.
        .add_needed('libion_mtk.so'),
    (
        'vendor/lib/AVCSecureVdecCA.so',
        'vendor/lib/VP9SecureVdecCA.so',
        'vendor/lib/libvcodecdrv_header_stub.so',
    ): blob_fixup()
        .remove_needed('libion.so'),
    (
        'vendor/bin/v3avpud',
        'vendor/lib/libvpudv3a_vcodec.so',
    ): blob_fixup()
        .remove_needed('libion.so')
        .replace_needed('libvcodec_utility_v3a.so', 'libvcodec_utility.so'),
    'vendor/lib/libvcodecdrv_stock.so': blob_fixup()
        .remove_needed('libion_mtk.so'),
    'vendor/lib64/mt6785/libdpframework.so': blob_fixup()
        .remove_needed('libion.so')
        .call(blob_fixup_dpframework_pq_stubs),
    'vendor/lib64/libdlbdsservice.so': blob_fixup()
        .replace_needed("libstagefright_foundation.so", "libstagefright_foundation-v33.so"),
}  # fmt: skip

module = ExtractUtilsModule(
    'rosemary',
    'xiaomi',
    blob_fixups=blob_fixups,
    lib_fixups=lib_fixups,
    namespace_imports=namespace_imports,
    add_firmware_proprietary_file=True,
)

if __name__ == '__main__':
    utils = ExtractUtils.device(module)
    utils.run()
