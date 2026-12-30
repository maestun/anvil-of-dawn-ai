#!/usr/bin/env python3
"""Pack PNG frame sequences and .act.json files back into .DFA (DFIA) + .ACT binary files."""
import argparse
import json
import os
import struct
from typing import List, Optional, Tuple

from pack_sprites import read_png, rgb8_to_vga6


def _dfa_chunk(chunk_type: int, payload: bytes) -> bytes:
    return struct.pack("<IIHH", 0, len(payload), chunk_type, 0) + payload


def encode_dfa_from_frames(frames_dir: str, out_dfa_path: str, delay_ms: int = 100) -> int:
    """Encode a directory of 8-bit indexed frame_*.png files into a DFIA (.DFA) video."""
    pngs = sorted(f for f in os.listdir(frames_dir) if f.lower().endswith(".png"))
    if not pngs:
        return 0

    first_w, first_h, _, _ = read_png(os.path.join(frames_dir, pngs[0]))
    body = bytearray()
    last_pal: Optional[bytes] = None

    for fn in pngs:
        w, h, pixels, pal = read_png(os.path.join(frames_dir, fn))
        if pal is not None:
            pal6 = rgb8_to_vga6(pal)
            if len(pal6) < 768:
                pal6 = pal6 + bytes(768 - len(pal6))
            if pal6 != last_pal:
                body.extend(_dfa_chunk(1, pal6[:768]))  # Chunk 1: 256-color 6-bit VGA palette
                last_pal = pal6
        body.extend(_dfa_chunk(2, pixels))  # Chunk 2: Raw frame
        body.extend(_dfa_chunk(0, b""))     # Chunk 0: End of Frame

    header = bytearray(0x80)
    struct.pack_into("<4sHHHHII", header, 0, b"DFIA", 0, len(pngs), first_w, first_h, delay_ms, 0x80)
    os.makedirs(os.path.dirname(out_dfa_path) or ".", exist_ok=True)
    with open(out_dfa_path, "wb") as f:
        f.write(header)
        f.write(body)
    return len(pngs)


def encode_act_from_json(act_json_path: str, out_act_path: str, total_frames: Optional[int] = None):
    """Encode an .act.json file back into a binary .ACT script."""
    with open(act_json_path, "r", encoding="utf-8") as f:
        act = json.load(f)

    words: List[int] = []
    # 1. Preload speech IDs + -1
    words.extend(int(x) for x in act.get("preload_speech", []))
    words.append(-1)
    # 2. Preload SFX IDs + -1
    words.extend(int(x) for x in act.get("preload_sfx", []))
    words.append(-1)
    # 3. Per-frame command lists
    by_frame = {int(ev["frame"]): ev.get("commands", []) for ev in act.get("frame_events", [])}
    max_frame = max(by_frame.keys(), default=-1)
    if total_frames is not None:
        max_frame = max(max_frame, total_frames - 1)
    for fi in range(max_frame + 1):
        for c in by_frame.get(fi, []):
            words.append(int(c["cmd"]))
            words.append(int(c["param"]))
        words.append(-1)

    os.makedirs(os.path.dirname(out_act_path) or ".", exist_ok=True)
    with open(out_act_path, "wb") as f:
        f.write(struct.pack(f"<{len(words)}h", *words))


def pack_videos(videos_dir: str, out_data_dir: str, delay_ms: int = 100):
    if not os.path.isdir(videos_dir):
        return
    os.makedirs(out_data_dir, exist_ok=True)
    dfa_count = 0
    act_count = 0

    for entry in sorted(os.listdir(videos_dir)):
        full = os.path.join(videos_dir, entry)
        if os.path.isdir(full) and entry.endswith("_frames"):
            stem = entry[:-7].upper()
            nfr = encode_dfa_from_frames(full, os.path.join(out_data_dir, stem + ".DFA"), delay_ms=delay_ms)
            if nfr > 0:
                dfa_count += 1
        elif os.path.isfile(full) and entry.lower().endswith(".act.json"):
            stem = entry[:-9].upper()
            encode_act_from_json(full, os.path.join(out_data_dir, stem + ".ACT"))
            act_count += 1

    print(f"[pack_videos] Packed {dfa_count} .DFA videos and {act_count} .ACT scripts -> {out_data_dir}")


def main():
    ap = argparse.ArgumentParser(description="Pack PNG frame sequences and .act.json back into .DFA / .ACT")
    ap.add_argument("--in", dest="in_dir", required=True, help="Extracted videos directory")
    ap.add_argument("--out", required=True, help="Output DATA directory")
    ap.add_argument("--delay-ms", type=int, default=100, help="Frame delay in ms (default: 100 = 10 fps)")
    args = ap.parse_args()
    pack_videos(args.in_dir, args.out, delay_ms=args.delay_ms)


if __name__ == "__main__":
    main()
