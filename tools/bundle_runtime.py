"""Pack standalone runtime files, compiled shaders, and third-party notices into an embedded binary resource."""

import hashlib
import os
from pathlib import Path
import struct
import sys
import tempfile
import zlib

root = Path(__file__).resolve().parents[1]
build = Path(sys.argv[1]).resolve()
shader_list = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
is_windows = sys.platform == "win32"

if shader_list is not None:
    shader_paths = [
        Path(line.strip())
        for line in shader_list.read_text(encoding="utf-8").splitlines()
        if line.strip()
    ]
else:
    exts = (".dxil", ".spv") if is_windows else (".spv",)
    shader_paths = [
        p for p in (build / "shaders").iterdir() if p.suffix in exts
    ]

files = [("shaders/" + p.name, p) for p in shader_paths]

if is_windows:
    sdl_root = root / ".local/SDL3-3.4.16"
    sdl_license = sdl_root / "LICENSE.txt"
    if not sdl_license.is_file():
        sdl_license = sdl_root / "licenses/SDL3/LICENSE.txt"

    dlss = root / ".local/dlss-sdk"
    fsr = root / ".local/fsr-sdk"
    fsr_fg = root / ".local/fsr-fg-sdk"
    xess = root / ".local/xess-sdk"

    files += [
        ("SDL3.dll", sdl_root / "bin/SDL3.dll"),
        ("licenses/sdl/LICENSE.txt", sdl_license),
        ("nvngx_dlss.dll", dlss / "lib/Windows_x86_64/rel/nvngx_dlss.dll"),
        ("licenses/nvidia-dlss/LICENSE.txt", dlss / "LICENSE.txt"),
        ("amd_fidelityfx_upscaler_dx12.dll", fsr / "amd_fidelityfx_upscaler_dx12.dll"),
        ("licenses/amd-fsr/LICENSE.md", fsr / "docs/license.md"),
        ("amd_fidelityfx_dx12.dll", fsr_fg / "amd_fidelityfx_dx12.dll"),
        ("licenses/amd-fsr-fg/LICENSE.txt", fsr_fg / "LICENSE.txt"),
        ("libxess.dll", xess / "bin/libxess.dll"),
        ("licenses/intel-xess/LICENSE.txt", xess / "LICENSE.txt"),
    ]
else:
    sdl_license_candidates = [
        root / ".local/SDL3-3.4.16-linux/share/licenses/SDL3/LICENSE.txt",
        root / ".local/SDL3-3.4.16-linux/LICENSE.txt",
        root / ".local/SDL-release-3.4.16/LICENSE.txt",
    ]
    for cand in sdl_license_candidates:
        if cand.is_file():
            files.append(("licenses/sdl/LICENSE.txt", cand))
            break

files += [
    ("assets/sssr-blue-noise.bin", root / "third_party/fidelityfx/blue_noise.bin"),
    ("assets/ui_sr_4x_compact_pretrain.bin", root / "third_party/ui_sr/4x_compact_pretrain_fp16.bin"),
    ("licenses/ui-sr/LICENSE", root / "third_party/ui_sr/LICENSE"),
    ("licenses/ui-sr/NOTICE.txt", root / "third_party/ui_sr/NOTICE.txt"),
    ("licenses/cortao/LICENSE", root / "third_party/cortao/LICENSE"),
    ("licenses/spartan/LICENSE.md", root / "third_party/spartan/LICENSE.md"),
]
files += [
    ("licenses/bend/" + p.name, p)
    for p in (root / "third_party/bend").iterdir()
    if p.is_file()
]
files += [
    ("licenses/fidelityfx/" + p.name, p)
    for p in (root / "third_party/fidelityfx").iterdir()
    if p.suffix == ".txt"
]

bundle = build / "runtime.bundle"
digest = hashlib.sha256()
pending = None

if is_windows:
    import ctypes as c

    api = c.WinDLL("cabinet", use_last_error=True)
    api.CreateCompressor.argtypes = [c.c_uint32, c.c_void_p, c.POINTER(c.c_void_p)]
    api.Compress.argtypes = [
        c.c_void_p,
        c.c_void_p,
        c.c_size_t,
        c.c_void_p,
        c.c_size_t,
        c.POINTER(c.c_size_t),
    ]
    api.CloseCompressor.argtypes = [c.c_void_p]

    handle = c.c_void_p()
    if not api.CreateCompressor(4, None, c.byref(handle)):
        raise c.WinError(c.get_last_error())

    try:
        with tempfile.NamedTemporaryFile(
            dir=build, prefix="runtime-", suffix=".pending", delete=False
        ) as output:
            pending = Path(output.name)
            output.write(b"SGTRUN01" + bytes(32) + struct.pack("<I", len(files)))
            for name, path in sorted(files):
                data = path.read_bytes()
                encoded = name.encode("utf-8")
                digest.update(encoded)
                digest.update(data)
                if not data:
                    output.write(struct.pack("<III", len(encoded), 0, 0))
                    output.write(encoded)
                    continue
                needed = c.c_size_t()
                api.Compress(handle, data, len(data), None, 0, c.byref(needed))
                compressed = c.create_string_buffer(needed.value)
                if not api.Compress(
                    handle, data, len(data), compressed, needed.value, c.byref(needed)
                ):
                    raise c.WinError(c.get_last_error())
                output.write(struct.pack("<III", len(encoded), len(data), needed.value))
                output.write(encoded)
                output.write(compressed.raw[: needed.value])
            output.seek(8)
            output.write(digest.digest())
        os.replace(pending, bundle)
    finally:
        api.CloseCompressor(handle)
        if pending is not None:
            pending.unlink(missing_ok=True)

    (build / "runtime_bundle.rc").write_text(
        '102 RCDATA "' + bundle.as_posix() + '"\n', encoding="utf-8"
    )
else:
    try:
        with tempfile.NamedTemporaryFile(
            dir=build, prefix="runtime-", suffix=".pending", delete=False
        ) as output:
            pending = Path(output.name)
            output.write(b"SGTRUN02" + bytes(32) + struct.pack("<I", len(files)))
            for name, path in sorted(files):
                data = path.read_bytes()
                encoded = name.encode("utf-8")
                digest.update(encoded)
                digest.update(data)
                if not data:
                    output.write(struct.pack("<III", len(encoded), 0, 0))
                    output.write(encoded)
                    continue
                compressed = zlib.compress(data, level=6)
                output.write(struct.pack("<III", len(encoded), len(data), len(compressed)))
                output.write(encoded)
                output.write(compressed)
            output.seek(8)
            output.write(digest.digest())
        os.replace(pending, bundle)
    finally:
        if pending is not None:
            pending.unlink(missing_ok=True)

    asm = (
        '.section .rodata\n'
        '.balign 16\n'
        '.global sgt_runtime_bundle_begin\n'
        'sgt_runtime_bundle_begin:\n'
        f'.incbin "{bundle.as_posix()}"\n'
        '.global sgt_runtime_bundle_end\n'
        'sgt_runtime_bundle_end:\n'
        '.section .note.GNU-stack,"",@progbits\n'
    )
    (build / "runtime_bundle_embed.S").write_text(asm, encoding="utf-8")

print(f"Embedded {len(files)} support files: {bundle.stat().st_size:,} bytes.")
