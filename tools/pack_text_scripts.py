#!/usr/bin/env python3
"""Pack text strings, anim/dialogue scripts (RES.000), ANVIL.DAT, and LEVELS.DAT / AOD99.LVL."""
import argparse
import json
import os
import struct
from typing import Dict, List, Optional

from aod_common import ResArchive, Vfs


def write_res_archive(path: str, entries: List[bytes], include_eof_offset: bool = True):
    """Write a RES.000..RES.009 archive.
    RES.000 uses count offsets (no trailing EOF sentinel; entry count-1 is '(EOS)\\0').
    RES.001..RES.009 use count+1 offsets where offsets[count] == filesize.
    """
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    count = len(entries)
    num_offs = count + 1 if include_eof_offset else count
    data_start = 4 + num_offs * 4
    offsets = []
    cur = data_start
    for e in entries:
        offsets.append(cur)
        cur += len(e)
    if include_eof_offset:
        offsets.append(cur)

    with open(path, "wb") as f:
        f.write(struct.pack("<I", count))
        f.write(struct.pack(f"<{len(offsets)}I", *offsets))
        for e in entries:
            f.write(e)


def _encode_cp437_safe(text: str) -> bytes:
    """Encode string to CP437, gracefully folding any unsupported Unicode chars."""
    out = bytearray()
    for ch in text:
        try:
            out.extend(ch.encode("cp437"))
        except UnicodeEncodeError:
            # Map common French/typographic Unicode chars not in CP437
            fallback = {
                "œ": "oe", "Œ": "OE", "«": '"', "»": '"',
                "’": "'", "‘": "'", "“": '"', "”": '"',
                "–": "-", "—": "-", "…": "...",
                "À": "A", "Â": "A", "È": "E", "Ê": "E", "Ë": "E",
                "Î": "I", "Ï": "I", "Ô": "O", "Ù": "U", "Û": "U",
                "Ÿ": "Y", "à": "\x85", "â": "\x83", "ç": "\x87",
                "Ç": "\x80", "é": "\x82", "É": "\x90", "è": "\x8a",
                "ê": "\x88", "ë": "\x89", "î": "\x8c", "ï": "\x8b",
                "ô": "\x93", "ù": "\x97", "û": "\x96", "ü": "\x81",
            }.get(ch, "?")
            out.extend(fallback.encode("cp437", errors="replace"))
    return bytes(out)


def pack_res000(scripts_dir: str, out_path: str, base_data_dir: str = "data"):
    """Repack RES.000 from strings.json / anim_scripts.json / dialogue_scripts.json, preserving base entries."""
    with Vfs(base_data_dir) as vfs:
        base_res0 = ResArchive(vfs, 0)
        entries = [base_res0.get(i) for i in range(len(base_res0))]

    if not entries:
        raise RuntimeError(f"Could not read base RES.000 from {base_data_dir}")

    # 1. Apply strings.json (entries 122..3070)
    strings_path = os.path.join(scripts_dir, "strings.json")
    updated_strings = 0
    if os.path.isfile(strings_path):
        with open(strings_path, "r", encoding="utf-8") as f:
            strings_map: Dict[str, str] = json.load(f)
        for k, val in strings_map.items():
            idx = int(k)
            if 0 <= idx < len(entries):
                entries[idx] = _encode_cp437_safe(val) + b"\x00"
                updated_strings += 1

    # 2. Apply anim_scripts.json (entries 2..121)
    anim_path = os.path.join(scripts_dir, "anim_scripts.json")
    updated_anims = 0
    if os.path.isfile(anim_path):
        with open(anim_path, "r", encoding="utf-8") as f:
            anim_map = json.load(f)
        for k, obj in anim_map.items():
            idx = int(k)
            if 0 <= idx < len(entries) and "states" in obj:
                buf = bytearray()
                states = obj["states"]
                for si, st in enumerate(states):
                    buf.extend(bytes(st))
                    if si + 1 < len(states):
                        buf.append(0x9D)
                entries[idx] = bytes(buf)
                updated_anims += 1

    # 3. Apply dialogue_scripts.json (entries 3071..3123)
    dlg_path = os.path.join(scripts_dir, "dialogue_scripts.json")
    updated_dlgs = 0
    if os.path.isfile(dlg_path):
        with open(dlg_path, "r", encoding="utf-8") as f:
            dlg_map = json.load(f)
        for k, obj in dlg_map.items():
            idx = int(k)
            if 0 <= idx < len(entries) and "words" in obj:
                words = obj["words"]
                entries[idx] = struct.pack(f"<{len(words)}H", *words)
                updated_dlgs += 1

    # Ensure trailing (EOS)\0 sentinel at index count-1
    if entries[-1] != b"(EOS)\x00":
        entries[-1] = b"(EOS)\x00"

    write_res_archive(out_path, entries, include_eof_offset=False)
    print(
        f"[pack_text] Wrote {out_path} ({os.path.getsize(out_path)} bytes, {len(entries)} entries: "
        f"{updated_strings} strings, {updated_anims} anims, {updated_dlgs} dialogue scripts)"
    )


