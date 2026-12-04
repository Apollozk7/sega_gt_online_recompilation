"""Export a curated, high-impact set of Sega GT Online UI textures as PNGs into
hd_textures_wip/ui_originals/, with proper Xbox Morton unswizzling for X8/RAW32
textures and seamless 640x480 stitching for the multi-tile Title Screen background.

Drop remade PNGs (keeping the exact filename) into hd_textures_wip/ui_hd/ and run:
    python source/tools/pack_hd_textures.py
"""
import io
import shutil
import struct
import sys
import zipfile
from pathlib import Path
import numpy as np
from PIL import Image


def fnv64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def unswizzle_2d(buf: bytes, w: int, h: int, bpp: int = 4) -> bytes:
    arr = np.frombuffer(buf[: w * h * bpp], dtype=np.uint8).reshape(w * h, bpp)
    xs = np.arange(w, dtype=np.int64)
    ys = np.arange(h, dtype=np.int64)
    xx, yy = np.meshgrid(xs, ys)
    idx = np.zeros_like(xx, dtype=np.int64)
    bit = 1
    out_bit = 1
    mx, my = w, h
    while mx > 1 or my > 1:
        if mx > 1:
            idx |= np.where((xx & bit) != 0, out_bit, 0)
            out_bit <<= 1
            mx >>= 1
        if my > 1:
            idx |= np.where((yy & bit) != 0, out_bit, 0)
            out_bit <<= 1
            my >>= 1
        bit <<= 1
    return arr[idx].tobytes()


