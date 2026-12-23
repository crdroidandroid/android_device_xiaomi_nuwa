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
    blob_fixup_byte_patch,
    FRONT_SE_GS_PATCHES,
    FRONT_SE_AIASD_PATCHES,
    HDR_ON_AIASD_PATCHES,
    FRONT_SE_MIHAL_PATCHES,
    HDR_ON_CHECKER_PATCHES,
    FRONT_GLOBAL_TUNING_PATCHES,
    CAMX_OPEN_FAIL_PATCHES,
    CAMX_OPEN_FAIL_EXEC_END,
    blob_fixup_front_chromatix_lowlight,
    blob_fixup_wide_chromatix_ev,
    blob_fixup_wide_video_ev,
    blob_fixup_wide_video_awb,
    blob_fixup_tele_se_gamma,
    blob_fixup_wide_se_gamma,
    blob_fixup_ultra_se_gamma,
    blob_fixup_rawhdr_denoise_wide,
    blob_fixup_rawhdr_denoise_uw,
    RAWHDR_MERGE_FIXUPS,
    FRONT_SE_SN_NODE,
    FRONT_SE_SRC_LINK,
    VIDEO_BOKEH_4K_ENGINE_PATCHES,
    VIDEO_BOKEH_4K_NODE_PATCHES,
    VIDEO_BOKEH_4K_MASK_PATCHES,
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
        )
        .regex_replace(
            'isPortraitRepairSupportMask=0x26\n',
            'isPortraitRepairSupportMask=0x15\n',
        )
        .regex_replace(
            'isLargeRamPortraitRepairSupportMask=0x2e\n',
            'isLargeRamPortraitRepairSupportMask=0x15\n',
        )
        .regex_replace(
            'VideoBokehConfigurations=1@5@30\\|1@6@30\\|2@5@30\\|2@6@30\\|3@5@30\\|3@6@30\\|4@5@30\\|4@6@30\n',
            'VideoBokehConfigurations=1@5@30@6@30@8@30|2@5@30@6@30|3@5@30@6@30@8@30|'
            '4@5@30@6@30@8@30|5@5@30@6@30@8@30|6@5@30@6@30@8@30|7@5@30@6@30@8@30|'
            '8@5@30@6@30@8@30|9@5@30@6@30@8@30|10@5@30@6@30@8@30|11@5@30@6@30@8@30\n',
        ),
    'odm/lib64/hw/camera.qcom.so': blob_fixup()
        .call(blob_fixup_elf_patch, FRONT_GLOBAL_TUNING_PATCHES + CAMX_OPEN_FAIL_PATCHES,
              CAMX_OPEN_FAIL_EXEC_END),
    'odm/lib64/camera/com.qti.tuned.nuwa_sunny_ov32c_front_global.bin': blob_fixup()
        .call(blob_fixup_front_chromatix_lowlight),
    'odm/etc/camera/miai_psn_config.yaml': blob_fixup()
        .call(blob_fixup_replace_once,
            ('    dldenoise_lux_thres: 250\n    dldenoise_iso_thres: 230\n',
             '    dldenoise_lux_thres: 440\n    dldenoise_iso_thres: 3600\n'),
            ('    m_min_front_dlw: 0.2\n    m_max_front_dlw: 0.4\n    m_min_back_dlw: 0.4\n    m_max_back_dlw: 0.7\n    nlm_window_size: 7\n',
             '    m_min_front_dlw: 0.0\n    m_max_front_dlw: 0.08\n    m_min_back_dlw: 0.15\n    m_max_back_dlw: 0.30\n    nlm_window_size: 3\n'),
            ('    portrait_sharp_0: 1.2 # 2.0\n    portrait_sharp_1: 1.0 # 1.6\n    portrait_sharp_2: 0.8 # 1.2\n    portrait_sharp_3: 0.6 # 1.2\n',
             '    portrait_sharp_0: 1.4 # 2.0\n    portrait_sharp_1: 1.2 # 1.6\n    portrait_sharp_2: 1.0 # 1.2\n    portrait_sharp_3: 0.8 # 1.2\n'),
            ('    blend_sharpen_lux_thres: 400\n',
             '    blend_sharpen_lux_thres: 500\n'),
        ),
    'odm/etc/camera/hdrcheckerparamsettings.yml': blob_fixup()
        .call(blob_fixup_replace_once,
            ('      HDR-AUTO: # [uw, wide, 2x, tele]\n'
             '        real_drc_gain: [3.5, 6.0, 3.5, 3.5]\n'
             '        real_drc_gain_with_face: [2.75, 4.0, 2.75, 2.75]\n'
             '        luxindex: [360, 325, 360, 360]\n',
             '      HDR-AUTO: # [uw, wide, 2x, tele]\n'
             '        real_drc_gain: [3.5, 3.5, 3.5, 3.5]\n'
             '        real_drc_gain_with_face: [2.75, 2.75, 2.75, 2.75]\n'
             '        luxindex: [360, 360, 360, 360]\n'),
            ('      enable_on: [1, 1, 1, 1]\n'
             '      exp_time: [30, 30, 30, 30]\n'
             '      luxindex: [325, 325, 325, 325]\n',
             '      enable_on: [1, 1, 1, 1]\n'
             '      exp_time: [30, 30, 30, 30]\n'
             '      luxindex: [450, 325, 325, 325]\n'),
            ('      detect_with_model:\n        enable: [1, 0, 0, 0]\n',
             '      detect_with_model:\n        enable: [0, 0, 0, 0]\n'),
            ('    ev_lowlight: [-30, 0, -12]\n    ev_lowlight_bright: [-30, 0, -12]\n',
             '    ev_lowlight: [-36, 0, -18]\n    ev_lowlight_bright: [-36, 0, -18]\n'),
            ('    ev_limit: [[-12, -30], [-12, -30], [-12, -30], [-12, -30]]\n',
             '    ev_limit: [[-18, -36], [-18, -36], [-18, -36], [-18, -36]]\n'),
            ('    ev_attenuation: [-24, -24, -24, -24]\n',
             '    ev_attenuation: [-36, -36, -36, -36]\n'),
            ('          luxindex: [300, 250, 250, 250]\n',
             '          luxindex: [380, 380, 380, 380]\n'),
            ('      ev_comp_coef: [-9, -6, -6, -6]\n',
             '      ev_comp_coef: [-12, -12, -12, -12]\n'),
        ),
    'odm/etc/camera/miai_hdr_raw_classic_config.yaml': blob_fixup()
        .call(blob_fixup_replace_once, *RAWHDR_MERGE_FIXUPS),
    'odm/etc/camera/miai_hdr_raw_vivid_config.yaml': blob_fixup()
        .call(blob_fixup_replace_once,
            *RAWHDR_MERGE_FIXUPS,
            ('    Lighten_sky:\n      is_lighten: 1\n',
             '    Lighten_sky:\n      is_lighten: 0\n'),
        ),
    (
        'odm/etc/camera/miai_hdr_raw_denoise_wide_classic_config.yaml',
        'odm/etc/camera/miai_hdr_raw_denoise_wide_vivid_config.yaml',
    ): blob_fixup()
        .call(blob_fixup_rawhdr_denoise_wide),
    (
        'odm/etc/camera/miai_hdr_raw_denoise_uw_classic_config.yaml',
        'odm/etc/camera/miai_hdr_raw_denoise_uw_vivid_config.yaml',
    ): blob_fixup()
        .call(blob_fixup_rawhdr_denoise_uw),
    'odm/lib64/camera/com.qti.tuned.nuwa_semco_imx989_wide.bin': blob_fixup()
        .call(blob_fixup_wide_chromatix_ev)
        .call(blob_fixup_wide_video_ev)
        .call(blob_fixup_wide_video_awb)
        .call(blob_fixup_wide_se_gamma),
    'odm/lib64/camera/com.qti.tuned.nuwa_ofilm_s5kjn1_tele.bin': blob_fixup()
        .call(blob_fixup_tele_se_gamma),
    'odm/lib64/camera/com.qti.tuned.nuwa_ofilm_s5kjn1_ultra.bin': blob_fixup()
        .call(blob_fixup_ultra_se_gamma),
    (
        'odm/etc/camera/sceneDetection.xml',
        'odm/etc/camera/xiaomiSceneDetection.xml',
    ): blob_fixup()
        .regex_replace(
            '<indoors_no_se_enable>1</indoors_no_se_enable>',
            '<indoors_no_se_enable>0</indoors_no_se_enable>',
        )
        .regex_replace(
            r'(<dxo_nightview_3 feature="tele" enable="true">\s*'
            r'<dxo_nightview_extreme_dark_lux>)(?:405|410)(\.0|)(<)',
            r'\g<1>375\g<2>\g<3>',
        )
        .regex_replace(
            r'(<dxo_nightview_[01] feature="(?:wide_default|wide2)" enable="true">\s*'
            r'<dxo_nightview_extreme_dark_lux>)385\.0(<)',
            r'\g<1>360.0\g<2>',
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
    'odm/lib64/hw/vendor.xiaomi.sensor.citsensorservice@2.0-impl.so': blob_fixup()
        .replace_needed('libdisplayconfig.qti.so', 'libdispconfig-xiaomi.so'),
    (
    'odm/lib64/hw/vendor.xiaomi.hw.touchfeature@1.0-impl.so',
    'odm/bin/hw/vendor.xiaomi.hw.touchfeature@1.0-service'
    ): blob_fixup()
        .replace_needed('vendor.xiaomi.hw.touchfeature@1.0.so', 'vendor.xiaomi.hw.touchfeature@1.0_vendor.so'),
    (
        'odm/lib64/libcamxcommonutils.so',
        'odm/lib64/libmialgoengine.so'
    ): blob_fixup()
        .add_needed('libprocessgroup_shim.so'),
    (
        'odm/lib64/hw/com.qti.chi.override.so',
        'odm/lib64/libchifeature2.so',
    ): blob_fixup()
        .add_needed('libprocessgroup_shim.so')
        .call(blob_fixup_byte_patch, VIDEO_BOKEH_4K_MASK_PATCHES),
    'odm/lib64/libvideoBokeh.so': blob_fixup()
        .call(blob_fixup_byte_patch, VIDEO_BOKEH_4K_ENGINE_PATCHES),
    'odm/lib64/camera/components/com.mi.node.rearvideo.so': blob_fixup()
        .call(blob_fixup_byte_patch, VIDEO_BOKEH_4K_NODE_PATCHES),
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
