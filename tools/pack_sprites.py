#!/usr/bin/env python3
"""Pack extracted PNG sprites + manifest.json back into D3GR containers inside RES.001..RES.006."""
import argparse
import json
import os
import struct
import zlib
from typing import List, Optional, Tuple

from aod_common import D3GR, ResArchive, Vfs
from extract_sprites import ARCHIVE_LABELS
from pack_text_scripts import write_res_archive


def read_png(path: str) -> Tuple[int, int, bytes, Optional[List[Tuple[int, int, int]]]]:
    """Pure-Python PNG reader supporting 8-bit indexed (type 3), RGB (type 2), and RGBA (type 6)."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"Not a PNG file: {path}")

    pos = 8
    width = height = bit_depth = color_type = 0
    palette: Optional[List[Tuple[int, int, int]]] = None
    idat = bytearray()

    while pos + 8 <= len(data):
        length = struct.unpack_from(">I", data, pos)[0]
        tag = data[pos + 4 : pos + 8]
        chunk = data[pos + 8 : pos + 8 + length]
        pos += 12 + length
        if tag == b"IHDR":
            width, height, bit_depth, color_type, _, _, _ = struct.unpack(">IIBBBBB", chunk)
        elif tag == b"PLTE":
            palette = [(chunk[i], chunk[i + 1], chunk[i + 2]) for i in range(0, len(chunk), 3)]
        elif tag == b"IDAT":
            idat.extend(chunk)
        elif tag == b"IEND":
            break

    if bit_depth != 8:
        raise ValueError(f"Unsupported PNG bit depth {bit_depth} in {path} (expected 8)")

    raw = zlib.decompress(bytes(idat))
    bpp = {3: 1, 2: 3, 6: 4}.get(color_type)
    if bpp is None:
        raise ValueError(f"Unsupported PNG color type {color_type} in {path}")

    stride = width * bpp
    out = bytearray(height * stride)
    prev_row = bytearray(stride)
    src_pos = 0

    for y in range(height):
        filt = raw[src_pos]
        src_pos += 1
        row = bytearray(raw[src_pos : src_pos + stride])
        src_pos += stride
        if filt == 1:  # Sub
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif filt == 2:  # Up
            for i in range(stride):
                row[i] = (row[i] + prev_row[i]) & 0xFF
        elif filt == 3:  # Average
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev_row[i]
                row[i] = (row[i] + ((a + b) >> 1)) & 0xFF
        elif filt == 4:  # Paeth
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev_row[i]
                c = prev_row[i - bpp] if i >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                row[i] = (row[i] + pr) & 0xFF
        out[y * stride : (y + 1) * stride] = row
        prev_row = row

    if color_type == 3:
        return width, height, bytes(out), palette

    # Convert RGB/RGBA to indexed using nearest palette match if needed
    raise ValueError(f"Expected 8-bit indexed PNG for D3GR packing: {path}")


def rgb8_to_vga6(pal: List[Tuple[int, int, int]]) -> bytes:
    out = bytearray(len(pal) * 3)
    for i, (r, g, b) in enumerate(pal):
        out[i * 3] = r >> 2
        out[i * 3 + 1] = g >> 2
        out[i * 3 + 2] = b >> 2
    return bytes(out)


def build_d3gr(
    frames_spec: List[dict],
    base_dir: str,
    font_overlap: int = 0,
    embed_palette: Optional[Tuple[int, List[Tuple[int, int, int]]]] = None,
) -> bytes:
    """Build a valid D3GR binary container from PNG frame definitions (raw uncompressed frames)."""
    num_frames = len(frames_spec)
    flags = 1 | ((font_overlap & 0xF) << 4)
    hotspots = []
    has_hotspots = any("hotspot" in f for f in frames_spec)
    if has_hotspots:
        flags |= D3GR.FLAG_HOTSPOTS

    frame_blobs = []
    for fspec in frames_spec:
        png_path = os.path.join(base_dir, fspec["file"])
        w, h, pixels, pal = read_png(png_path)
        if embed_palette is None and pal is not None and fspec.get("_embed_pal"):
            embed_palette = (0, pal)
        x_off = int(fspec.get("x", 0))
        y_off = int(fspec.get("y", 0))
        frame_size = 16 + len(pixels)
        hdr = struct.pack("<IIHHHH", frame_size, 0x00000002, x_off, y_off, h, w)
        frame_blobs.append(hdr + pixels)
        if has_hotspots:
            hs = fspec.get("hotspot", [0, 0])
            hotspots.append((hs[0] & 0xFF, hs[1] & 0xFF))

    if embed_palette is not None:
        flags |= D3GR.FLAG_PALETTE

    # Layout: 28-byte header + num_frames*4 frame_offsets + [palette] + [hotspots] + frame_data
    cur = 0x1C + num_frames * 4
    pal_off = 0
    pal_blob = b""
    if embed_palette is not None:
        pal_off = cur
        start_idx, pal_rgb8 = embed_palette
        pal_blob = struct.pack("<HBB", len(pal_rgb8), start_idx & 0xFF, 1) + rgb8_to_vga6(pal_rgb8)
        cur += len(pal_blob)

    hs_off = 0
    hs_blob = b""
    if has_hotspots:
        hs_off = cur
        hs_blob = b"".join(struct.pack("<BB", hx, hy) for hx, hy in hotspots)
        cur += len(hs_blob)

    frame_data_offset = cur if num_frames > 0 else 0
    frame_offsets = []
    rel = 0
    for fb in frame_blobs:
        frame_offsets.append(rel)
        rel += len(fb)

    out = bytearray()
    out.extend(
        struct.pack(
            "<4sIIIIIHH",
            b"D3GR",
            flags,
            frame_data_offset,
            pal_off,
            hs_off,
            0,
            num_frames,
            0,
        )
    )
    if frame_offsets:
        out.extend(struct.pack(f"<{num_frames}I", *frame_offsets))
    out.extend(pal_blob)
    out.extend(hs_blob)
    for fb in frame_blobs:
        out.extend(fb)
    return bytes(out)


def pack_sprites(sprites_dir: str, out_data_dir: str, base_data_dir: str = "data", archives=(1, 2, 3, 4, 5, 6)):
    with Vfs(base_data_dir) as vfs:
        for res_num in archives:
            sub_name = ARCHIVE_LABELS.get(res_num, f"res{res_num:03d}")
            arch_dir = os.path.join(sprites_dir, sub_name)
            manifest_path = os.path.join(arch_dir, "manifest.json")
            if not os.path.isfile(manifest_path):
                continue

            base_res = ResArchive(vfs, res_num)
            entries = [base_res.get(i) for i in range(len(base_res))]
            with open(manifest_path, "r", encoding="utf-8") as mf:
                manifest = json.load(mf)

            repacked = 0
            for k, meta in manifest.items():
                idx = int(k)
                frames = meta.get("frames", [])
                if not frames:
                    continue  # preserve palette-only entries untouched from base
                # Check if palette should be preserved from base entry
                embed_pal = None
                if meta.get("has_palette") and 0 <= idx < len(entries):
                    orig = D3GR(entries[idx])
                    if orig.palette_rgb8:
                        embed_pal = (orig.palette_start, orig.palette_rgb8)
                blob = build_d3gr(
                    frames,
                    arch_dir,
                    font_overlap=meta.get("font_overlap", 0),
                    embed_palette=embed_pal,
                )
                while idx >= len(entries):
                    entries.append(b"")
                entries[idx] = blob
                repacked += 1

            out_path = os.path.join(out_data_dir, f"RES.{res_num:03d}")
            write_res_archive(out_path, entries, include_eof_offset=True)
            print(f"[pack_sprites] Wrote {out_path} ({os.path.getsize(out_path)} bytes, {repacked} entries repacked)")


def main():
    ap = argparse.ArgumentParser(description="Pack extracted PNG sprites back into RES.001..RES.006")
    ap.add_argument("--in", dest="in_dir", required=True, help="Extracted sprites root directory")
    ap.add_argument("--out", required=True, help="Output DATA directory")
    ap.add_argument("--base-data", default="data", help="Original game data directory for untouched base entries")
    ap.add_argument("--res", nargs="+", type=int, default=[1, 2, 3, 4, 5, 6], help="RES archive numbers to pack")
    args = ap.parse_args()
    pack_sprites(args.in_dir, args.out, args.base_data, args.res)


if __name__ == "__main__":
    main()