def pack_anvil_dat(scripts_dir: str, out_path: str):
    """Repack ANVIL.DAT from anvil_dat.json."""
    src = os.path.join(scripts_dir, "anvil_dat.json")
    if not os.path.isfile(src):
        return
    with open(src, "r", encoding="utf-8") as f:
        data = json.load(f)

    out = bytearray()
    vars_list = data["variables"]
    out.extend(struct.pack(f"<H{len(vars_list)}h", len(vars_list), *vars_list))

    outside = data["outside_nodes"]
    out.extend(struct.pack("<H", len(outside)))
    for node in outside:
        for h in node["headings"]:
            out.extend(struct.pack("<hhh", h["frame_id"], h["frame_count"], h["dest_node"]))
        ent = node["enter"]
        out.extend(struct.pack("<hhhh", ent["x"], ent["y"], ent["level"], ent["facing"]))

    encounters = data["encounters"]
    out.extend(struct.pack("<H", len(encounters)))
    for enc in encounters:
        text_res = int(enc["text_res_id"], 16) if isinstance(enc["text_res_id"], str) else int(enc["text_res_id"])
        script_res = int(enc["script_res_id"], 16) if isinstance(enc["script_res_id"], str) else int(enc["script_res_id"])
        out.extend(struct.pack("<II", text_res, script_res))
        topics = enc.get("topics", [])
        for ti in range(16):
            if ti < len(topics):
                out.append(topics[ti]["flags"] & 0xFF)
                out.append(topics[ti]["topic_id"] & 0xFF)
            else:
                out.extend(b"\x00\x00")
        out.append(enc.get("visit_count", 0) & 0xFF)

    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(out)
    print(f"[pack_text] Wrote {out_path} ({len(out)} bytes)")


def _serialize_level_blob(meta: dict, base_grid: bytes) -> bytes:
    out = bytearray(128)
    out[0] = meta.get("version", 5) & 0xFF
    out[1] = meta.get("tileset_id", 0) & 0xFF
    out.extend(base_grid[:4096])

    for e in meta.get("entities", []):
        out.extend(struct.pack("<BBBH", e["x"], e["y"], e["type"], e["param"]))
    out.extend(b"\x00" * 5)

    for ft in meta.get("features", []):
        out.extend(struct.pack("<BBBBHHH", ft["x"], ft["y"], ft["type"], ft["flags"], ft["w1"], ft["w2"], ft["w3"]))
    out.extend(b"\x00" * 10)

    t_idx = meta.get("trigger_indices", [])
    out.extend(struct.pack(f"<H{len(t_idx)}H", len(t_idx), *t_idx))

    t_cmds = meta.get("trigger_cmds", [])
    out.extend(struct.pack("<H", len(t_cmds)))
    for c in t_cmds:
        out.extend(struct.pack("<BBBBh", c["opcode"], c["param1"], c["x"], c["y"], c["value"]))

    return bytes(out)


def pack_levels(scripts_dir: str, out_data_dir: str, base_data_dir: str = "data"):
    """Repack LEVELS.DAT and AOD99.LVL from scripts/levels/level_*.json (using base map grids)."""
    lvl_dir = os.path.join(scripts_dir, "levels")
    if not os.path.isdir(lvl_dir):
        return

    with Vfs(base_data_dir) as vfs:
        if vfs.exists("LEVELS.DAT"):
            base_lvls = vfs.read_file("LEVELS.DAT")
            n = struct.unpack_from("<I", base_lvls, 0)[0]
            base_offs = struct.unpack_from(f"<{n}I", base_lvls, 4)
            blobs = []
            for lid in range(n):
                jpath = os.path.join(lvl_dir, f"level_{lid:02d}.json")
                base_grid = base_lvls[base_offs[lid] + 128 : base_offs[lid] + 128 + 4096]
                if os.path.isfile(jpath):
                    with open(jpath, "r", encoding="utf-8") as f:
                        meta = json.load(f)
                    blobs.append(_serialize_level_blob(meta, base_grid))
                else:
                    end = base_offs[lid + 1] if lid + 1 < n else len(base_lvls)
                    blobs.append(base_lvls[base_offs[lid] : end])

            out_path = os.path.join(out_data_dir, "LEVELS.DAT")
            write_res_archive(out_path, blobs, include_eof_offset=False)
            print(f"[pack_text] Wrote {out_path} ({os.path.getsize(out_path)} bytes, {len(blobs)} levels)")

        j99 = os.path.join(lvl_dir, "level_99.json")
        if os.path.isfile(j99) and vfs.exists("AOD99.LVL"):
            base99 = vfs.read_file("AOD99.LVL")
            with open(j99, "r", encoding="utf-8") as f:
                meta99 = json.load(f)
            blob99 = _serialize_level_blob(meta99, base99[128 : 128 + 4096])
            out99 = os.path.join(out_data_dir, "AOD99.LVL")
            os.makedirs(os.path.dirname(out99) or ".", exist_ok=True)
            with open(out99, "wb") as f:
                f.write(blob99)
            print(f"[pack_text] Wrote {out99} ({len(blob99)} bytes)")


def main():
    ap = argparse.ArgumentParser(description="Pack extracted text/scripts/ANVIL.DAT/LEVELS.DAT back to game format")
    ap.add_argument("--in", dest="in_dir", required=True, help="Extracted scripts directory (containing strings.json etc.)")
    ap.add_argument("--out", required=True, help="Output DATA directory (e.g. data-fr/DATA)")
    ap.add_argument("--base-data", default="data", help="Original game data directory for untouched base entries")
    ap.add_argument("--res000-only", action="store_true", help="Only pack RES.000")
    args = ap.parse_args()

    os.makedirs(args.out, exist_ok=True)
    pack_res000(args.in_dir, os.path.join(args.out, "RES.000"), args.base_data)
    if not args.res000_only:
        pack_anvil_dat(args.in_dir, os.path.join(args.out, "ANVIL.DAT"))
        pack_levels(args.in_dir, args.out, args.base_data)


if __name__ == "__main__":
    main()
