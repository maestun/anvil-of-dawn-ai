#!/usr/bin/env python3
"""Extract text strings, animation/dialogue scripts (RES.000), CREDITS.TXT, ANVIL.DAT, and LEVELS.DAT + AOD99.LVL."""
import argparse
import json
import os
import struct

from aod_common import ResArchive, Vfs, write_png_rgb


def extract_res000(vfs: Vfs, out_dir: str):
    res0 = ResArchive(vfs, 0)
    if len(res0) == 0:
        print("[text] RES.000 not found")
        return

    os.makedirs(out_dir, exist_ok=True)
    strings = {}
    anim_scripts = {}
    dialogue_scripts = {}

    for idx in range(len(res0)):
        raw = res0.get(idx)
        if not raw:
            continue
        if 2 <= idx <= 121:
            # Monster (2..99) and effect (100..121) animation scripts split by 0x9D
            states = []
            cur = []
            for b in raw:
                if b == 0x9D:
                    states.append(cur)
                    cur = []
                else:
                    cur.append(b)
            if cur:
                states.append(cur)
            anim_scripts[f"{idx:04d}"] = {
                "kind": "monster" if idx <= 99 else "effect",
                "num_states": len(states),
                "states": states,
            }
        elif 122 <= idx <= 3070:
            text = raw.split(b"\x00", 1)[0].decode("cp437", errors="replace")
            strings[f"{idx:04d}"] = text
        elif 3071 <= idx <= 3123:
            nw = len(raw) // 2
            words = list(struct.unpack(f"<{nw}H", raw[: nw * 2]))
            dialogue_scripts[f"{idx:04d}"] = {
                "res_id": f"0x{(0x80000000 | idx):08X}",
                "length_bytes": len(raw),
                "words": words,
            }

    with open(os.path.join(out_dir, "strings.json"), "w", encoding="utf-8") as f:
        json.dump(strings, f, indent=2, ensure_ascii=False)
    with open(os.path.join(out_dir, "strings.txt"), "w", encoding="utf-8") as f:
        for k, v in strings.items():
            f.write(f"[{k}] {v}\n")
    with open(os.path.join(out_dir, "anim_scripts.json"), "w", encoding="utf-8") as f:
        json.dump(anim_scripts, f, indent=2)
    with open(os.path.join(out_dir, "dialogue_scripts.json"), "w", encoding="utf-8") as f:
        json.dump(dialogue_scripts, f, indent=2)

    if vfs.exists("CREDITS.TXT"):
        with open(os.path.join(out_dir, "credits.txt"), "wb") as f:
            f.write(vfs.read_file("CREDITS.TXT"))

    print(
        f"[text] RES.000: {len(strings)} strings, {len(anim_scripts)} anim scripts, "
        f"{len(dialogue_scripts)} dialogue bytecode scripts"
    )


def extract_anvil_dat(vfs: Vfs, out_dir: str):
    if not vfs.exists("ANVIL.DAT"):
        print("[text] ANVIL.DAT not found")
        return
    buf = vfs.read_file("ANVIL.DAT")
    pos = 0

    var_count = struct.unpack_from("<H", buf, pos)[0]
    pos += 2
    vars_list = list(struct.unpack_from(f"<{var_count}h", buf, pos))
    pos += var_count * 2

    out_count = struct.unpack_from("<H", buf, pos)[0]
    pos += 2
    outside = []
    for i in range(out_count):
        headings = []
        for h in range(16):
            fid, fcnt, dest = struct.unpack_from("<hhh", buf, pos)
            pos += 6
            headings.append({"heading": h, "frame_id": fid, "frame_count": fcnt, "dest_node": dest})
        ex, ey, elvl, efacing = struct.unpack_from("<hhhh", buf, pos)
        pos += 8
        outside.append({
            "node_id": i,
            "enter": {"x": ex, "y": ey, "level": elvl, "facing": efacing},
            "headings": headings,
        })

    enc_count = struct.unpack_from("<H", buf, pos)[0]
    pos += 2
    encounters = []
    for i in range(enc_count):
        text_res, script_res = struct.unpack_from("<II", buf, pos)
        pos += 8
        topics = []
        for _ in range(16):
            flags, tid = buf[pos], buf[pos + 1]
            pos += 2
            if flags != 0 or tid != 0:
                topics.append({"flags": flags, "topic_id": tid})
        visits = buf[pos]
        pos += 1
        encounters.append({
            "encounter_id": i,
            "text_res_id": f"0x{text_res:08X}",
            "script_res_id": f"0x{script_res:08X}",
            "visit_count": visits,
            "topics": topics,
        })

    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "anvil_dat.json"), "w", encoding="utf-8") as f:
        json.dump({"variables": vars_list, "outside_nodes": outside, "encounters": encounters}, f, indent=2)
    print(f"[text] ANVIL.DAT: {len(vars_list)} vars, {len(outside)} outside nodes, {len(encounters)} encounters")


