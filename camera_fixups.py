# SPDX-FileCopyrightText: 2024 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# Camera blob fixups for nuwa, used by extract-files.py.
#
# Helpers: a64_b/a64_cond (AArch64 branch encoders), elf_patch (patch code by
# virtual address with expected-word checks), and the blob_fixup_* callbacks.
# Every patch asserts the bytes it expects, so a changed blob fails loudly
# instead of being silently corrupted.

def blob_fixup_night_denoise(
    ctx: 'BlobFixupCtx',
    file: 'File',
    file_path: str,
    *args,
    **kwargs,
):
    # ArcSoft SuperNight per-ISO tuning rows (48 bytes): mode, ISO upper bound,
    # int64 use_outer_param, then brightness, curve shadow/mid/highlight/contrast,
    # tone contrast/length and AI denoise intensity. -100 keeps the library
    # default (~75-87). Use 40 there and lower the explicit high ISO values by 20.
    import struct

    with open(file_path, 'rb') as f:
        data = bytearray(f.read())

    rows = []
    off = 0
    while (off := data.find(struct.pack('<iIq', 2029, 200, 1), off)) != -1:
        o = off
        while struct.unpack_from('<i', data, o)[0] in (2029, 2030, 2031) and \
                struct.unpack_from('<q', data, o + 8)[0] == 1:
            rows.append(o + 44)
            o += 48
        off = o
    assert len(rows) == 175, f'unexpected SuperNight table layout ({len(rows)} rows)'

    for o in rows:
        value = struct.unpack_from('<i', data, o)[0]
        assert value == -100 or 75 <= value <= 90, 'already patched'
        struct.pack_into('<i', data, o, 40 if value == -100 else max(40, value - 20))

    with open(file_path, 'wb') as f:
        f.write(data)


def a64_b(src: int, dst: int, op: int = 0x14000000) -> int:
    return op | (((dst - src) >> 2) & 0x3FFFFFF)


def a64_cond(src: int, dst: int, op: int) -> int:
    # b.cond / cbz / cbnz / tbnz: imm19 at bit 5, op carries cond / Rt
    return op | ((((dst - src) >> 2) & 0x7FFFF) << 5)


def elf_patch(data: bytearray, patches, extend_exec_to: int = 0):
    # patches: (vaddr, [expected words], [new words]), vaddr mapped via PT_LOAD
    import struct

    phoff = struct.unpack_from('<Q', data, 0x20)[0]
    phentsize, phnum = struct.unpack_from('<HH', data, 0x36)
    loads = []
    for i in range(phnum):
        p = phoff + i * phentsize
        p_type, p_flags, p_offset, p_vaddr = struct.unpack_from('<IIQQ', data, p)
        p_filesz = struct.unpack_from('<Q', data, p + 32)[0]
        if p_type == 1:
            loads.append((p, p_flags, p_offset, p_vaddr, p_filesz))

    if extend_exec_to:
        # grow the executable PT_LOAD over the zero padding before the next segment
        p, _, p_offset, p_vaddr, p_filesz = next(l for l in loads if l[1] & 1)
        end = p_offset + p_filesz
        assert p_vaddr + p_filesz <= extend_exec_to and \
            not any(data[end:extend_exec_to - p_vaddr + p_offset]), 'no room'
        struct.pack_into('<QQ', data, p + 32, *(extend_exec_to - p_vaddr,) * 2)
        loads = [(p, f, o, v, extend_exec_to - p_vaddr if q == p else s)
                 for (q, f, o, v, s) in loads]

    for vaddr, old, new in patches:
        off = next(o + vaddr - v for (_, _, o, v, s) in loads if v <= vaddr < v + s)
        cur = list(struct.unpack_from(f'<{len(old)}I', data, off))
        assert cur == old, f'unexpected code at {vaddr:#x}'
        struct.pack_into(f'<{len(new)}I', data, off, *new)


def blob_fixup_elf_patch(ctx, file, file_path, patches, extend_exec_to=0, **kwargs):
    with open(file_path, 'rb') as f:
        data = bytearray(f.read())
    elf_patch(data, patches, extend_exec_to)
    with open(file_path, 'wb') as f:
        f.write(data)


def blob_fixup_replace_once(ctx, file, file_path, *pairs, **kwargs):
    with open(file_path, 'r', newline='', encoding='utf-8') as f:
        data = f.read()
    for old, new in pairs:
        assert data.count(old) == 1, f'expected one match of {old!r}'
        data = data.replace(old, new)
    with open(file_path, 'w', newline='', encoding='utf-8') as f:
        f.write(data)