def decode_xbox_dds(raw: bytes) -> tuple[Image.Image, int]:
    h, w = struct.unpack_from("<II", raw, 12)
    fourcc = raw[84:88]
    bpp = struct.unpack_from("<I", raw, 88)[0]
    if fourcc == b"DXT1":
        mip0_sz = ((w + 3) // 4) * ((h + 3) // 4) * 8
        mip0 = raw[128 : 128 + mip0_sz]
        im = Image.open(io.BytesIO(raw)).convert("RGBA")
    elif fourcc in (b"DXT3", b"DXT5"):
        mip0_sz = ((w + 3) // 4) * ((h + 3) // 4) * 16
        mip0 = raw[128 : 128 + mip0_sz]
        im = Image.open(io.BytesIO(raw)).convert("RGBA")
    elif bpp == 32:
        mip0_sz = w * h * 4
        mip0 = raw[128 : 128 + mip0_sz]
        lin = unswizzle_2d(mip0, w, h, 4)
        im = Image.frombytes("RGBA", (w, h), lin, "raw", "BGRA")
    elif bpp == 16:
        mip0_sz = w * h * 2
        mip0 = raw[128 : 128 + mip0_sz]
        im = Image.open(io.BytesIO(raw)).convert("RGBA")
    else:
        raise ValueError(f"Unsupported DDS format: fourcc={fourcc!r} bpp={bpp}")
    return im, fnv64(mip0)


def read_sprite_afs(iso_path: Path) -> dict[str, bytes]:
    with iso_path.open("rb") as f:
        xiso_base = None
        for off in (0, 0x18300000, 0xFD90000):
            f.seek(off + 32 * 2048)
            if f.read(20) == b"MICROSOFT*XBOX*MEDIA":
                xiso_base = off
                break
        if xiso_base is None:
            raise RuntimeError(f"Not a valid Xbox ISO: {iso_path}")
        root_sec, root_sz = struct.unpack("<II", f.read(8))
        files: dict[str, tuple[int, int]] = {}

        def walk(sec: int, sz: int, prefix: str = "") -> None:
            f.seek(xiso_base + sec * 2048)
            buf = f.read(sz)
            seen = set()

            def visit(o: int) -> None:
                if o in seen or o + 14 > len(buf):
                    return
                seen.add(o)
                l, r, fsec, fsz, attr, nlen = struct.unpack_from("<HHIIBB", buf, o)
                name = buf[o + 14 : o + 14 + nlen].decode("ascii", "replace")
                path = f"{prefix}/{name}" if prefix else name
                if attr & 0x10:
                    if fsec and fsz:
                        walk(fsec, fsz, path)
                else:
                    files[path.lower()] = (fsec, fsz)
                if l and l != 0xFFFF:
                    visit(l * 4)
                if r and r != 0xFFFF:
                    visit(r * 4)

            visit(0)

        walk(root_sec, root_sz)
        sec, sz = files["afs/sprite.afs"]
        f.seek(xiso_base + sec * 2048)
        afs = f.read(sz)

    cnt = struct.unpack_from("<I", afs, 4)[0]
    dir_off, _ = struct.unpack_from("<II", afs, 8 + cnt * 8)
    archives: dict[str, bytes] = {}
    for i in range(cnt):
        eoff, esz = struct.unpack_from("<II", afs, 8 + i * 8)
        name = afs[dir_off + i * 48 : dir_off + i * 48 + 32].split(b"\x00", 1)[0].decode("ascii", "replace")
        if afs[eoff : eoff + 4] == b"PK\x03\x04":
            archives[name.lower()] = afs[eoff : eoff + esz]
    return archives


def load_zip_dds(zip_bytes: bytes) -> dict[str, bytes]:
    out: dict[str, bytes] = {}
    with zipfile.ZipFile(io.BytesIO(zip_bytes)) as zf:
        for info in zf.infolist():
            if info.filename.lower().endswith(".dds"):
                out[Path(info.filename).name.lower()] = zf.read(info)
    return out


# Curated high-impact textures you actually see all the time (English + universal icons/panels)
CURATED_SINGLE: dict[str, list[tuple[str, set[str]]]] = {
    "01_title_screen": [
        ("pic_spr_title00.zip", {
            "spr_title00.dds",
            "spr_press00.dds",
            "tai_newgame.dds",
            "tai_loadgame.dds",
        }),
    ],
    "02_buttons_and_menus": [
        ("pic_spr_startmenu.zip", {
            "ope_ita_yes.dds",
            "ope_ma_ita_01.dds",
            "ope_newgame.dds",
            "ope_loadgame.dds",
        }),
        ("pic_spr_mainmenu.zip", {
            "new_ma_back_1.dds",
            "new_ma_back_2.dds",
            "new_ma_gtlogo.dds",
            "mai_taia.dds",
            "new_ma_pu_seg.dds",
            "new_ma_pu_chr.dds",
            "new_ma_pu_qui.dds",
            "new_ma_pu_tim.dds",
            "new_ma_pu_onl.dds",
            "new_ma_pu_opti.dds",
            "new_ma_pu_save.dds",
            "new_ma_pu_stadio.dds",
            "new_ma_pu_gat.dds",
            "new_ma_pu_gtg.dds",
            "seg_opti.dds",
            "seg_opti_yes.dds",
            "seg_save.dds",
            "seg_save_yes.dds",
        }),
        ("pic_spr_menucommon.zip", {
            # Xbox controller button icons & arrows
            "new_setu_bota_a.dds",
            "new_setu_bota_b.dds",
            "new_setu_bota_x.dds",
            "new_setu_bota_y.dds",
            "new_setu_bota_l.dds",
            "new_setu_bota_r.dds",
            "new_setu_bota_back.dds",
            "new_setu_bota_start.dds",
            "new_setu_bota_kuro.dds",
            "new_setu_bota_siro.dds",
            "new_setu_tate.dds",
            "new_setu_yoko.dds",
            "new_all_yaji_ao.dds",
            "new_all_yaji_kiro.dds",
            # Universal menu chrome, buttons, logos, license badges
            "new_gtlogo.dds",
            "menucommon_belt_tate.dds",
            "menucommon_ita_01.dds",
            "menucommon_ita_s_01.dds",
            "menucommon_ita_s_yes.dds",
            "menucommon_money_itax8.dds",
            "menucommon_ji_exit.dds",
            "eki_ji_waku.dds",
            "eki_ji_waku_exit.dds",
            "eki_ji_waku_retry.dds",
            "eki_ji_waku_replay.dds",
            "tm_lic_a.dds",
            "tm_lic_b.dds",
            "tm_lic_c.dds",
            "tm_lic_s.dds",
            "tm_lic_ss.dds",
            "tm_lic_no.dds",
        }),
        ("pic_spr_menucommon_e.zip", {
            "eki_ji_waku_ok.dds",
            "eki_ji_waku_yes.dds",
            "eki_ji_waku_no.dds",
            "eki_ji_waku_cancel.dds",
        }),
        ("pic_spr_pause.zip", {
            "pse_cancel.dds",
            "pse_cancel_actv.dds",
            "pse_exit.dds",
            "pse_exit_actv.dds",
            "pse_retry.dds",
            "pse_retry_actv.dds",
            "pse_replay.dds",
            "pse_replay_actv.dds",
        }),
    ],
    "03_race_hud": [
        ("pic_spr_meter.zip", {
            "spr_meter_frontrear.dds",
            "spr_meter_nitro.dds",
            "spr_meter_off4500.dds",
            "spr_meter_off5000.dds",
            "spr_meter_off5500.dds",
            "spr_meter_off6000.dds",
            "spr_meter_off6500.dds",
            "spr_meter_off7000.dds",
            "spr_meter_off7500.dds",
            "spr_meter_off8000.dds",
            "spr_meter_off8500.dds",
            "spr_meter_off9000.dds",
            "spr_meter_off10000.dds",
        }),
    ],
}


def export_stitched_title_bg(zip_bytes: bytes, suffix: str, out_png: Path) -> None:
    dds_map = load_zip_dds(zip_bytes)
    tiles = []
    for n in (1, 2, 3, 4):
        name = f"spr_titleback0{n}x8_{suffix}.dds"
        im, h = decode_xbox_dds(dds_map[name])
        tiles.append((name, im, h))
    # Flip each tile vertically (Xbox sprite UV flip) and stitch into upright 640x512 -> crop 640x480
    t1 = tiles[0][1].transpose(Image.Transpose.FLIP_TOP_BOTTOM)
    t2 = tiles[1][1].transpose(Image.Transpose.FLIP_TOP_BOTTOM)
    t3 = tiles[2][1].transpose(Image.Transpose.FLIP_TOP_BOTTOM)
    t4 = tiles[3][1].transpose(Image.Transpose.FLIP_TOP_BOTTOM)
    canvas = Image.new("RGBA", (640, 512), (0, 0, 0, 255))
    canvas.paste(t1, (0, 0))
    canvas.paste(t2, (128, 0))
    canvas.paste(t3, (0, 256))
    canvas.paste(t4, (128, 256))
    visible = canvas.crop((0, 0, 640, 480))
    visible.save(out_png)

    # Round-trip self-test: pad bottom 32px black, re-slice & flip V, check against original unswizzled tiles
    rebuilt = Image.new("RGBA", (640, 512), (0, 0, 0, 255))
    rebuilt.paste(visible, (0, 0))
    boxes = [(0, 0, 128, 256), (128, 0, 640, 256), (0, 256, 128, 512), (128, 256, 640, 512)]
    max_err = 0
    for (name, orig_im, h), box in zip(tiles, boxes):
        re_tile = rebuilt.crop(box).transpose(Image.Transpose.FLIP_TOP_BOTTOM)
        diff = np.abs(np.asarray(orig_im, dtype=np.int16) - np.asarray(re_tile, dtype=np.int16)).max()
        max_err = max(max_err, int(diff))
    print(f"Exported stitched {out_png.name} (640x480, round-trip max pixel error = {max_err})")


def main() -> int:
    root = Path(__file__).resolve().parents[2]
    iso_path = root / "source" / "original" / "sega_gt_online.iso"
    out_root = root / "hd_textures_wip" / "ui_originals"

    # Clean out old 4,292-file dump so only the curated high-impact set remains
    if out_root.exists():
        shutil.rmtree(out_root)
    out_root.mkdir(parents=True, exist_ok=True)

    archives = read_sprite_afs(iso_path)

    # 1. Stitched upright Title Screen backgrounds (auto-sliced back into 4 tiles by pack_hd_textures.py)
    title_dir = out_root / "01_title_screen"
    title_dir.mkdir(parents=True, exist_ok=True)
    export_stitched_title_bg(archives["pic_spr_title_us_wide.zip"], "uw", title_dir / "title_background_widescreen_640x480.png")
    export_stitched_title_bg(archives["pic_spr_title_us.zip"], "u", title_dir / "title_background_4x3_640x480.png")

    # 2. Curated single-texture UI sprites (flipped upright as <stem>__<hash>__up.png so GPT sees normal right-side-up art!)
    batch_dir = root / "hd_textures_wip" / "ui_batch_for_gpt"
    if batch_dir.exists():
        shutil.rmtree(batch_dir)
    batch_dir.mkdir(parents=True, exist_ok=True)
    batch_zip_path = root / "hd_textures_wip" / "ui_batch_for_gpt.zip"
    already_done = {"spr_title00.dds"}  # Already upscaled & packed

    total = 2
    batch_files: list[Path] = []
    for folder, entries in CURATED_SINGLE.items():
        dst_dir = out_root / folder
        dst_dir.mkdir(parents=True, exist_ok=True)
        folder_count = 0
        for zip_name, wanted in entries:
            dds_map = load_zip_dds(archives[zip_name])
            for dds_name in sorted(wanted):
                if dds_name not in dds_map:
                    print(f"  WARN: {dds_name} not found in {zip_name}")
                    continue
                im, h = decode_xbox_dds(dds_map[dds_name])
                im_up = im.transpose(Image.Transpose.FLIP_TOP_BOTTOM)
                stem = Path(dds_name).stem
                out_png = dst_dir / f"{stem}__{h:016x}__up.png"
                im_up.save(out_png)
                if dds_name not in already_done:
                    flat_copy = batch_dir / out_png.name
                    im_up.save(flat_copy)
                    batch_files.append(flat_copy)
                folder_count += 1
                total += 1
        print(f"  {folder}: {folder_count} single sprites exported (upright)")

    with zipfile.ZipFile(batch_zip_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for p in sorted(batch_files):
            zf.write(p, arcname=p.name)

    print(f"Done: {total} curated upright UI textures exported to {out_root}")
    print(f"GPT batch ready: {len(batch_files)} upright PNGs in {batch_dir} and {batch_zip_path.name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