def parse_level_blob(buf: bytes, start_pos: int, level_id: int):
    pos = start_pos
    version, tileset_id = buf[pos], buf[pos + 1]
    pos += 128
    grid = buf[pos : pos + 4096]
    pos += 4096

    entities5 = []
    while pos + 5 <= len(buf):
        x, y, typ, param = struct.unpack_from("<BBBH", buf, pos)
        pos += 5
        if typ == 0:
            break
        entities5.append({"x": x, "y": y, "type": typ, "param": param})

    features10 = []
    while pos + 10 <= len(buf):
        x, y, typ, flags, w1, w2, w3 = struct.unpack_from("<BBBBHHH", buf, pos)
        pos += 10
        if typ == 0:
            break
        features10.append({"x": x, "y": y, "type": typ, "flags": flags, "w1": w1, "w2": w2, "w3": w3})

    idx_cnt = struct.unpack_from("<H", buf, pos)[0] if pos + 2 <= len(buf) else 0
    pos += 2
    trig_indices = list(struct.unpack_from(f"<{idx_cnt}H", buf, pos)) if pos + idx_cnt * 2 <= len(buf) else []
    pos += idx_cnt * 2

    cmd_cnt = struct.unpack_from("<H", buf, pos)[0] if pos + 2 <= len(buf) else 0
    pos += 2
    trig_cmds = []
    for _ in range(cmd_cnt):
        if pos + 6 > len(buf):
            break
        op, p1, tx, ty, val = struct.unpack_from("<BBBBh", buf, pos)
        pos += 6
        trig_cmds.append({"opcode": op, "param1": p1, "x": tx, "y": ty, "value": val})

    return {
        "level_id": level_id,
        "version": version,
        "tileset_id": tileset_id,
        "entities": entities5,
        "features": features10,
        "trigger_indices": trig_indices,
        "trigger_cmds": trig_cmds,
    }, grid


def render_level_minimap_png(path: str, grid: bytes, level_json: dict, scale: int = 4):
    w = 64 * scale
    h = 64 * scale
    rgb = bytearray(w * h * 3)

    def paint(cx: int, cy: int, color):
        r, g, b = color
        for dy in range(scale):
            row_off = ((cy * scale + dy) * w + cx * scale) * 3
            for dx in range(scale):
                rgb[row_off + dx * 3] = r
                rgb[row_off + dx * 3 + 1] = g
                rgb[row_off + dx * 3 + 2] = b

    for y in range(64):
        for x in range(64):
            c = grid[y * 64 + x]
            if c == 0xFF:
                paint(x, y, (46, 52, 64))
            elif c == 0:
                paint(x, y, (140, 148, 160))
            elif c == 1:
                paint(x, y, (170, 155, 130))
            else:
                paint(x, y, (80, 110, 95))

    for f in level_json["features"]:
        t = f["type"]
        if t == 12:  # door
            paint(f["x"], f["y"], (235, 203, 139))
        elif t in (10, 13):  # teleporter / stairs
            paint(f["x"], f["y"], (180, 142, 173))
    for e in level_json["entities"]:
        t = e["type"]
        if t == 4:  # monster
            paint(e["x"], e["y"], (191, 97, 106))
        elif t == 5:  # NPC
            paint(e["x"], e["y"], (136, 192, 208))
        elif t == 20:  # item
            paint(e["x"], e["y"], (163, 190, 140))

    write_png_rgb(path, w, h, bytes(rgb))


def extract_levels(vfs: Vfs, out_dir: str):
    lvl_dir = os.path.join(out_dir, "levels")
    os.makedirs(lvl_dir, exist_ok=True)
    count = 0

    if vfs.exists("LEVELS.DAT"):
        buf = vfs.read_file("LEVELS.DAT")
        n = struct.unpack_from("<I", buf, 0)[0]
        offs = struct.unpack_from(f"<{n}I", buf, 4)
        for lid in range(n):
            meta, grid = parse_level_blob(buf, offs[lid], lid)
            with open(os.path.join(lvl_dir, f"level_{lid:02d}.json"), "w", encoding="utf-8") as f:
                json.dump(meta, f, indent=2)
            render_level_minimap_png(os.path.join(lvl_dir, f"level_{lid:02d}_map.png"), grid, meta)
            count += 1

    if vfs.exists("AOD99.LVL"):
        buf = vfs.read_file("AOD99.LVL")
        meta, grid = parse_level_blob(buf, 0, 99)
        with open(os.path.join(lvl_dir, "level_99.json"), "w", encoding="utf-8") as f:
            json.dump(meta, f, indent=2)
        render_level_minimap_png(os.path.join(lvl_dir, "level_99_map.png"), grid, meta)
        count += 1

    print(f"[text] LEVELS: extracted {count} levels (JSON + 256x256 PNG maps)")


def extract_text_scripts(data_dir: str, out_dir: str):
    with Vfs(data_dir) as vfs:
        extract_res000(vfs, out_dir)
        extract_anvil_dat(vfs, out_dir)
        extract_levels(vfs, out_dir)


def main():
    ap = argparse.ArgumentParser(description="Extract Anvil of Dawn text, scripts, ANVIL.DAT, and LEVELS.DAT")
    ap.add_argument("--data", default="data", help="Path to game data folder (default: data)")
    ap.add_argument("--out", default="extracted/scripts", help="Output directory (default: extracted/scripts)")
    args = ap.parse_args()
    extract_text_scripts(args.data, args.out)


if __name__ == "__main__":
    main()
