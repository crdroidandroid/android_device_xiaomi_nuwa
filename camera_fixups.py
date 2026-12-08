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


def blob_fixup_byte_patch(ctx, file, file_path, patches, **kwargs):
    # patches: (file offset, expected hex, new hex)
    with open(file_path, 'rb') as f:
        data = bytearray(f.read())
    for off, old, new in patches:
        old, new = bytes.fromhex(old), bytes.fromhex(new)
        assert len(old) == len(new) and data[off:off + len(old)] == old, \
            f'unexpected bytes at {off:#x} in {file_path}'
        data[off:off + len(new)] = new
    with open(file_path, 'wb') as f:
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

FRONT_GLOBAL_TUNING_PATCHES = [
    # CamX::ImageSensorModuleData::GetChromatixName: fall through from
    # ro.boot.hwc to ro.miui.build.region so CN hardware running a global
    # build loads com.qti.tuned.nuwa_sunny_ov32c_front_global.bin instead of
    # the CN front tuning (which lacks the global green/yellow/TL84 AWB zones).
    (0x15AD6FC, [a64_cond(0x15AD6FC, 0x15AD718, 0x54000001)], [0xD503201F]),
]


def blob_fixup_front_chromatix_lowlight(ctx, file, file_path, *args, **kwargs):
    # Front OV32C global Chromatix (QTI V3.5.1): in Snapshot Feature2=0
    # (used by Front Auto-Night RTBayer2YUV before 8-frame MiAiPortraitSuperNight
    # stacking), stock ANR14 applies 5x stronger spatial luma NR at ISO 6000
    # while ASF35 halves edge sharpening, erasing fine facial detail before
    # multi-frame merge. Shift only Snapshot T4=0 high-ISO bins (ISO >= 2350,
    # bins 6..10) down ~2 stops in ANR14 (ISO 800/1600/2350) and use ISO 1600
    # ASF35 (noise deadzone 32), leaving BPCABF41/HNR11 chroma NR, Preview,
    # Video, and ISO <= 1600 untouched.
    import struct
    import zlib

    with open(file_path, 'rb') as f:
        data = bytearray(f.read())

    orig_crc = struct.unpack_from('<I', data, len(data) - 4)[0]
    calc_crc = zlib.crc32(data[:-4]) & 0xFFFFFFFF
    assert orig_crc == calc_crc, (
        f'Chromatix CRC mismatch: {orig_crc:#x} != {calc_crc:#x}'
    )

    secs = {
        struct.unpack_from('<I', data, 0xA8 + i * 12)[0]:
            struct.unpack_from('<II', data, 0xAC + i * 12)
        for i in range(3)
    }
    sec0_off, sec0_sz = secs[0]
    sec1_off, _ = secs[1]
    sec2_off, sec2_sz = secs[2]
    n_rec = (sec0_sz - 4) // 60
    s2 = [
        struct.unpack_from('<5i', data, sec2_off + i * 20)
        for i in range(sec2_sz // 20)
    ]

    recs = []
    by_pid = {}
    for i in range(n_rec):
        off = sec0_off + 4 + i * 60
        raw = bytes(data[off:off + 60])
        name = raw[:32].split(b'\x00', 1)[0].decode('ascii', 'ignore')
        vals = struct.unpack_from('<IIIIiii', raw, 32)
        rec = (i, name, *vals)
        recs.append(rec)
        by_pid.setdefault(vals[5], []).append(rec)

    def mode_chain(u2: int) -> list[tuple[int, int]]:
        cur = (u2 // 18) * 18
        chain = []
        seen = set()
        while cur not in seen:
            seen.add(cur)
            r = s2[cur]
            mw = r[1] & 0xFFFFFFFF
            t, v = mw & 0xFFFF, (mw >> 16) & 0xFFFF
            if t or v:
                chain.append((t, v))
            if cur == 0:
                break
            cur = r[3]
        chain.reverse()
        return chain

    def is_snap_t4_0(u2: int) -> bool:
        if u2 == 0xFFFFFFFF:
            return False
        ch = dict(mode_chain(u2))
        return ch.get(2) == 1 and ch.get(4) == 0 and 6 not in ch

    def collect_regions(rec):
        tp = struct.unpack_from('<I', data, sec1_off + rec[5] + rec[6] - 4)[0]
        k = by_pid[tp][0][0]
        regs = []
        while k < n_rec:
            rk = recs[k]
            if k > by_pid[tp][0][0] and rk[1] == 'revision':
                break
            if rk[1] == 'region' and rk[6] > 0:
                regs.append((sec1_off + rk[5], rk[6]))
            k += 1
        return regs

    orig_data = bytes(data)
    anr_modes = 0
    asf_modes = 0
    seen_writes = set()
    for rec in recs:
        if rec[1] == 'anr14_ipe_v2' and is_snap_t4_0(rec[4]):
            regs = collect_regions(rec)
            assert len(regs) == 11, f'unexpected ANR14 region count {len(regs)}'
            orig = [orig_data[o:o + s] for o, s in regs]
            assert orig[6] != orig[4], 'front Chromatix already patched'
            for dst_b, src_b in ((6, 4), (7, 5), (8, 5), (9, 5), (10, 6)):
                do, ds = regs[dst_b]
                assert ds == len(orig[src_b]) == 8544
                data[do:do + ds] = orig[src_b]
                seen_writes.add(('anr14', do))
            anr_modes += 1
        elif rec[1] == 'asf35_ipe_v2' and is_snap_t4_0(rec[4]):
            regs = collect_regions(rec)
            assert len(regs) == 17, f'unexpected ASF35 region count {len(regs)}'
            orig = [orig_data[o:o + s] for o, s in regs]
            for dst_b in (6, 7, 8):
                do, ds = regs[dst_b]
                assert ds == len(orig[5]) == 4360
                data[do:do + ds] = orig[5]
                seen_writes.add(('asf35', do))
            for dst_b in range(15, len(regs)):
                do, ds = regs[dst_b]
                assert ds == len(orig[14]) == 4360
                data[do:do + ds] = orig[14]
                seen_writes.add(('asf35', do))
            asf_modes += 1

    assert anr_modes == 4 and asf_modes == 4 and len(seen_writes) == 8, (
        f'unexpected Snapshot T4=0 patch counts: anr={anr_modes}, asf={asf_modes}, writes={len(seen_writes)}'
    )

    new_crc = zlib.crc32(data[:-4]) & 0xFFFFFFFF
    struct.pack_into('<I', data, len(data) - 4, new_crc)
    with open(file_path, 'wb') as f:
        f.write(data)


def blob_fixup_rawhdr_denoise_wide(ctx, file, file_path, *args, **kwargs):
    with open(file_path, 'r', newline='', encoding='utf-8') as f:
        data = f.read()

    old_mfnr = (
        '      traditional_mfnr_strength:\n'
        '        # nr_strength range[0,8] motion_ratio range[1.0, +]\n'
        '        iso0: [1.0,  1.2,  0.45, 1.0]\n'
        '        iso1: [1.8,  2.2,  0.83, 1.0]\n'
        '        iso2: [3.8,  4.2,  1.54, 1.0]'
    )
    new_mfnr = (
        '      traditional_mfnr_strength:\n'
        '        # nr_strength range[0,8] motion_ratio range[1.0, +]\n'
        '        iso0: [1.0,  1.2,  0.45, 1.0]\n'
        '        iso1: [1.8,  2.2,  0.83, 1.0]\n'
        '        iso2: [3.8,  4.2,  1.15, 1.0]'
    )
    old_addback = (
        '      detail_addback_weight:\n'
        '        # weight range[0,1]\n'
        '        iso0: [1.0,  1.2,  64,  128,  0.30,  0.30,  1.0,  1.0,  1.0,  1.0] \n'
        '        iso1: [1.8,  2.2,  64,  128,  0.28,  0.28,  1.0,  1.0,  1.0,  1.0] \n'
        '        iso2: [3.8,  4.2,  64,  128,  0.30,  0.30,  1.0,  1.0,  1.0,  1.0] \n'
        '        iso3: [7.6,  8.4,  64,  128,  0.30,  0.30,  1.0,  1.0,  1.0,  1.0] \n'
        '        iso4: [15,    17,  64,  128,  0.24,  0.24,  1.0,  1.0,  1.0,  1.0]  \n'
        '        iso5: [28,    36,  64,  128,  0.20,  0.20,  1.0,  1.0,  1.0,  1.0]   \n'
        '        iso6: [58,    70,  64,  128,  0.15,  0.15,  1.0,  1.0,  1.0,  1.0]  \n'
        '        iso7: [112,  144,  64,  128,  0.15,  0.15,  1.0,  1.0,  1.0,  1.0]  \n'
        '        iso8: [224,  256,  64,  128,  0.15,  0.15,  1.0,  1.0,  1.0,  1.0]'
    )
    new_addback = (
        '      detail_addback_weight:\n'
        '        # weight range[0,1]\n'
        '        iso0: [1.0,  1.2,  64,  128,  0.55,  0.55,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso1: [1.8,  2.2,  64,  128,  0.50,  0.50,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso2: [3.8,  4.2,  64,  128,  0.50,  0.50,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso3: [7.6,  8.4,  64,  128,  0.45,  0.45,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso4: [15,    17,  64,  128,  0.36,  0.36,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso5: [28,    36,  64,  128,  0.30,  0.30,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso6: [58,    70,  64,  128,  0.20,  0.20,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso7: [112,  144,  64,  128,  0.20,  0.20,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso8: [224,  256,  64,  128,  0.20,  0.20,  1.0,  1.0,  1.0,  1.0]'
    )
    assert data.count(old_mfnr) == 2, 'unexpected wide RawHDR MFNR table'
    assert data.count(old_addback) == 2, 'unexpected wide RawHDR addback table'
    assert data.count('portrait_wgt: 0.0\n') == 1, 'unexpected wide RawHDR portrait_wgt'
    data = data.replace(old_mfnr, new_mfnr)
    data = data.replace(old_addback, new_addback)
    data = data.replace('portrait_wgt: 0.0\n', 'portrait_wgt: 0.45\n')

    with open(file_path, 'w', newline='', encoding='utf-8') as f:
        f.write(data)


def blob_fixup_rawhdr_denoise_uw(ctx, file, file_path, *args, **kwargs):
    import re

    with open(file_path, 'r', newline='', encoding='utf-8') as f:
        data = f.read()

    new_face = (
        '    face_scene:\n'
        '      traditional_mfnr_strength:\n'
        '        # nr_strength range[0,8] motion_ratio range[1.0, +]\n'
        '        iso0: [1.0,  1.2,  1.25, 1.0]\n'
        '        iso1: [1.8,  2.2,  1.83, 1.0]\n'
        '        iso2: [3.8,  4.2,  2.0,  1.0]\n'
        '        iso3: [7.8,  8.2,  2.0,  1.0]\n'
        '        iso4: [15.8,16.2,  2.0,  1.0]\n'
        '        iso5: [31.9,  45,  2.0,  1.0]\n'
        '        iso6: [60,    70,  2.0,  1.0]\n'
        '        iso7: [120,  140,  2.0,  1.0]\n'
        '        iso8: [200,  256,  2.0,  1.0]\n'
        '      detail_addback_weight:\n'
        '        # weight range[0,1]\n'
        '        iso0: [1.0,  1.2,  64,  78,  0.40,  0.40,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso1: [1.8,  2.2,  64,  78,  0.40,  0.40,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso2: [3.8,  4.2,  64,  78,  0.38,  0.40,  1.0,  1.0,  0.9,  0.8]\n'
        '        iso3: [7.8,  8.2,  64,  84,  0.30,  0.35,  1.0,  1.0,  0.9,  0.8]\n'
        '        iso4: [15.8,16.2,  64,  84,  0.22,  0.28,  1.0,  1.0,  0.9,  0.8]\n'
        '        iso5: [31.9,  45,  64,  84,  0.15,  0.15,  1.0,  1.0,  0.9,  0.8]\n'
        '        iso6: [60,    70,  64,  128, 0.12,  0.12,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso7: [120,  140,  64,  128, 0.12,  0.12,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso8: [200,  256,  64,  128, 0.12,  0.12,  1.0,  1.0,  1.0,  1.0]'
    )
    data, n = re.subn(
        r'    face_scene:.*?(?=\n\s*\n\s*dump_luma_weight_map:)',
        new_face,
        data,
        flags=re.S,
    )
    assert n == 1, 'unexpected uw RawHDR face_scene block'
    assert data.count('portrait_wgt: 0.0\n') == 1, 'unexpected uw RawHDR portrait_wgt'
    data = data.replace('portrait_wgt: 0.0\n', 'portrait_wgt: 0.40\n')

    with open(file_path, 'w', newline='', encoding='utf-8') as f:
        f.write(data)


RAWHDR_MERGE_FIXUPS = (
    ('  uw_ai_denoise_totalgain_thresh: 4.0\n  wide_ai_denoise_totalgain_thresh: 5.0\n',
     '  uw_ai_denoise_totalgain_thresh: 8.0\n  wide_ai_denoise_totalgain_thresh: 12.0\n'),
    ('    non_portrait:\n      y_lut0:\n        left_node: 118\n        right_node: 118\n        sigma_left: 28\n        sigma_right: 28',
     '    non_portrait:\n      y_lut0:\n        left_node: 96\n        right_node: 96\n        sigma_left: 34\n        sigma_right: 34'),
    ('      y_lut3:\n        left_node: 138\n        right_node: 138\n        sigma_left: 40\n        sigma_right: 40',
     '      y_lut3:\n        left_node: 108\n        right_node: 108\n        sigma_left: 32\n        sigma_right: 32'),
    ('      mix_ev0: 1\n', '      mix_ev0: 0\n'),
    ('      lighten_by_midmap: true\n', '      lighten_by_midmap: false\n'),
)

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


# Rear Video Bokeh (portrait video) at 4K 30fps
VIDEO_BOKEH_4K_ENGINE_PATCHES = [
    # libvideoBokeh: accept 3840x2160 input instead of 2400x1350, skip the
    # full-res mask/background pre-blur passes and the CPU CoC pass, downscale
    # the background blur canvas to 960x540 for both 1080p and 4K, and blur
    # chroma with the same mask as luma
    # (the CPU gaussian only supports 3x3, 5x5 and 7x7, so blur levels 8 and 9
    # stay at 7x7 and only widen sigma)
    (0x83C0, '75400094', '1f2003d5'),
    (0x850C, '0125', '2801'),
    (0x850F, '54', '14'),
    (0x8520, 'e203271ee303271ee403271ee503271ee203152a201da94e', '8d0a40b9bf011e716d791f53abc18b1a8b5a00b9c0035fd6'),
    (0x8540, 'a08302d1ce0f0094a007766d', '608e40f9619640f9c0035fd6'),
    (0x89D8, 'ef3e0094', '1f2003d5'),
    (0x8A14, 'a0a302d1990e009460064fa9', '608640f9617e40f91f2003d5'),
    (0x8A4C, 'c7140094', '1f2003d5'),
    (0x8A61, '92', '8e'),
    (0x8FA1, '92', '8e'),
    (0x9290, '600652a9', 'acfcff97'),
    (0x9B05, 'f0', 'fc'),
    (0x9B34, 'a800', 'e800'),
    (0x9B39, 'f8e7', '08e8'),
    (0x9B75, 'd0', 'e0'),
    (0x9B85, 'e0', 'e8'),
    (0x9B90, '68', 'a8'),
    (0x9B95, 'e8', 'f4'),
    (0x9BA0, '68', 'e8'),
    (0x9BA5, 'f4e7', '00e8'),
    (0x9BB0, 'a800', 'e800'),
    (0x9BB5, '00', '0c'),
    (0x9BC0, '68', 'e8'),
    (0x9BC5, 'f8e7', '04e8'),
    (0x9EAD, '8125', '013c'),
    (0x9ECD, '7914', '2121'),
    (0x9F08, '8b5a00b9', '86f9ff97'),
    (0x1152F0, '30', '64'),
]
VIDEO_BOKEH_4K_NODE_PATCHES = [
    # rearvideo node: raise the 1920x1080 VideoBokeh/VideoSegment guards to
    # 3840x2160 and grow the segmentation and mask buffers to match
    (0x85DE, '89', '92'),
    (0x85E0, 'f907', 'd90f'),
    (0x8616, '89', '92'),
    (0x8618, 'fb07', 'db0f'),
    (0x8FAE, '89', '92'),
    (0x8FC0, 'e607', 'c60f'),
    (0xA2AE, '89', '84'),
    (0xA2B0, 'f607', 'b61f'),
    (0xA3AA, '89', '84'),
    (0xA3AC, 'ef07', 'af1f'),
    (0xB651, 'e110', 'c121'),
    (0xB666, '1e', '3c'),
    (0xB986, '89', '92'),
    (0xB988, 'e207', 'c20f'),
    (0xBC91, 'e110', 'c121'),
    (0xBCA6, '1e', '3c'),
    (0xBE59, 'e110', 'c121'),
    (0xBE6E, '1e', '3c'),
    (0xBF5E, '89', '84'),
    (0xBF60, 'e007', 'a01f'),
    (0xC4C6, '89', '92'),
    (0xC4CC, 'e207', 'c20f'),
]
VIDEO_BOKEH_4K_MASK_PATCHES = [
    # xiaomi.rearvideo.mask vendor tag maxSize 4147200 -> 8294400 (4K mask)
    (0x508DA9, '483f', '907e'),
]