# Front SuperNight SE in photo mode
FRONT_SE_GS_CAVE = 0x13F310
FRONT_SE_GS_PATCHES = [
    # UpdateKeysForCaptureRequest: with xiaomi.mivi.supernight set, send front
    # (cameraId 1) requests down the non-MIVI path like night mode does
    # (customVendorTag 4 -> RTBayer2YUV); tag 8 has no front graph.
    (0x75D6C, [a64_cond(0x75D6C, 0x75DA4, 0xB400000A)], [a64_b(0x75D6C, FRONT_SE_GS_CAVE)]),
    (FRONT_SE_GS_CAVE, [0] * 6, [
        a64_cond(FRONT_SE_GS_CAVE, 0x75DA4, 0xB400000A),       # cbz x10, 0x75da4
        0xB94002EA,                                            # ldr w10, [x23]
        0x7100055F,                                            # cmp w10, #1
        0xF9401BEA,                                            # ldr x10, [sp, #0x30]
        a64_cond(FRONT_SE_GS_CAVE + 16, 0x75DA4, 0x54000000),  # b.eq 0x75da4
        a64_b(FRONT_SE_GS_CAVE + 20, 0x75D70),                 # b 0x75d70
    ]),
]
FRONT_SE_AIASD_PATCHES = [
    # front camera: do not force dxo_se_triggerEnable off
    (0x12888, [a64_cond(0x12888, 0x1291C, 0x54000001)], [a64_b(0x12888, 0x1291C)]),
    # front camera in photo mode (0x9001): do not drop the SN trigger
    (0x12E88, [0x370004B9], [0xD503201F]),
    # GetSNEVData: front outside night mode got 0 frames; use the night mode
    # front EV plan (8 frames)
    (0x169B4, [0x2A1F03E8, 0xB90002BF, 0x71000D7F, 0x54FFF940],
              [0x71000D7F, a64_cond(0x169B8, 0x16CE4, 0x54000000),
               0x2A1F03E8, 0xB90002BF]),
]
HDR_ON_AIASD_CAVE1 = 0x45680
HDR_ON_AIASD_CAVE2 = 0x456A0
HDR_ON_AIASD_PATCHES = [
    # OnProcessRequest: when CapMode (xiaomi.hdr.hdrChecker.status at *x2) is
    # 1 (HDR-ON), do not skip XMI_HDR_ParameterDetect on MIALGO_SD == 0, and
    # preserve XMI_HDR_ParameterDetect's *pHDRTrigger instead of overwriting it
    # with MIALGO_SD's HDR trigger ([x20, #0x2ee8]).
    (0x2A550, [a64_cond(0x2A550, 0x2BFA4, 0x54000001)],
              [a64_b(0x2A550, HDR_ON_AIASD_CAVE1)]),
    (HDR_ON_AIASD_CAVE1, [0] * 5, [
        a64_cond(HDR_ON_AIASD_CAVE1, 0x2A554, 0x54000000),     # b.eq 0x2a554
        0xB9400044,                                            # ldr w4, [x2]
        0x7100049F,                                            # cmp w4, #1
        a64_cond(HDR_ON_AIASD_CAVE1 + 12, 0x2A554, 0x54000000),# b.eq 0x2a554
        a64_b(HDR_ON_AIASD_CAVE1 + 16, 0x2BFA4),               # b 0x2bfa4
    ]),
    (0x2AEC0, [0xB90842AF], [a64_b(0x2AEC0, HDR_ON_AIASD_CAVE2)]),
    (HDR_ON_AIASD_CAVE2, [0] * 6, [
        0xF940B3F0,                                            # ldr x16, [sp, #0x160]
        0xB9400210,                                            # ldr w16, [x16]
        0x7100061F,                                            # cmp w16, #1
        a64_cond(HDR_ON_AIASD_CAVE2 + 12, 0x2AEC4, 0x54000000),# b.eq 0x2aec4
        0xB90842AF,                                            # str w15, [x21, #0x840]
        a64_b(HDR_ON_AIASD_CAVE2 + 20, 0x2AEC4),               # b 0x2aec4
    ]),
]
FRONT_SE_MIHAL_PATCHES = [
    # CameraMode::canDoSuperNight: front request with MI_SUPERNIGHT_ENABLED set
    # is accepted directly; the checker frame sum stays 0 outside night mode
    (0xC068C, [a64_cond(0xC068C, 0xC0824, 0x35000015)],
              [a64_cond(0xC068C, 0xC0834, 0x35000015)]),
]
HDR_ON_CHECKER_PATCHES = [
    # finalizeHDRChecker: when CapMode (xiaomi.hdr.hdrChecker.status at
    # [x19, #0x107c]) is 1 (HDR-ON), force trigger detection instead of gating
    # on scene/DRC thresholds while still running EV calculation; keep
    # CapMode == 2 (HDR-AUTO) on the stock scene-detection branch.
    (0x931D4, [a64_cond(0x931D4, 0x93218, 0x3500000A),
               0xB940466A,
               0x7100095F,
               a64_cond(0x931E0, 0x93218, 0x54000003)],
              [0xB9507E6A,
               0x7100055F,
               a64_cond(0x931DC, 0x93218, 0x54000001),
               0xD503201F]),
    (0x936B0, [0x7100091F,
               a64_cond(0x936B4, 0x937B8, 0x54000003),
               a64_cond(0x936B8, 0x937B8, 0x3500000B)],
              [0xB9507E68,
               0x7100051F,
               a64_cond(0x936B8, 0x937B8, 0x54000001)]),
]

FRONT_SE_SN_NODE = '''        {
            "NodeName": "com.xiaomi.plugin.miaiportraitsupernight",
            "NodeInstance": "MiAiPortraitSuperNight",
            "InputFormat": "YUV420_NV12",
            "OutputFormat": "YUV420_NV12"
        },
'''
FRONT_SE_SRC_LINK = '''                "NodeInstance": "SourceBuffer"
            },
            "DstPort": {
                "PortId": 0,
                "NodeInstance": "HDRInstance0"
            }
        },
'''
