#!/usr/bin/env python3
"""Extract .DFA (DFIA) videos and companion .ACT audio/subtitle scripts to PNG sequences, JSON, and MP4 (via ffmpeg)."""
import argparse
import json
import os
import shutil
import struct
import subprocess
from typing import Dict, List, Optional, Tuple

from aod_common import ResArchive, Vfs, d3gr_decompress_lzss, vga6_to_rgb8, write_png_indexed


def decode_chunk4(src: bytes, fb: bytearray, width: int):
    if len(src) < 4:
        return
    skip_lines, num_lines = struct.unpack_from("<HH", src, 0)
    pos = 4
    line_off = skip_lines * width
    end = len(src)
    fb_len = len(fb)
    for _ in range(num_lines):
        if pos >= end:
            break
        packets = src[pos]
        pos += 1
        dst = line_off
        for _ in range(packets):
            if pos + 2 > end:
                break
            dst += src[pos]
            cnt = struct.unpack_from("<b", src, pos + 1)[0]
            pos += 2
            if cnt >= 0:
                n = cnt
                if pos + n > end:
                    return
                if dst + n <= fb_len:
                    fb[dst : dst + n] = src[pos : pos + n]
                dst += n
                pos += n
            else:
                n = -cnt
                if pos >= end:
                    return
                val = src[pos]
                pos += 1
                if dst + n <= fb_len:
                    fb[dst : dst + n] = bytes([val]) * n
                dst += n
        line_off += width


def decode_chunk5(src: bytes, fb: bytearray, width: int):
    if len(src) < 2:
        return
    num_lines = struct.unpack_from("<H", src, 0)[0]
    pos = 2
    line_off = 0
    end = len(src)
    fb_len = len(fb)
    for _ in range(num_lines):
        if pos + 2 > end:
            break
        while True:
            if pos + 2 > end:
                return
            w = struct.unpack_from("<H", src, pos)[0]
            pos += 2
            if (w & 0xC000) == 0xC000:
                skip = -struct.unpack("<h", struct.pack("<H", w))[0]
                line_off += skip * width
            elif w & 0x8000:
                if line_off + width - 1 < fb_len:
                    fb[line_off + width - 1] = w & 0xFF
                if pos + 2 > end:
                    return
                w = struct.unpack_from("<H", src, pos)[0]
                pos += 2
                break
            else:
                break
        dst = line_off
        for _ in range(w):
            if pos + 2 > end:
                break
            dst += src[pos]
            cnt_words = struct.unpack_from("<b", src, pos + 1)[0]
            pos += 2
            if cnt_words >= 0:
                nb = cnt_words * 2
                if pos + nb > end:
                    return
                if dst + nb <= fb_len:
                    fb[dst : dst + nb] = src[pos : pos + nb]
                dst += nb
                pos += nb
            else:
                n = -cnt_words
                if pos + 2 > end:
                    return
                pair = src[pos : pos + 2]
                pos += 2
                if dst + n * 2 <= fb_len:
                    fb[dst : dst + n * 2] = pair * n
                dst += n * 2
        line_off += width


def decode_chunk6(src: bytes, fb: bytearray):
    if len(src) < 4:
        return
    packets = struct.unpack_from("<I", src, 0)[0]
    pos = 4
    dst = 0
    end = len(src)
    fb_len = len(fb)
    for _ in range(packets):
        if pos + 2 > end:
            break
        copy_w = src[pos]
        skip_w = src[pos + 1]
        pos += 2
        dst += skip_w * 2
        if copy_w:
            nb = copy_w * 2
            if pos + nb > end:
                return
            if dst + nb <= fb_len:
                fb[dst : dst + nb] = src[pos : pos + nb]
            dst += nb
            pos += nb


