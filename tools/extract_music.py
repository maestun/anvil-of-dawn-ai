#!/usr/bin/env python3
"""Extract all HMIMIDIP013195 (HMP) music tracks from RES.008 and convert them to Standard MIDI (.mid)."""
import argparse
import os
import struct
from typing import List, Optional

from aod_common import ResArchive, Vfs


def _encode_vlq(val: int) -> bytes:
    """Encode a Standard MIDI (big-endian 7-bit) variable-length quantity."""
    buf = [val & 0x7F]
    val >>= 7
    while val > 0:
        buf.append((val & 0x7F) | 0x80)
        val >>= 7
    buf.reverse()
    return bytes(buf)


def hmp_to_midi(data: bytes) -> Optional[bytes]:
    """Convert HMIMIDIP013195 (HMP) binary stream to Standard MIDI File (SMF Format 1)."""
    if len(data) < 0x38 or data[:8] != b"HMIMIDIP":
        return None

    num_tracks = struct.unpack_from("<I", data, 0x30)[0]
    division = struct.unpack_from("<I", data, 0x34)[0]
    if num_tracks == 0 or num_tracks > 64:
        return None
    if division == 0:
        division = 120

    pos = 0x388 if data[8:14] == b"013195" else 0x308
    if pos >= len(data):
        return None

    midi_tracks: List[bytes] = []

    for _ in range(num_tracks):
        if pos + 12 > len(data):
            break
        _, trk_len, _ = struct.unpack_from("<III", data, pos)
        if trk_len < 12 or pos + trk_len > len(data):
            break
        trk = data[pos + 12 : pos + trk_len]
        pos += trk_len

        out = bytearray()
        p = 0
        end = len(trk)
        running_status = 0
        saw_eot = False

        while p < end:
            # HMP variable-length delta: little-endian 7-bit, MSB=1 terminates
            delta = 0
            shift = 0
            while p < end:
                b = trk[p]
                p += 1
                delta |= (b & 0x7F) << shift
                shift += 7
                if b & 0x80 or shift > 28:
                    break
            if p >= end:
                break

            st = trk[p]
            if st & 0x80:
                p += 1
                running_status = st
            else:
                st = running_status

            out.extend(_encode_vlq(delta))

            if st == 0xFF:  # Meta event
                if p >= end:
                    break
                meta_type = trk[p]
                p += 1
                mlen = 0
                while p < end:
                    b = trk[p]
                    p += 1
                    mlen = (mlen << 7) | (b & 0x7F)
                    if not (b & 0x80):
                        break
                payload = trk[p : p + mlen]
                p += mlen
                out.append(0xFF)
                out.append(meta_type)
                out.extend(_encode_vlq(len(payload)))
                out.extend(payload)
                if meta_type == 0x2F:
                    saw_eot = True
                    break
            elif st in (0xF0, 0xF7):  # SysEx
                slen = 0
                while p < end:
                    b = trk[p]
                    p += 1
                    slen = (slen << 7) | (b & 0x7F)
                    if not (b & 0x80):
                        break
                payload = trk[p : p + slen]
                p += slen
                out.append(st)
                out.extend(_encode_vlq(len(payload)))
                out.extend(payload)
            else:
                hi = st & 0xF0
                if hi in (0xC0, 0xD0):
                    if p + 1 > end:
                        break
                    out.append(st)
                    out.append(trk[p])
                    p += 1
                elif 0x80 <= hi <= 0xE0:
                    if p + 2 > end:
                        break
                    out.append(st)
                    out.append(trk[p])
                    out.append(trk[p + 1])
                    p += 2
                else:
                    break

        if not saw_eot:
            out.extend(b"\x00\xFF\x2F\x00")
        midi_tracks.append(b"MTrk" + struct.pack(">I", len(out)) + bytes(out))

    if not midi_tracks:
        return None

    mthd = b"MThd" + struct.pack(">IHHH", 6, 1, len(midi_tracks), min(division, 0x7FFF))
    return mthd + b"".join(midi_tracks)


def extract_music(data_dir: str, out_dir: str, keep_hmp: bool = False, limit: int = 0):
    with Vfs(data_dir) as vfs:
        res = ResArchive(vfs, 8)
        if len(res) == 0:
            print("[music] RES.008 not found or empty")
            return

        os.makedirs(out_dir, exist_ok=True)
        max_idx = min(len(res), limit) if limit > 0 else len(res)
        converted = 0
        for idx in range(max_idx):
            raw = res.get(idx)
            if not raw:
                continue
            # RES.008 stores paired tracks: 0..33 = FM/OPL, 34..67 = General MIDI
            bank = "fm" if idx < 34 else "gm"
            track_no = idx if idx < 34 else idx - 34
            stem = f"track_{idx:02d}_{bank}_{track_no:02d}"

            if keep_hmp:
                with open(os.path.join(out_dir, stem + ".hmp"), "wb") as f:
                    f.write(raw)

            mid = hmp_to_midi(raw)
            if mid:
                with open(os.path.join(out_dir, stem + ".mid"), "wb") as f:
                    f.write(mid)
                converted += 1

        print(f"[music] RES.008: extracted & converted {converted}/{max_idx} HMP tracks to Standard MIDI (.mid)")


def main():
    ap = argparse.ArgumentParser(description="Extract Anvil of Dawn music (RES.008 HMP) to Standard MIDI (.mid)")
    ap.add_argument("--data", default="data", help="Path to game data folder (default: data)")
    ap.add_argument("--out", default="extracted/music", help="Output directory (default: extracted/music)")
    ap.add_argument("--keep-hmp", action="store_true", help="Also save raw .hmp files alongside .mid")
    ap.add_argument("--limit", type=int, default=0, help="Max tracks to extract (0 = all)")
    args = ap.parse_args()
    extract_music(args.data, args.out, keep_hmp=args.keep_hmp, limit=args.limit)


if __name__ == "__main__":
    main()
