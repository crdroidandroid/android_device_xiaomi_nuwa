#!/usr/bin/env -S PYTHONPATH=../../../tools/extract-utils python3
#
# SPDX-FileCopyrightText: 2024 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

import extract_utils.tools


from extract_utils.fixups_blob import (
    blob_fixup,
    blob_fixups_user_type,
)
from extract_utils.fixups_lib import (
    lib_fixup_vendorcompat,
    lib_fixups_user_type,
    libs_proto_3_9_1,
)
from extract_utils.main import (
    ExtractUtils,
    ExtractUtilsModule,
)

from camera_fixups import (
    blob_fixup_night_denoise,
    blob_fixup_elf_patch,
    blob_fixup_replace_once,
    FRONT_SE_GS_PATCHES,
    FRONT_SE_AIASD_PATCHES,
    HDR_ON_AIASD_PATCHES,
    FRONT_SE_MIHAL_PATCHES,
    HDR_ON_CHECKER_PATCHES,
    FRONT_SE_SN_NODE,
    FRONT_SE_SRC_LINK,
)

namespace_imports = [
    'device/xiaomi/nuwa',
    'device/xiaomi/sm8550-common',
    'hardware/qcom-caf/sm8550',
    'hardware/xiaomi',
    'vendor/qcom/opensource/commonsys-intf/display',
    'vendor/xiaomi/sm8550-common',
]

lib_fixups: lib_fixups_user_type = {
    libs_proto_3_9_1: lib_fixup_vendorcompat,
}

blob_fixups: blob_fixups_user_type = {
    'odm/lib64/libarcsoft_super_night_raw.so': blob_fixup()
        .call(blob_fixup_night_denoise),
    'odm/lib64/com.qti.feature2.gs.sm8550.so': blob_fixup()
        .call(blob_fixup_elf_patch, FRONT_SE_GS_PATCHES, 0x13F400),
    'odm/lib64/camera/components/com.mi.node.aiasd.so': blob_fixup()
        .call(blob_fixup_elf_patch, FRONT_SE_AIASD_PATCHES + HDR_ON_AIASD_PATCHES, 0x45700),
    'odm/etc/camera/xiaomi/frontsinglesnapshot.json': blob_fixup()
        .call(blob_fixup_replace_once,
            ('      "Node": [\n', '      "Node": [\n' + FRONT_SE_SN_NODE),
            (FRONT_SE_SRC_LINK, FRONT_SE_SRC_LINK.replace('HDRInstance0', 'MiAiPortraitSuperNight') +
                '        {\n            "SrcPort": {\n                "PortId": 0,\n'
                '                "NodeInstance": "MiAiPortraitSuperNight"\n            },\n'
                '            "DstPort": {\n                "PortId": 0,\n'
                '                "NodeInstance": "HDRInstance0"\n            }\n        },\n'),
        ),
    'odm/etc/camera/xiaomi/mivivendorstreamconfig.json': blob_fixup()
        .call(blob_fixup_replace_once,
            ('"Signature": "SingleFront",\n                "BufferLimitCnt": 3,',
             '"Signature": "SingleFront",\n                "BufferLimitCnt": 8,'),
            ('// 0001 0010, 0x12, vendorMfnr/hdr\n                "FeatureMask" : 18,',
             '// 0001 0001 0010, 0x112, vendorMfnr/hdr/sn\n                "FeatureMask" : 274,'),
        ),
    (
        'odm/etc/camera/enhance_motiontuning.xml',
        'odm/etc/camera/night_motiontuning.xml',
        'odm/etc/camera/motiontuning.xml'
    ): blob_fixup()
        .regex_replace('xml=version', 'xml version'),
    'odm/etc/camera/camxoverridesettings.txt': blob_fixup()
        .regex_replace(
            '#720P@30 0x01 1080P@30 0x02 1080P@60 0x04 4K@30 0x08\nvideoSATSupportedRange=0x8F',
            '#720P@30 0x01 1080P@30 0x02 1080P@60 0x04 4K@30 0x08 4K@60 0x10\nvideoSATSupportedRange=0x9F',
        )
        .regex_replace(
            'multiCameraEnable=TRUE\n',
            'multiCameraEnable=TRUE\nmultiCameraFrameSyncMask=0\n',
        )
        .regex_replace(
            'MIVISuperNightSupportMask=0x3C170717\n',
            'MIVISuperNightSupportMask=0x3C170737\n',
        ),
    (
        'odm/etc/camera/sceneDetection.xml',
        'odm/etc/camera/xiaomiSceneDetection.xml',
    ): blob_fixup()
        .regex_replace(
            '<indoors_no_se_enable>1</indoors_no_se_enable>',
            '<indoors_no_se_enable>0</indoors_no_se_enable>',
        ),
    (
        'odm/lib64/libailab_rawhdr.so',
        'odm/lib64/libxmi_high_dynamic_range_cdsp.so',
    ): blob_fixup()
        .strip_debug_sections(),
    (
        'odm/etc/camera/mihal_overlap/overlap_config.json',
        'odm/etc/camera/mihal_overlap/proj_overlap_config.json'
    ): blob_fixup()
        .regex_replace('com.instagram.android', ''),
    (
    'odm/lib64/hw/vendor.xiaomi.hw.touchfeature@1.0-impl.so',
    'odm/bin/hw/vendor.xiaomi.hw.touchfeature@1.0-service'
    ): blob_fixup()
        .replace_needed('vendor.xiaomi.hw.touchfeature@1.0.so', 'vendor.xiaomi.hw.touchfeature@1.0_vendor.so'),
    (
        'odm/lib64/libcamxcommonutils.so',
        'odm/lib64/hw/com.qti.chi.override.so',
        'odm/lib64/libchifeature2.so',
        'odm/lib64/libmialgoengine.so'
    ): blob_fixup()
        .add_needed('libprocessgroup_shim.so'),
    (
        'odm/lib64/libMiPhotoFilter.so',
        'odm/lib64/libTrueSight.so',
    ): blob_fixup()
        .clear_symbol_version('AHardwareBuffer_allocate')
        .clear_symbol_version('AHardwareBuffer_describe')
        .clear_symbol_version('AHardwareBuffer_lockPlanes')
        .clear_symbol_version('AHardwareBuffer_release')
        .clear_symbol_version('AHardwareBuffer_unlock')
        .clear_symbol_version('AHardwareBuffer_isSupported'),
    'odm/lib64/libTrueSight.so': blob_fixup()
        .clear_symbol_version('AHardwareBuffer_lock'),
    'odm/lib64/libmorpho_ubwc.so': blob_fixup()
        .clear_symbol_version('AHardwareBuffer_describe'),
    'vendor/lib64/libsnpe_config.so': blob_fixup()
        .add_needed('liblog.so'),
    (
    'odm/lib64/hw/camera.xiaomi.so'
    ): blob_fixup()
        .replace_needed('libui.so', 'libui-v33.so')
        .add_needed('libprocessgroup_shim.so')
        .call(blob_fixup_elf_patch, FRONT_SE_MIHAL_PATCHES),
    'odm/lib64/libxmi_hdr_checker.so': blob_fixup()
        .call(blob_fixup_elf_patch, HDR_ON_CHECKER_PATCHES),
}

module = ExtractUtilsModule(
    'nuwa',
    'xiaomi',
    blob_fixups=blob_fixups,
    lib_fixups=lib_fixups,
    namespace_imports=namespace_imports,
    check_elf=True,
    add_firmware_proprietary_file=True,
)

if __name__ == '__main__':
    utils = ExtractUtils.device_with_common(
        module, 'sm8550-common', module.vendor
    )
    utils.run()
