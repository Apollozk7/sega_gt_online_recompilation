#!/usr/bin/env python3
"""Set explicit SPIR-V OpTypeImage formats for HLSL RWTexture2D (set 1) bindings.

glslangValidator ignores [[vk::image_format(...)]] on HLSL RWTexture2D and emits
Rgba32f/R32f/Rg32f by default, which causes undefined behavior on Vulkan when
bound to R16G16B16A16_SFLOAT / R16_SFLOAT / R16G16_SFLOAT VkImageViews.
"""

import struct
import sys

OP_CAPABILITY = 17
OP_TYPE_IMAGE = 25
OP_TYPE_POINTER = 32
OP_VARIABLE = 59
OP_LOAD = 61
OP_DECORATE = 71

DECORATION_BINDING = 33
DECORATION_DESCRIPTOR_SET = 34
CAPABILITY_STORAGE_IMAGE_EXTENDED_FORMATS = 49

IMAGE_FORMATS = {
    "rgba32f": (1, False),
    "rgba16f": (2, False),
    "r32f": (3, False),
    "rgba8": (4, False),
    "rgba8_snorm": (5, False),
    "rg32f": (6, True),
    "rg16f": (7, True),
    "r11f_g11f_b10f": (8, True),
    "r16f": (9, True),
    "rgba16": (10, True),
    "rgb10a2": (11, True),
    "rg16": (12, True),
    "rg8": (13, True),
    "r16": (14, True),
    "r8": (15, True),
}


def patch_spv(spv_path: str, overrides: dict[int, str]) -> None:
    with open(spv_path, "rb") as f:
        raw = f.read()
    if len(raw) < 20 or len(raw) % 4 != 0:
        raise RuntimeError(f"Invalid SPIR-V binary: {spv_path}")

    words = list(struct.unpack(f"<{len(raw) // 4}I", raw))
    if words[0] != 0x07230203:
        raise RuntimeError(f"Bad SPIR-V magic in {spv_path}")

    header = words[:5]
    bound = header[3]

    insts: list[list[int]] = []
    pos = 5
    while pos < len(words):
        w0 = words[pos]
        wc = w0 >> 16
        if wc == 0 or pos + wc > len(words):
            raise RuntimeError(f"Malformed SPIR-V instruction at word {pos}")
        insts.append(words[pos : pos + wc])
        pos += wc

    desc_sets: dict[int, int] = {}
    bindings: dict[int, int] = {}
    capabilities: set[int] = set()
    img_types: dict[int, list[int]] = {}
    ptr_types: dict[int, list[int]] = {}
    var_to_ptr: dict[int, int] = {}

    for inst in insts:
        op = inst[0] & 0xFFFF
        if op == OP_CAPABILITY and len(inst) >= 2:
            capabilities.add(inst[1])
        elif op == OP_DECORATE and len(inst) >= 4:
            if inst[2] == DECORATION_DESCRIPTOR_SET:
                desc_sets[inst[1]] = inst[3]
            elif inst[2] == DECORATION_BINDING:
                bindings[inst[1]] = inst[3]
        elif op == OP_TYPE_IMAGE and len(inst) >= 9:
            img_types[inst[1]] = inst
        elif op == OP_TYPE_POINTER and len(inst) >= 4:
            ptr_types[inst[1]] = inst
        elif op == OP_VARIABLE and len(inst) >= 4:
            var_to_ptr[inst[2]] = inst[1]

    # Map uav variable IDs in descriptor set 1 matching requested binding overrides.
    var_overrides: dict[int, tuple[int, bool]] = {}
    for var_id, dset in desc_sets.items():
        if dset != 1 or var_id not in bindings or var_id not in var_to_ptr:
            continue
        b = bindings[var_id]
        if b in overrides:
            fmt_name = overrides[b].lower()
            if fmt_name not in IMAGE_FORMATS:
                raise RuntimeError(f"Unsupported image format '{fmt_name}'")
            var_overrides[var_id] = IMAGE_FORMATS[fmt_name]

    if not var_overrides:
        return

    need_extended = any(ext for _, ext in var_overrides.values())

    # Allocate deduplicated OpTypeImage + OpTypePointer per (old_img_id, fmt_code) so
    # sibling bindings never duplicate identical non-aggregate types in SPIR-V.
    new_img_after: dict[int, list[list[int]]] = {}
    new_ptr_after: dict[int, list[list[int]]] = {}
    var_new_ptr: dict[int, int] = {}
    var_new_img: dict[int, int] = {}
    created_types: dict[tuple[int, int, int], tuple[int, int]] = {}

    for var_id, (fmt_code, _) in var_overrides.items():
        old_ptr_id = var_to_ptr[var_id]
        old_ptr = ptr_types[old_ptr_id]
        old_img_id = old_ptr[3]
        old_img = img_types[old_img_id]
        storage_class = old_ptr[2]
        if old_img[8] == fmt_code:
            continue

        key = (old_img_id, storage_class, fmt_code)
        if key in created_types:
            new_img_id, new_ptr_id = created_types[key]
        else:
            new_img_id = bound
            bound += 1
            new_ptr_id = bound
            bound += 1

            new_img = list(old_img)
            new_img[1] = new_img_id
            new_img[8] = fmt_code
            new_img_after.setdefault(old_img_id, []).append(new_img)

            new_ptr = list(old_ptr)
            new_ptr[1] = new_ptr_id
            new_ptr[3] = new_img_id
            new_ptr_after.setdefault(old_ptr_id, []).append(new_ptr)
            created_types[key] = (new_img_id, new_ptr_id)

        var_new_ptr[var_id] = new_ptr_id
        var_new_img[var_id] = new_img_id

    out_insts: list[list[int]] = []
    inserted_ext_cap = not need_extended or (CAPABILITY_STORAGE_IMAGE_EXTENDED_FORMATS in capabilities)

    for inst in insts:
        op = inst[0] & 0xFFFF
        if op == OP_VARIABLE and len(inst) >= 4 and inst[2] in var_new_ptr:
            inst = list(inst)
            inst[1] = var_new_ptr[inst[2]]
        elif op == OP_LOAD and len(inst) >= 4 and inst[3] in var_new_img:
            inst = list(inst)
            inst[1] = var_new_img[inst[3]]

        out_insts.append(inst)

        if op == OP_CAPABILITY and not inserted_ext_cap:
            out_insts.append([(2 << 16) | OP_CAPABILITY, CAPABILITY_STORAGE_IMAGE_EXTENDED_FORMATS])
            inserted_ext_cap = True
        elif op == OP_TYPE_IMAGE and inst[1] in new_img_after:
            out_insts.extend(new_img_after[inst[1]])
        elif op == OP_TYPE_POINTER and inst[1] in new_ptr_after:
            out_insts.extend(new_ptr_after[inst[1]])

    header[3] = bound
    flat = list(header)
    for inst in out_insts:
        flat.extend(inst)

    with open(spv_path, "wb") as f:
        f.write(struct.pack(f"<{len(flat)}I", *flat))


def main() -> int:
    if len(sys.argv) < 3:
        print("Usage: set_spv_image_formats.py <shader.spv> u<binding>=<format> [...]", file=sys.stderr)
        return 1
    spv_path = sys.argv[1]
    overrides: dict[int, str] = {}
    for arg in sys.argv[2:]:
        lhs, rhs = arg.split("=", 1)
        lhs = lhs.strip().lower()
        if lhs.startswith("u"):
            lhs = lhs[1:]
        overrides[int(lhs)] = rhs.strip().lower()
    patch_spv(spv_path, overrides)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
