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
