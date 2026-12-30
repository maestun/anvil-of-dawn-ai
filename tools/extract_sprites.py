#!/usr/bin/env python3
"""Extract all D3GR images, sprites, fonts, cursors, walls, monsters, and items from RES.001..RES.006 as PNGs."""
import argparse
import json
import os
import sys

from aod_common import D3GR, ResArchive, Vfs, default_palette_rgb8, write_png_indexed

ARCHIVE_LABELS = {
    1: "res001_ui_fonts_cursors",
    2: "res002_overworld_scenes",
    3: "res003_monsters_props",
    4: "res004_dungeon_tilesets",
    5: "res005_portraits_effects",
    6: "res006_items_icons",
}


def extract_sprites(
    data_dir: str,
    out_dir: str,
    archives=(1, 2, 3, 4, 5, 6),
    limit_per_archive: int = 0,
    opaque: bool = False,
):
    with Vfs(data_dir) as vfs:
        base_pal = default_palette_rgb8(vfs)
        total_entries = 0
        total_frames = 0

        for res_num in archives:
            res = ResArchive(vfs, res_num)
            if len(res) == 0:
                print(f"[sprites] RES.{res_num:03d}: not found or empty")
                continue

            sub_name = ARCHIVE_LABELS.get(res_num, f"res{res_num:03d}")
            arch_dir = os.path.join(out_dir, sub_name)
            os.makedirs(arch_dir, exist_ok=True)

            max_idx = min(len(res), limit_per_archive) if limit_per_archive > 0 else len(res)
            manifest = {}
            arch_frames = 0

            # Track last seen palette in tileset/scene blocks for entries without embedded palettes
            rolling_pal = list(base_pal)

            for idx in range(max_idx):
                raw = res.get(idx)
                if not raw:
                    continue
                gr = D3GR(raw)
                if not gr.valid:
                    continue

                pal = list(rolling_pal)
                if gr.palette_rgb8:
                    for pi, rgb in enumerate(gr.palette_rgb8):
                        pos = gr.palette_start + pi
                        if 0 <= pos < 256:
                            pal[pos] = rgb
                    rolling_pal = list(pal)

                entry_meta = {
                    "res_id": f"0x{(0x80000000 | (res_num << 16) | idx):08X}",
                    "num_frames": gr.num_frames,
                    "has_palette": bool(gr.palette_rgb8),
                    "font_overlap": (gr.flags >> 4) & 0xF,
                    "frames": [],
                }

                # Use per-entry subfolder when multiple frames exist
                entry_dir = os.path.join(arch_dir, f"{idx:04d}") if gr.num_frames > 1 else arch_dir

                for fi in range(gr.num_frames):
                    fr = gr.decode_frame(fi)
                    if not fr or not fr["pixels"]:
                        continue
                    fname = f"frame_{fi:03d}.png" if gr.num_frames > 1 else f"{idx:04d}.png"
                    png_path = os.path.join(entry_dir, fname)

                    # Full-screen 320x200 scenes are opaque; sprites use index 0 as transparent
                    is_opaque = opaque or (fr["width"] == 320 and fr["height"] == 200 and res_num in (1, 2))
                    write_png_indexed(
                        png_path,
                        fr["width"],
                        fr["height"],
                        fr["pixels"],
                        pal,
                        transparent_index=None if is_opaque else 0,
                    )
                    hs = gr.hotspots[fi] if fi < len(gr.hotspots) else None
                    fmeta = {
                        "frame": fi,
                        "file": os.path.relpath(png_path, arch_dir),
                        "x": fr["x"],
                        "y": fr["y"],
                        "width": fr["width"],
                        "height": fr["height"],
                    }
                    if hs is not None:
                        fmeta["hotspot"] = [hs[0], hs[1]]
                    entry_meta["frames"].append(fmeta)
                    arch_frames += 1
                    total_frames += 1

                if entry_meta["frames"] or entry_meta["has_palette"]:
                    manifest[f"{idx:04d}"] = entry_meta
                    total_entries += 1

            with open(os.path.join(arch_dir, "manifest.json"), "w", encoding="utf-8") as mf:
                json.dump(manifest, mf, indent=2)
            print(f"[sprites] RES.{res_num:03d} ({sub_name}): extracted {arch_frames} PNG frames from {len(manifest)} entries")

        print(f"[sprites] Done: {total_frames} PNG frames total across {total_entries} D3GR entries.")


def main():
    ap = argparse.ArgumentParser(description="Extract Anvil of Dawn D3GR images & sprites to PNGs")
    ap.add_argument("--data", default="data", help="Path to game data folder (default: data)")
    ap.add_argument("--out", default="extracted/sprites", help="Output directory (default: extracted/sprites)")
    ap.add_argument("--res", nargs="+", type=int, default=[1, 2, 3, 4, 5, 6], help="RES archive numbers (default: 1 2 3 4 5 6)")
    ap.add_argument("--limit", type=int, default=0, help="Max entries per archive (0 = all)")
    ap.add_argument("--opaque", action="store_true", help="Disable index-0 transparency")
    args = ap.parse_args()
    extract_sprites(args.data, args.out, args.res, args.limit, args.opaque)


if __name__ == "__main__":
    main()