def decode_chunk7(src: bytes, fb: bytearray):
    if len(src) < 2:
        return
    tokens = struct.unpack_from("<H", src, 0)[0]
    pos = 2
    dst = 0
    end = len(src)
    fb_len = len(fb)
    while tokens > 0 and pos + 2 <= end:
        tags = struct.unpack_from("<H", src, pos)[0]
        pos += 2
        for i in range(8):
            if tokens == 0 or pos + 2 > end:
                break
            tokens -= 1
            op = (tags >> (i * 2)) & 3
            if op & 1:
                code = struct.unpack_from("<H", src, pos)[0]
                pos += 2
                cnt_w = (code >> 13) + 2
                dist = (code & 0x1FFF) << 1
                m = dst - dist
                if m >= 0:
                    for _ in range(cnt_w):
                        if dst + 2 <= fb_len:
                            fb[dst] = fb[m]
                            fb[dst + 1] = fb[m + 1]
                        dst += 2
                        m += 2
                else:
                    dst += cnt_w * 2
            elif op == 0:
                if dst + 2 <= fb_len:
                    fb[dst] = src[pos]
                    fb[dst + 1] = src[pos + 1]
                dst += 2
                pos += 2
            else:
                skip_b = struct.unpack_from("<H", src, pos)[0]
                pos += 2
                dst += skip_b


def parse_act(act_data: bytes, res0: Optional[ResArchive]) -> dict:
    n_words = len(act_data) // 2
    words = struct.unpack(f"<{n_words}h", act_data[: n_words * 2])
    idx = 0

    def read_list():
        nonlocal idx
        out = []
        while idx < n_words:
            w = words[idx]
            idx += 1
            if w == -1:
                break
            out.append(w)
        return out

    preload_speech = read_list()
    preload_sfx = read_list()
    frames = []
    frame_no = 0
    while idx < n_words:
        cmds = []
        while idx < n_words:
            cmd = words[idx]
            idx += 1
            if cmd == -1:
                break
            if idx >= n_words:
                break
            param = words[idx]
            idx += 1
            entry = {"cmd": cmd, "param": param}
            if cmd == -52:
                entry["type"] = "sfx_loop" if param >= 1000 else "sfx"
                entry["res009_index"] = (param % 1000) + 284
            elif cmd == -51:
                if param == -3:
                    entry["type"] = "music_stop"
                elif param == -4:
                    entry["type"] = "music_fade"
                else:
                    entry["type"] = "music_play"
                    entry["res008_fm"] = param
                    entry["res008_gm"] = param + 34
            elif cmd == -50:
                if param == -2:
                    entry["type"] = "speech_clear"
                else:
                    entry["type"] = "speech"
                    entry["res007_index"] = param + 161
                    entry["res000_subtitle_index"] = param + 121
                    if res0 is not None and 0 <= param + 121 < len(res0):
                        raw = res0.get(param + 121).split(b"\x00", 1)[0]
                        entry["subtitle"] = raw.decode("cp437", errors="replace")
            cmds.append(entry)
        if cmds:
            frames.append({"frame": frame_no, "commands": cmds})
        frame_no += 1

    return {
        "preload_speech": preload_speech,
        "preload_sfx": preload_sfx,
        "frame_events": frames,
    }


