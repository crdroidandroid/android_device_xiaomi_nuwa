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
    # default (~75-87). Replace every AI denoise value with a lighter per-lens
    # curve so fine luminance grain and texture survive instead of being
    # smeared, and lift the ultrawide brightness which stock pulls negative.
    # 0xe36b8 clamps lAIDenoise to [0, 100] and linearly blends (100 - dn)/100
    # of the pre-AI raw back into the AI-denoised raw (no discrete threshold).
    import struct

    with open(file_path, 'rb') as f:
        data = bytearray(f.read())

    row_offsets = []
    off = 0
    while (off := data.find(struct.pack('<iIq', 2029, 200, 1), off)) != -1:
        o = off
        while struct.unpack_from('<i', data, o)[0] in (2029, 2030, 2031) and \
                struct.unpack_from('<q', data, o + 8)[0] == 1:
            row_offsets.append(o)
            o += 48
        off = o
    assert len(row_offsets) == 175, f'unexpected SuperNight table layout ({len(row_offsets)} rows)'

    for o in row_offsets:
        mode, iso, _, br = struct.unpack_from('<iIqi', data, o)
        dn = struct.unpack_from('<i', data, o + 44)[0]
        assert dn == -100 or 75 <= dn <= 90, 'already patched'
        if mode == 2029:  # wide / 2x
            dn_new = 33 if iso <= 6400 else (35 if iso <= 16000 else 38)
        elif mode == 2030:  # ultrawide
            dn_new = 36 if iso <= 5500 else 44
            br = 35
        else:  # mode == 2031, telephoto
            dn_new = 28 if iso <= 5500 else (30 if iso <= 16800 else 32)
        struct.pack_into('<i', data, o + 16, br)
        struct.pack_into('<i', data, o + 44, dn_new)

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
HDR_ON_AIASD_CAVE3 = 0x456C0
HDR_ON_AIASD_PATCHES = [
    # OnProcessRequest: when CapMode (xiaomi.hdr.hdrChecker.status at *x2 / *[sp+0x160]) is
    # 1 (HDR-ON), do not skip XMI_HDR_ParameterDetect on MIALGO_SD == 0, preserve
    # XMI_HDR_ParameterDetect's *pHDRTrigger instead of overwriting it with MIALGO_SD's
    # HDR trigger ([x20, #0x2ee8]), and do not let SuperNight (SNtrigger at [x20, #0x2ba0])
    # override forced HDR-ON with "HDR Result Conflicts ... Set Hdr Detect False!".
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
    (0x2B004, [0xB96BA283], [a64_b(0x2B004, HDR_ON_AIASD_CAVE3)]),
    (HDR_ON_AIASD_CAVE3, [0] * 6, [
        0xF940B3F8,                                            # ldr x24, [sp, #0x160]
        0xB940031B,                                            # ldr w27, [x24]
        0x7100077F,                                            # cmp w27, #1
        a64_cond(HDR_ON_AIASD_CAVE3 + 12, 0x2B064, 0x54000000),# b.eq 0x2b064
        0xB96BA283,                                            # ldr w3, [x20, #0x2ba0]
        a64_b(HDR_ON_AIASD_CAVE3 + 20, 0x2B008),               # b 0x2b008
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
A64_BL = 0x94000000
# NCS sensor leak on a failed CamX::open().
# open() registers the NCS sensors (gyro etc., refcounted, a heartbeat thread
# per QSEE connection), the NCS light sensor and the shake-sensor "camera
# open" count before ProcessCameraOpen / HALDevice::Create. Both failures
# exit through 0x6f6570 without any of the teardown close() does, so the
# gyro keeps streaming from the ADSP (ISPHVX "CheckHeartbeat Gyro Timeout",
# ~200 glink IRQs/s, +15-20 mA suspended) and lens protection believes a
# camera is still open, until the provider restarts. Seen when Lens evicted
# the camera app mid-open (cameraserver logs a DISCONNECT with no CONNECT).
# The cave mirrors close() exactly: w21 == 0 only on the non-VT path that
# registered; the camera id comes from open()'s [sp, #0x18] mapped through
# the same HAL3Module hook; every callee is refcounted.
CAMX_OPEN_FAIL_CAVE = 0x17C50A0
CAMX_OPEN_FAIL_EXEC_END = 0x17C5200  # executable PT_LOAD grows over zero padding
CAMX_OPEN_FAIL_PATCHES = [
    (0x6F6570, [a64_b(0x6F6570, 0x6F66C8)], [a64_b(0x6F6570, CAMX_OPEN_FAIL_CAVE)]),
    (CAMX_OPEN_FAIL_CAVE, [0] * 44, [
        0x35000575,                                                     # cbnz w21, .+0xac
        0xA9BA7BFD,                                                     # stp x29, x30, [sp, #-0x60]!
        0xA90153F3,                                                     # stp x19, x20, [sp, #0x10]
        0x910003FD,                                                     # mov x29, sp
        a64_b(CAMX_OPEN_FAIL_CAVE + 0x10, 0x70ac90, A64_BL),            # bl CamX::HAL3Module::GetInstance()
        0xF9412C08,                                                     # ldr x8, [x0, #0x258]
        0xB9407BE0,                                                     # ldr w0, [sp, #0x78]
        0x2A1F03E1,                                                     # mov w1, wzr
        0xD63F0100,                                                     # blr x8
        0x2A0003F3,                                                     # mov w19, w0
        0xA9027FFF,                                                     # stp xzr, xzr, [sp, #0x20]
        0xA9037FFF,                                                     # stp xzr, xzr, [sp, #0x30]
        0xA9047FFF,                                                     # stp xzr, xzr, [sp, #0x40]
        a64_b(CAMX_OPEN_FAIL_CAVE + 0x34, 0x70ac90, A64_BL),            # bl CamX::HAL3Module::GetInstance()
        0xF9410C08,                                                     # ldr x8, [x0, #0x218]
        0x910083E1,                                                     # add x1, sp, #0x20
        0x2A1303E0,                                                     # mov w0, w19
        0xD63F0100,                                                     # blr x8
        0x35000100,                                                     # cbnz w0, .+0x20
        0xB94023F4,                                                     # ldr w20, [sp, #0x20]
        a64_b(CAMX_OPEN_FAIL_CAVE + 0x50, 0x15800e0, A64_BL),           # bl CamX::HwInterface::GetInstance()
        0x7100069F,                                                     # cmp w20, #0x1
        0x54000061,                                                     # b.ne .+0xc
        a64_b(CAMX_OPEN_FAIL_CAVE + 0x5c, 0x1587400, A64_BL),           # bl HwInterface::UnRegisterNCSFrontLightSensor()
        0x14000002,                                                     # b .+0x8
        a64_b(CAMX_OPEN_FAIL_CAVE + 0x64, 0x15877c0, A64_BL),           # bl HwInterface::UnRegisterNCSBackLightSensor()
        a64_b(CAMX_OPEN_FAIL_CAVE + 0x68, 0x15800e0, A64_BL),           # bl CamX::HwInterface::GetInstance()
        0x2A1303E1,                                                     # mov w1, w19
        a64_b(CAMX_OPEN_FAIL_CAVE + 0x70, 0x1587b80, A64_BL),           # bl HwInterface::UnregisterNCSSensors(id)
        a64_b(CAMX_OPEN_FAIL_CAVE + 0x74, 0x15800e0, A64_BL),           # bl CamX::HwInterface::GetInstance()
        0xF940040F,                                                     # ldr x15, [x0, #0x8]
        0xF94009F0,                                                     # ldr x16, [x15, #0x10]
        0x3940DA11,                                                     # ldrb w17, [x16, #0x36]
        0x79406A03,                                                     # ldrh w3, [x16, #0x34]
        0xB9403201,                                                     # ldr w1, [x16, #0x30]
        0x33101E23,                                                     # bfi w3, w17, #16, #8
        0xB3605C61,                                                     # bfi x1, x3, #32, #24
        0xB6380081,                                                     # tbz x1, #0x27, .+0x10
        a64_b(CAMX_OPEN_FAIL_CAVE + 0x98, 0x154bea0, A64_BL),           # bl CamX::ShakeSensor::GetInstance()
        0x52800021,                                                     # mov w1, #0x1
        a64_b(CAMX_OPEN_FAIL_CAVE + 0xa0, 0x154d050, A64_BL),           # bl ShakeSensor::SetEnabeleStatus(1)
        0xA94153F3,                                                     # ldp x19, x20, [sp, #0x10]
        0xA8C67BFD,                                                     # ldp x29, x30, [sp], #0x60
        a64_b(CAMX_OPEN_FAIL_CAVE + 0xac, 0x6f66c8),                    # b 0x6f66c8 (original target)
    ]),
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

    def build_variant(anr_map, asf_high_dsts, asf_high_src, asf_tail_src, anr_copy_len=8544):
        out = bytearray(orig_data)
        anr_modes = 0
        asf_modes = 0
        seen_writes = set()
        for rec in recs:
            if rec[1] == 'anr14_ipe_v2' and is_snap_t4_0(rec[4]):
                regs = collect_regions(rec)
                assert len(regs) == 11, f'unexpected ANR14 region count {len(regs)}'
                orig = [orig_data[o:o + s] for o, s in regs]
                assert orig[6] != orig[4], 'front Chromatix already patched'
                for dst_b, src_b in anr_map:
                    do, ds = regs[dst_b]
                    assert ds == len(orig[src_b]) == 8544
                    out[do:do + anr_copy_len] = orig[src_b][:anr_copy_len]
                    seen_writes.add(('anr14', do))
                anr_modes += 1
            elif rec[1] == 'asf35_ipe_v2' and is_snap_t4_0(rec[4]):
                regs = collect_regions(rec)
                assert len(regs) == 17, f'unexpected ASF35 region count {len(regs)}'
                orig = [orig_data[o:o + s] for o, s in regs]
                for dst_b in asf_high_dsts:
                    do, ds = regs[dst_b]
                    assert ds == len(orig[asf_high_src]) == 4360
                    out[do:do + ds] = orig[asf_high_src]
                    seen_writes.add(('asf35', do))
                for dst_b in range(15, len(regs)):
                    do, ds = regs[dst_b]
                    assert ds == len(orig[asf_tail_src]) == 4360
                    out[do:do + ds] = orig[asf_tail_src]
                    seen_writes.add(('asf35', do))
                asf_modes += 1

        expected_writes = len(anr_map) + len(asf_high_dsts) + 2
        assert anr_modes == 4 and asf_modes == 4 and len(seen_writes) >= 8, (
            f'unexpected Snapshot T4=0 patch counts: anr={anr_modes}, asf={asf_modes}, writes={len(seen_writes)} (exp~{expected_writes})'
        )
        new_crc = zlib.crc32(out[:-4]) & 0xFFFFFFFF
        struct.pack_into('<I', out, len(out) - 4, new_crc)
        return out

    # Balanced (default): ISO 800/1600/2350 ANR14 + ISO 1600 ASF35 for ISO >= 2350
    balanced = build_variant(
        ((6, 4), (7, 5), (8, 5), (9, 5), (10, 6)),
        asf_high_dsts=(6, 7, 8),
        asf_high_src=5,
        asf_tail_src=14,
    )
    with open(file_path, 'wb') as f:
        f.write(balanced)

    # Crisp (opt-in via MiuiCamera Settings toggle): copy only Pass 0 (full-res
    # fine detail, 2136 bytes) from ISO 400/800/1600 ANR14 while keeping stock
    # Pass 1-3 (medium/coarse shadow & wall denoise, 6408 bytes) intact, paired
    # with ISO 800 ASF35 across dim indoor (bin 5) and pitch-dark (bins 6..10).
    crisp = build_variant(
        ((5, 3), (6, 3), (7, 4), (8, 4), (9, 4), (10, 5)),
        asf_high_dsts=(5, 6, 7, 8),
        asf_high_src=4,
        asf_tail_src=13,
        anr_copy_len=2136,
    )
    crisp_path = file_path.replace('.bin', '_crisp.bin')
    assert crisp_path != file_path
    with open(crisp_path, 'wb') as f:
        f.write(crisp)


def blob_fixup_wide_chromatix_ev(ctx, file, file_path, *args, **kwargs):
    """Balance IMX989 wide daylight/indoor AEC FrameSA luma targets.

    Stock Xiaomi tuning sets IMX989 daylight FrameSA linear luma targets to
    54-57 (21.2%-22.4% reflectance, ~+0.25 to +0.32 EV above standard 18%
    linear middle grey = 45.9) and indoor targets to 45-52, which lifts
    shadows and washes out Video and indoor Photo exposure.

    Scale bright FrameSA trigger2Data curves (lux 0 target >= 50.0) by 0.80x
    for lux_start <= 350, bringing daylight targets to 43.2-45.6 (18% grey)
    and indoor targets to 36.0-41.6 while leaving already-darker profiles
    (< 50.0, e.g. Leica Authentic) and low-light/night bins (lux > 350)
    untouched.
    """
    import struct
    import zlib

    with open(file_path, 'rb') as f:
        data = bytearray(f.read())

    orig_crc = struct.unpack_from('<I', data, len(data) - 4)[0]
    calc_crc = zlib.crc32(data[:-4]) & 0xFFFFFFFF
    assert orig_crc == calc_crc, (
        f'wide chromatix CRC mismatch before patch: '
        f'stored=0x{orig_crc:08x} calc=0x{calc_crc:08x}'
    )

    secs = {}
    for i in range(3):
        sid, off, sz = struct.unpack_from('<III', data, 0xA8 + i * 12)
        secs[sid] = (off, sz)
    sec0_off, sec0_sz = secs[0]
    sec1_off, _ = secs[1]
    n_rec = (sec0_sz - 4) // 60

    recs = []
    for i in range(n_rec):
        ro = sec0_off + 4 + i * 60
        name = data[ro:ro + 32].split(b'\x00', 1)[0].decode('ascii', 'ignore')
        vals = struct.unpack_from('<IIIIiii', data, ro + 32)
        recs.append((i, name, vals[3], vals[4]))

    frame_sas = [
        r for r in recs
        if r[1] == 'description'
        and data[sec1_off + r[2]:sec1_off + r[2] + 8] == b'FrameSA\x00'
    ]
    assert len(frame_sas) == 49, f'unexpected FrameSA count {len(frame_sas)}'

    seen = set()
    patched = 0
    skipped = 0
    for fs in frame_sas:
        for j in range(fs[0], min(len(recs), fs[0] + 20)):
            r = recs[j]
            if r[1] == 'trigger2Data' and r[3] >= 64 and r[2] not in seen:
                seen.add(r[2])
                nq = r[3] // 16
                first_q = struct.unpack_from('<4f', data, sec1_off + r[2])
                if first_q[2] < 50.0:
                    skipped += 1
                    continue
                for q in range(nq):
                    off = sec1_off + r[2] + q * 16
                    a, b, c, d_val = struct.unpack_from('<4f', data, off)
                    if a <= 350.0 and c > 10.0:
                        struct.pack_into(
                            '<4f', data, off,
                            a, b, round(c * 0.80, 1), round(d_val * 0.80, 1),
                        )
                patched += 1

    assert len(seen) == 19 and patched == 15 and skipped == 4, (
        f'unexpected FrameSA patch counts: unique={len(seen)}, '
        f'patched={patched}, skipped={skipped}'
    )

    # Smooth AWB temporal convergence (tmpConvV1):
    # Stock Xiaomi tuning sets Video normalConvSpeed (offset +32 in 36-byte
    # tmpConvV1 record) to 0.30 (2x Photo's 0.15), causing abrupt AWB snaps
    # in ~6 frames (~0.1-0.2s) in mixed lighting. Lower Video to 0.08 and
    # Photo/Base to 0.10 while keeping startup fastConvSpeed (0.60 for first
    # 30 frames) intact so camera launch still locks WB immediately.
    tmp_convs = [r for r in recs if r[1] == 'tmpConvV1']
    assert len(tmp_convs) == 7, f'unexpected tmpConvV1 count {len(tmp_convs)}'
    seen_tmp = set()
    patched_photo_awb = 0
    patched_video_awb = 0
    for r in tmp_convs:
        off, sz = r[2], r[3]
        assert sz == 36, f'unexpected tmpConvV1 size {sz}'
        if off in seen_tmp:
            continue
        seen_tmp.add(off)
        fast_spd, fast_cnt, norm_spd = struct.unpack_from(
            '<fIf', data, sec1_off + off + 24,
        )
        assert abs(fast_spd - 0.60) < 1e-4 and fast_cnt == 30, (
            f'unexpected tmpConvV1 header: fast={fast_spd}, cnt={fast_cnt}'
        )
        if abs(norm_spd - 0.15) < 1e-4:
            struct.pack_into('<f', data, sec1_off + off + 32, 0.10)
            patched_photo_awb += 1
        elif abs(norm_spd - 0.30) < 1e-4:
            struct.pack_into('<f', data, sec1_off + off + 32, 0.08)
            patched_video_awb += 1
        else:
            raise AssertionError(f'unexpected tmpConvV1 normalConvSpeed {norm_spd}')
    assert patched_photo_awb == 1 and patched_video_awb == 1, (
        f'unexpected tmpConvV1 patch counts: photo={patched_photo_awb}, '
        f'video={patched_video_awb}'
    )

    new_crc = zlib.crc32(data[:-4]) & 0xFFFFFFFF
    struct.pack_into('<I', data, len(data) - 4, new_crc)
    with open(file_path, 'wb') as f:
        f.write(data)


def blob_fixup_wide_video_ev(ctx, file, file_path, *args, **kwargs):
    """Lower IMX989 wide video AEC FrameSA luma targets by 0.25 EV.

    Video runs on sensor mode 7 (4K/1080p at 60fps) and sensor mode 2 with
    the Video usecase (4K/1080p at 30fps). Mode 7's own FrameSA curves keep
    targets of 41.6-45.6 up to lux index 320 and 28-32 at 360-390, where
    photo uses 30.4-41.6 and 10-13, so dim indoor video is ~1.3 EV brighter
    than photo and needs manual EV compensation.

    Scale the targets of every video FrameSA curve by 0.84 (-0.25 EV) for
    lux_start <= 400, leaving the very low light bins (>= 440) untouched.
    Several of these curves are shared with photo sets (the generator
    de-duplicates identical data), so the video sets get private copies
    appended to the data pool and photo stays byte-identical.

    Must run after blob_fixup_wide_chromatix_ev.
    """
    import bisect
    import struct
    import zlib

    with open(file_path, 'rb') as f:
        data = bytearray(f.read())
    assert struct.unpack_from('<I', data, len(data) - 4)[0] == \
        zlib.crc32(data[:-4]) & 0xFFFFFFFF, 'wide chromatix CRC mismatch'

    ent = struct.Struct('<I32s2IiIII')  # id, name, kind, a, tag, off, size, owner
    dir_off, n_sec = struct.unpack_from('<II', data, 0xA0)
    secs = {}
    for i in range(n_sec):
        t, o, sz = struct.unpack_from('<III', data, dir_off + 12 * i)
        secs.setdefault(t, (o, sz))
    tab_off, tab_sz = secs[0]
    pool_off, pool_sz = secs[1]
    node_off, node_sz = secs[2]

    entries = []
    for i in range(tab_sz // 60):
        e = list(ent.unpack_from(data, tab_off + 60 * i))
        e[1] = e[1].split(b'\0', 1)[0].decode('latin1')
        entries.append(e)
    by_id = {e[0]: i for i, e in enumerate(entries)}
    get = lambda e: bytes(data[pool_off + e[5]:pool_off + e[5] + e[6]])

    # Mode tree: 20 byte nodes (node, type | sub << 16, value, parent, -1);
    # type 1 = Sensor (sub = sensor mode), 2 = Usecase (sub 2 = Video).
    nodes = {}
    for i in range(node_sz // 20):
        n = struct.unpack_from('<5i', data, node_off + 20 * i)
        nodes[n[0]] = n

    def mode_path(tag):
        out, seen = [], set()
        while tag not in seen:
            seen.add(tag)
            n = nodes[tag]
            out.append((n[1] & 0xFFFF, n[1] >> 16))
            if n[3] == tag:
                break
            tag = n[3]
        return out

    # Module tops point (last word of their data) at the first entry of their
    # subtree; a FrameSA description belongs to the closest preceding start.
    starts = []
    for e in entries:
        if e[2] != 0 and e[6] >= 4:
            first = struct.unpack_from('<I', get(e), e[6] // 4 * 4 - 4)[0]
            if first in by_id:
                starts.append((by_id[first], e))
    starts.sort(key=lambda s: s[0])
    keys = [s[0] for s in starts]

    extra = bytearray()
    patched = {}
    for idx, e in enumerate(entries):
        if e[1] != 'description' or not get(e).startswith(b'FrameSA\0'):
            continue
        top = starts[bisect.bisect_right(keys, idx) - 1][1]
        path = mode_path(top[4])
        sensor = next((sub for ty, sub in path if ty == 1), None)
        usecases = [sub for ty, sub in path if ty == 2]
        if not (sensor == 7 or (sensor == 2 and 2 in usecases)):
            continue
        r = next(entries[j] for j in range(idx, idx + 20)
                 if entries[j][1] == 'trigger2Data' and entries[j][6] >= 64)
        v = list(struct.unpack('<%df' % (r[6] // 4), get(r)))
        for q in range(0, len(v), 4):
            if v[q] <= 400.0 and v[q + 2] > 5.0:
                v[q + 2] = round(v[q + 2] * 0.84, 1)
                v[q + 3] = round(v[q + 3] * 0.84, 1)
        r[5], r[7] = pool_sz + len(extra), r[0]
        extra += struct.pack('<%df' % len(v), *v)
        patched[(sensor, top[4])] = v[2]
    assert len(patched) == 10 and \
        sorted(round(t, 1) for t in patched.values()) == \
        [34.9, 34.9, 37.6, 37.6, 37.6, 38.3, 38.3, 38.3, 38.3, 47.0], (
            f'unexpected video FrameSA set {sorted(patched.items())}'
        )

    for i, e in enumerate(entries):
        ent.pack_into(data, tab_off + 60 * i, e[0], e[1].encode('latin1'), *e[2:])
    p_end = pool_off + pool_sz
    out = data[:p_end] + extra + data[p_end:]
    for i in range(n_sec):
        t, o, sz = struct.unpack_from('<III', out, dir_off + 12 * i)
        if t == 1:
            sz += len(extra)
        elif o >= p_end:
            o += len(extra)
        struct.pack_into('<III', out, dir_off + 12 * i, t, o, sz)
    struct.pack_into('<I', out, 0x1C, len(out) - 4)
    struct.pack_into('<I', out, len(out) - 4, zlib.crc32(out[:-4]) & 0xFFFFFFFF)
    with open(file_path, 'wb') as f:
        f.write(out)


def blob_fixup_wide_video_awb(ctx, file, file_path, *args, **kwargs):
    """Give IMX989 wide video its slow AWB temporal convergence.

    Video records on sensor mode 7 (60fps) and sensor mode 2 with the Video
    usecase (30fps). Neither mode has a tmpConvV1 set of its own, so both
    fall back to the default set (normalConvSpeed 0.10) shared with photo;
    the slower 0.08 sets live on sensor modes 13-18, which video never uses.

    Those six sets share a single data blob. Re-parent the sensor mode 17
    and 18 sets to the stats nodes of sensor mode 7 and of sensor mode 2's
    Video usecase; modes 17 and 18 then use the default set like the other
    photo modes.

    Must run after blob_fixup_wide_chromatix_ev (which sets the 0.08).
    """
    import struct
    import zlib

    with open(file_path, 'rb') as f:
        data = bytearray(f.read())
    assert struct.unpack_from('<I', data, len(data) - 4)[0] == \
        zlib.crc32(data[:-4]) & 0xFFFFFFFF, 'wide chromatix CRC mismatch'

    dir_off, n_sec = struct.unpack_from('<II', data, 0xA0)
    secs = {}
    for i in range(n_sec):
        t, o, sz = struct.unpack_from('<III', data, dir_off + 12 * i)
        secs.setdefault(t, (o, sz))
    tab_off, tab_sz = secs[0]
    pool_off = secs[1][0]
    node_off, node_sz = secs[2]

    nodes = {}
    for i in range(node_sz // 20):
        n = struct.unpack_from('<5i', data, node_off + 20 * i)
        nodes[n[0]] = n

    def mode_path(tag):
        out = []
        while True:
            n = nodes[tag]
            out.append((n[1] & 0xFFFF, n[1] >> 16, n[2]))
            if n[3] == tag:
                return out[::-1]
            tag = n[3]

    # (type, sub, value): type 0 Default, 1 Sensor, 2 Usecase; value 6 = stats
    # Keep target tags ascending (16908 < 21966) so section 0 stays tag-sorted.
    move = {15072: 16908, 15594: 21966}
    assert mode_path(15072) == [(0, 0, 0), (1, 17, 0), (1, 17, 6)]
    assert mode_path(15594) == [(0, 0, 0), (1, 18, 0), (1, 18, 6)]
    assert mode_path(16908) == [(0, 0, 0), (1, 2, 0), (2, 2, 0), (2, 2, 6)]
    assert mode_path(21966) == [(0, 0, 0), (1, 7, 0), (1, 7, 6)]

    moved = 0
    for i in range(tab_sz // 60):
        fo = tab_off + 60 * i
        name = data[fo + 4:fo + 36].split(b'\0', 1)[0]
        kind, _, tag, off, size = struct.unpack_from('<IIiII', data, fo + 36)
        if kind == 0 or name != b'tmpConvV1':
            continue
        assert tag not in move.values(), 'video tmpConvV1 already present'
        if tag in move:
            speed = struct.unpack_from('<f', data, pool_off + off + 32)[0]
            assert size == 36 and abs(speed - 0.08) < 1e-4, (
                f'unexpected tmpConvV1 at tag {tag}: size={size} speed={speed}'
            )
            struct.pack_into('<i', data, fo + 44, move[tag])
            moved += 1
    assert moved == 2, f'unexpected tmpConvV1 move count {moved}'

    struct.pack_into('<I', data, len(data) - 4, zlib.crc32(data[:-4]) & 0xFFFFFFFF)
    with open(file_path, 'wb') as f:
        f.write(data)


def _se_shadow_gamma(file_path, lift, knee, feature1, expect_trees, lux_min=280.0):
    """Lift the shadow toe of the auto-night (SE) gamma.

    SE output (ArcSoft SLL raw merge, then IdealRaw2Yuv) is tone mapped by
    the gamma15_ipe_v2 trees under Usecase 1 / Feature2 52. Their dim-light
    curves crush the bottom of the range: on a tripod, 13-18% of a lamp-lit
    shelf ends up below 12/255 against ~7% on the regular capture of the
    same scene. Remap every leaf of those trees from lux index lux_min up
    through M(y) = y + lift * (y/knee) * exp(1 - y/knee) (8-bit units), a
    smooth toe that peaks at y = knee and fades out before the midtones.
    Changed regions get private copies in the data pool.
    """
    import math
    import struct
    import zlib

    with open(file_path, 'rb') as f:
        data = bytearray(f.read())
    assert struct.unpack_from('<I', data, len(data) - 4)[0] == \
        zlib.crc32(data[:-4]) & 0xFFFFFFFF, 'chromatix CRC mismatch'
    assert lift / knee < math.e, 'non-monotonic lift'

    ent = struct.Struct('<I32s2IiIII')
    dir_off, n_sec = struct.unpack_from('<II', data, 0xA0)
    secs = {}
    for i in range(n_sec):
        t, o, sz = struct.unpack_from('<III', data, dir_off + 12 * i)
        secs.setdefault(t, (o, sz))
    tab_off, tab_sz = secs[0]
    pool_off, pool_sz = secs[1]
    node_off, node_sz = secs[2]
    entries = []
    for i in range(tab_sz // 60):
        e = list(ent.unpack_from(data, tab_off + 60 * i))
        e[1] = e[1].split(b'\0', 1)[0].decode('latin1')
        entries.append(e)
    by_id = {e[0]: e for e in entries}
    get = lambda e: bytes(data[pool_off + e[5]:pool_off + e[5] + e[6]])
    nodes = {}
    for i in range(node_sz // 20):
        n = struct.unpack_from('<5i', data, node_off + 20 * i)
        nodes[n[0]] = n

    def mode(tag):
        out, seen = {}, set()
        while tag not in seen:
            seen.add(tag)
            n = nodes[tag]
            if n[1] & 0xFFFF:
                out.setdefault(n[1] & 0xFFFF, n[1] >> 16)
            if n[3] == tag:
                break
            tag = n[3]
        return out

    def leaves(top):
        w = struct.unpack('<%dI' % (top[6] // 4), get(top))
        cvs = next(struct.unpack('<%di' % (by_id[x][6] // 4), get(by_id[x]))
                   for x in w if x in by_id and by_id[x][1] == 'control_var_type')
        out = []

        def walk(tid, path):
            d = get(by_id[tid])
            n = len(d) // 4
            iv = struct.unpack('<%di' % n, d)
            fv = struct.unpack('<%df' % n, d)
            for k in range(0, n, 6):
                p = path + ((fv[k], fv[k + 1]),)
                if iv[k + 4] == 1:
                    out.append((p, by_id[iv[k + 5]]))
                else:
                    walk(iv[k + 3], p)
        walk(w[-1], ())
        return cvs.index(0), out

    def M(v):  # v in 0..1023
        y = v / 4.0
        return min(1023.0, 4.0 * (y + lift * (y / knee) * math.exp(1.0 - y / knee)))

    extra = bytearray()
    blobs = {}
    trees, changed, picked = 0, 0, []
    for top in entries:
        if top[2] == 0 or top[1] != 'gamma15_ipe_v2':
            continue
        m = mode(top[4])
        # mode types: 1 sensor, 2 usecase, 3 feature1, 4 feature2, 5 scene
        if m.get(2) != 1 or m.get(4) != 52 or m.get(3) not in feature1:
            continue
        lux_lvl, lv = leaves(top)
        hit = False
        for path, reg in lv:
            if path[lux_lvl][0] < lux_min:
                continue
            old = get(reg)
            assert len(old) == 771 * 4, 'unexpected gamma15 size'
            v = struct.unpack('<771f', old)
            assert v[0] == 0.0 and abs(v[256] - 1023.0) < 1.0, 'unexpected gamma'
            new = struct.pack('<771f', *[round(M(x), 3) for x in v])
            if new not in blobs:
                blobs[new] = pool_sz + len(extra)
                extra += new
            reg[5], reg[7] = blobs[new], reg[0]
            changed += 1
            hit = True
        if hit:
            trees += 1
            picked.append(m)
    assert changed > 0, 'no SE gamma leaves found'
    if expect_trees is not None:
        assert trees == expect_trees, f'unexpected SE gamma trees: {trees} {picked}'

    for i, e in enumerate(entries):
        ent.pack_into(data, tab_off + 60 * i, e[0], e[1].encode('latin1'), *e[2:])
    p_end = pool_off + pool_sz
    out = data[:p_end] + extra + data[p_end:]
    for i in range(n_sec):
        t, o, sz = struct.unpack_from('<III', out, dir_off + 12 * i)
        if t == 1:
            sz += len(extra)
        elif o >= p_end:
            o += len(extra)
        struct.pack_into('<III', out, dir_off + 12 * i, t, o, sz)
    struct.pack_into('<I', out, 0x1C, len(out) - 4)
    struct.pack_into('<I', out, len(out) - 4, zlib.crc32(out[:-4]) & 0xFFFFFFFF)
    with open(file_path, 'wb') as f:
        f.write(out)


def blob_fixup_tele_se_gamma(ctx, file, file_path, *args, **kwargs):
    _se_shadow_gamma(file_path, 12, 30, (36,), 4)


def blob_fixup_wide_se_gamma(ctx, file, file_path, *args, **kwargs):
    # No sensor mode 1 SE tree on the wide: SE falls back to the generic
    # raw-reprocess trees (Feature1 0), which RAW-HDR also reads; its output
    # was verified unchanged.
    _se_shadow_gamma(file_path, 4, 22, (0, 36), 8)


def blob_fixup_ultra_se_gamma(ctx, file, file_path, *args, **kwargs):
    _se_shadow_gamma(file_path, 8, 12, (36,), 3)


def _patch_rawhdr_denoise_yaml(
    file_path, new_no_face, new_face, new_t_wgt, old_sharp, new_sharp,
    portrait_wgt,
):
    """Apply detail-preserving RawHDR MFNR, addback, and sharpen tuning."""
    import re

    with open(file_path, 'r', newline='', encoding='utf-8') as f:
        data = f.read()

    data, n = re.subn(
        r'    no_face_scene:.*?(?=\n\s*\n\s*face_scene:)',
        new_no_face,
        data,
        flags=re.S,
    )
    assert n == 1, f'unexpected RawHDR no_face_scene block in {file_path}'

    data, n = re.subn(
        r'    face_scene:.*?(?=\n\s*\n\s*dump_luma_weight_map:)',
        new_face,
        data,
        flags=re.S,
    )
    assert n == 1, f'unexpected RawHDR face_scene block in {file_path}'

    old_t_wgt = (
        '      t_wgt: \n'
        '      [0.0,  0.0,  0.07, 0.2,\n'
        '      0.4,  0.6,  0.8,  1.0,'
    )
    assert data.count(old_t_wgt) == 1, f'unexpected RawHDR t_wgt in {file_path}'
    assert data.count(old_sharp) == 1, f'unexpected RawHDR sharpen params in {file_path}'
    assert data.count('portrait_wgt: 0.0\n') == 1, f'unexpected RawHDR portrait_wgt in {file_path}'
    data = data.replace(old_t_wgt, new_t_wgt)
    data = data.replace(old_sharp, new_sharp)
    data = data.replace('portrait_wgt: 0.0\n', f'portrait_wgt: {portrait_wgt}\n')

    with open(file_path, 'w', newline='', encoding='utf-8') as f:
        f.write(data)


def blob_fixup_rawhdr_denoise_wide(ctx, file, file_path, *args, **kwargs):
    new_no_face = (
        '    no_face_scene:\n'
        '      traditional_mfnr_strength:\n'
        '        # nr_strength range[0,8] motion_ratio range[1.0, +]\n'
        '        iso0: [1.0,  1.2,  0.45, 1.0]\n'
        '        iso1: [1.8,  2.2,  0.83, 1.0]\n'
        '        iso2: [3.8,  4.2,  1.15, 1.0]\n'
        '        iso3: [7.6,  8.4,  1.15, 1.0]\n'
        '        iso4: [15,    17,  1.18, 1.0]\n'
        '        iso5: [28,    36,  1.18, 1.0]\n'
        '        iso6: [58,    70,  1.18, 1.0]\n'
        '        iso7: [112,  144,  1.18, 1.0]\n'
        '        iso8: [224,  256,  1.18, 1.0]\n'
        '      detail_addback_weight:\n'
        '        # weight range[0,1]\n'
        '        iso0: [1.0,  1.2,  64,  128,  0.55,  0.55,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso1: [1.8,  2.2,  64,  128,  0.50,  0.50,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso2: [3.8,  4.2,  64,  128,  0.50,  0.50,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso3: [7.6,  8.4,  64,  128,  0.50,  0.50,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso4: [15,    17,  64,  128,  0.45,  0.45,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso5: [28,    36,  64,  128,  0.42,  0.42,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso6: [58,    70,  64,  128,  0.38,  0.38,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso7: [112,  144,  64,  128,  0.38,  0.38,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso8: [224,  256,  64,  128,  0.38,  0.38,  1.0,  1.0,  1.0,  1.0]'
    )
    new_face = (
        '    face_scene:\n'
        '      traditional_mfnr_strength:\n'
        '        # nr_strength range[0,8] motion_ratio range[1.0, +]\n'
        '        iso0: [1.0,  1.2,  0.45, 1.0]\n'
        '        iso1: [1.8,  2.2,  0.83, 1.0]\n'
        '        iso2: [3.8,  4.2,  1.15, 1.0]\n'
        '        iso3: [7.6,  8.4,  1.54, 1.0]\n'
        '        iso4: [15,    17,  1.54, 1.0]\n'
        '        iso5: [28,    36,  1.54, 1.0]\n'
        '        iso6: [58,    70,  1.54, 1.0]\n'
        '        iso7: [112,  144,  1.54, 1.0]\n'
        '        iso8: [224,  256,  1.54, 1.0]\n'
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
    old_sharp = (
        '      amount_edge: 1.0\n'
        '      amount_detail: 1.0\n'
        '      E_control_min: 0.1\n'
        '      oshoot: 0.8\n'
    )
    new_sharp = (
        '      amount_edge: 1.0\n'
        '      amount_detail: 1.10\n'
        '      E_control_min: 0.1\n'
        '      oshoot: 0.8\n'
    )
    new_t_wgt = (
        '      t_wgt: \n'
        '      [0.0,  0.0,  0.02, 0.12,\n'
        '      0.35, 0.60, 0.85, 1.0,'
    )
    _patch_rawhdr_denoise_yaml(
        file_path, new_no_face, new_face, new_t_wgt, old_sharp, new_sharp,
        '0.45',
    )


def blob_fixup_rawhdr_denoise_uw(ctx, file, file_path, *args, **kwargs):
    new_no_face = (
        '    no_face_scene:\n'
        '      traditional_mfnr_strength:\n'
        '        # nr_strength range[0,8] motion_ratio range[1.0, +]\n'
        '        iso0: [1.0,  1.2,  0.80, 1.0]\n'
        '        iso1: [1.8,  2.2,  1.15, 1.0]\n'
        '        iso2: [3.8,  4.2,  1.15, 1.0]\n'
        '        iso3: [7.8,  8.2,  1.20, 1.0]\n'
        '        iso4: [15.8,16.2,  1.28, 1.0]\n'
        '        iso5: [31.9,  45,  1.32, 1.0]\n'
        '        iso6: [60,    70,  1.40, 1.0]\n'
        '        iso7: [120,  140,  1.40, 1.0]\n'
        '        iso8: [200,  256,  1.40, 1.0]\n'
        '      detail_addback_weight:\n'
        '        # weight range[0,1]\n'
        '        iso0: [1.0,  1.2,  64,  128,  0.75,  0.75,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso1: [1.8,  2.2,  64,  128,  0.65,  0.65,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso2: [3.8,  4.2,  64,  90,   0.62,  0.62,  1.0,  0.95, 0.9,  0.9]\n'
        '        iso3: [7.8,  8.2,  64,  96,   0.58,  0.58,  1.0,  0.95, 0.9,  0.9]\n'
        '        iso4: [15.8,16.2,  64,  104,  0.52,  0.52,  1.0,  0.95, 0.9,  0.9]\n'
        '        iso5: [31.9,  45,  64,  112,  0.45,  0.45,  1.0,  0.95, 0.9,  0.9]\n'
        '        iso6: [60,    70,  64,  128,  0.30,  0.30,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso7: [120,  140,  64,  128,  0.30,  0.30,  1.0,  1.0,  1.0,  1.0]\n'
        '        iso8: [200,  256,  64,  128,  0.30,  0.30,  1.0,  1.0,  1.0,  1.0]'
    )
    new_face = (
        '    face_scene:\n'
        '      traditional_mfnr_strength:\n'
        '        # nr_strength range[0,8] motion_ratio range[1.0, +]\n'
        '        iso0: [1.0,  1.2,  1.25, 1.0]\n'
        '        iso1: [1.8,  2.2,  1.83, 1.0]\n'
        '        iso2: [3.8,  4.2,  1.40, 1.0]\n'
        '        iso3: [7.8,  8.2,  1.54, 1.0]\n'
        '        iso4: [15.8,16.2,  1.54, 1.0]\n'
        '        iso5: [31.9,  45,  1.54, 1.0]\n'
        '        iso6: [60,    70,  1.54, 1.0]\n'
        '        iso7: [120,  140,  1.54, 1.0]\n'
        '        iso8: [200,  256,  1.54, 1.0]\n'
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
    old_sharp = (
        '      amount_edge: 0.5\n'
        '      amount_detail: 0.5\n'
        '      E_control_min: 0.1\n'
        '      oshoot: 0.4\n'
    )
    new_sharp = (
        '      amount_edge: 1.00\n'
        '      amount_detail: 1.18\n'
        '      E_control_min: 0.1\n'
        '      oshoot: 0.8\n'
    )
    new_t_wgt = (
        '      t_wgt: \n'
        '      [0.0,  0.0,  0.02, 0.12,\n'
        '      0.35, 0.60, 0.85, 1.0,'
    )
    _patch_rawhdr_denoise_yaml(
        file_path, new_no_face, new_face, new_t_wgt, old_sharp, new_sharp,
        '0.40',
    )


RAWHDR_MERGE_FIXUPS = (
    ('  uw_ai_denoise_totalgain_thresh: 4.0\n  wide_ai_denoise_totalgain_thresh: 5.0\n',
     '  uw_ai_denoise_totalgain_thresh: 8.0\n  wide_ai_denoise_totalgain_thresh: 12.0\n'),
    ('      y_lut3:\n        left_node: 138\n        right_node: 138\n        sigma_left: 40\n        sigma_right: 40',
     '      y_lut3:\n        left_node: 120\n        right_node: 120\n        sigma_left: 34\n        sigma_right: 34'),
    ('    Lowlight_h_thre: 0.3\n    fusion_sec_thre_l: 220\n    fusion_sec_thre_h: 350\n',
     '    Lowlight_h_thre: 0.15\n    fusion_sec_thre_l: 220\n    fusion_sec_thre_h: 400\n'),
    ('      mix_ev0: 1\n', '      mix_ev0: 0\n'),
    ('    highlight_suppress:\n      scale1_clip_h: 0.05\n      scale1_clip_l: 0.03\n      scale1_pow: 0.9\n      suppress_gain: 40\n',
     '    highlight_suppress:\n      scale1_clip_h: 0.03\n      scale1_clip_l: 0.015\n      scale1_pow: 0.75\n      suppress_gain: 90\n'),
    ('    dark_area_boost:\n      dark_boost_l: 0\n      dark_boost_m: 2\n      dark_boost_h: 2\n      dark_boost_thre_l: 100\n      dark_boost_thre_m: 200\n',
     '    dark_area_boost:\n      dark_boost_l: 16\n      dark_boost_m: 24\n      dark_boost_h: 30\n      dark_boost_thre_l: 50\n      dark_boost_thre_m: 100\n'),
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