def decode_dfa_file(
    vfs: Vfs,
    dfa_name: str,
    out_dir: str,
    res0: Optional[ResArchive],
    make_mp4: bool = True,
    keep_frames: bool = False,
) -> Tuple[int, Optional[str]]:
    data = vfs.read_file(dfa_name)
    if len(data) < 0x80 or data[:4] != b"DFIA":
        return 0, None

    _, num_frames, width, height, delay_ms, _ = struct.unpack_from("<HHHHII", data, 4)
    if width == 0:
        width = 320
    if height == 0:
        height = 200
    fps = 10.0 if (delay_ms == 0 or delay_ms > 1000) else round(1000.0 / delay_ms, 2)

    stem = os.path.splitext(os.path.basename(dfa_name))[0].lower()
    frames_dir = os.path.join(out_dir, stem + "_frames")
    os.makedirs(frames_dir, exist_ok=True)

    fb = bytearray(width * height)
    pal = [(0, 0, 0)] * 256
    pos = 0x80
    decoded = 0

    for fi in range(num_frames):
        while pos + 12 <= len(data):
            _, data_size, chunk_type, _ = struct.unpack_from("<IIHH", data, pos)
            pos += 12
            if pos + data_size > len(data):
                break
            chunk = data[pos : pos + data_size]
            pos += data_size

            if chunk_type == 0:
                break
            elif chunk_type == 1 and len(chunk) >= 768:
                pal = vga6_to_rgb8(chunk[:768])
            elif chunk_type == 2:
                n = min(len(chunk), len(fb))
                fb[:n] = chunk[:n]
            elif chunk_type == 3:
                out_lz = d3gr_decompress_lzss(chunk, len(fb))
                fb[: len(out_lz)] = out_lz
            elif chunk_type == 4:
                decode_chunk4(chunk, fb, width)
            elif chunk_type == 5:
                decode_chunk5(chunk, fb, width)
            elif chunk_type == 6:
                decode_chunk6(chunk, fb)
            elif chunk_type == 7:
                decode_chunk7(chunk, fb)
            elif chunk_type == 8 and len(chunk) >= 1:
                fb[:] = bytes([chunk[0]]) * len(fb)

        write_png_indexed(
            os.path.join(frames_dir, f"frame_{fi:04d}.png"),
            width,
            height,
            bytes(fb),
            pal,
            transparent_index=None,
        )
        decoded += 1

    # Companion .ACT file
    act_name = os.path.splitext(dfa_name)[0] + ".ACT"
    if vfs.exists(act_name):
        act_info = parse_act(vfs.read_file(act_name), res0)
        with open(os.path.join(out_dir, stem + ".act.json"), "w", encoding="utf-8") as af:
            json.dump(act_info, af, indent=2)

    mp4_path = None
    if make_mp4 and decoded > 0 and shutil.which("ffmpeg"):
        mp4_path = os.path.join(out_dir, stem + ".mp4")
        cmd = [
            "ffmpeg",
            "-y",
            "-loglevel",
            "error",
            "-framerate",
            str(fps),
            "-i",
            os.path.join(frames_dir, "frame_%04d.png"),
            "-vf",
            "scale=640:480:flags=neighbor",
            "-c:v",
            "libx264",
            "-pix_fmt",
            "yuv420p",
            mp4_path,
        ]
        res = subprocess.run(cmd)
        if res.returncode == 0 and not keep_frames:
            shutil.rmtree(frames_dir, ignore_errors=True)
        elif res.returncode != 0:
            mp4_path = None

    return decoded, mp4_path


def extract_videos(
    data_dir: str,
    out_dir: str,
    names: Optional[List[str]] = None,
    make_mp4: bool = True,
    keep_frames: bool = False,
    limit: int = 0,
):
    with Vfs(data_dir) as vfs:
        res0 = ResArchive(vfs, 0)
        dfa_files = [n.upper() for n in names] if names else vfs.list_files(".DFA")
        if limit > 0:
            dfa_files = dfa_files[:limit]

        os.makedirs(out_dir, exist_ok=True)
        total_frames = 0
        total_mp4 = 0
        for name in dfa_files:
            if not vfs.exists(name):
                print(f"[videos] {name}: not found")
                continue
            nfr, mp4 = decode_dfa_file(vfs, name, out_dir, res0, make_mp4=make_mp4, keep_frames=keep_frames)
            total_frames += nfr
            if mp4:
                total_mp4 += 1
            print(f"[videos] {name}: {nfr} frames" + (f" -> {os.path.basename(mp4)}" if mp4 else " (PNGs)"))

        print(f"[videos] Done: {len(dfa_files)} DFA files ({total_frames} frames, {total_mp4} MP4s).")


def main():
    ap = argparse.ArgumentParser(description="Extract Anvil of Dawn .DFA videos & .ACT scripts to PNGs / MP4")
    ap.add_argument("--data", default="data", help="Path to game data folder (default: data)")
    ap.add_argument("--out", default="extracted/videos", help="Output directory (default: extracted/videos)")
    ap.add_argument("--files", nargs="*", help="Specific .DFA filenames (e.g. LOGOS.DFA INTROA.DFA)")
    ap.add_argument("--no-mp4", action="store_true", help="Output PNG frame sequences only (skip ffmpeg)")
    ap.add_argument("--keep-frames", action="store_true", help="Keep PNG frames even after encoding MP4")
    ap.add_argument("--limit", type=int, default=0, help="Max .DFA files to extract (0 = all 282)")
    args = ap.parse_args()
    extract_videos(
        args.data,
        args.out,
        names=args.files,
        make_mp4=not args.no_mp4,
        keep_frames=args.keep_frames,
        limit=args.limit,
    )


if __name__ == "__main__":
    main()
