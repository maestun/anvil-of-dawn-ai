#!/usr/bin/env python3
"""Pack Standard MIDI (.mid) or raw .hmp files back into HMIMIDIP013195 (HMP) tracks inside RES.008."""
import argparse
import os
import re
import struct
from typing import List, Optional

from aod_common import ResArchive, Vfs
from pack_text_scripts import write_res_archive


def _encode_hmp_vlq(val: int) -> bytes:
    """Encode an HMP delta time: little-endian 7-bit chunks, MSB=1 on the LAST byte."""
    chunks = [val & 0x7F]
    val >>= 7
    while val > 0:
        chunks.append(val & 0x7F)
        val >>= 7
    chunks[-1] |= 0x80
    return bytes(chunks)


def _read_smf_vlq(buf: bytes, pos: int):
    val = 0
    while pos < len(buf):
        b = buf[pos]
        pos += 1
        val = (val << 7) | (b & 0x7F)
        if not (b & 0x80):
            break
    return val, pos


def midi_to_hmp(midi_data: bytes) -> Optional[bytes]:
    """Convert a Standard MIDI File (SMF) to HMIMIDIP013195 (HMP) format."""
    if len(midi_data) < 14 or midi_data[:4] != b"MThd":
        return None
    hdr_len, _, num_tracks, division = struct.unpack_from(">IHHH", midi_data, 4)
    pos = 8 + hdr_len
    hmp_tracks: List[bytes] = []

    for trk_idx in range(num_tracks):
        if pos + 8 > len(midi_data) or midi_data[pos : pos + 4] != b"MTrk":
            break
        trk_len = struct.unpack_from(">I", midi_data, pos + 4)[0]
        trk = midi_data[pos + 8 : pos + 8 + trk_len]
        pos += 8 + trk_len

        out = bytearray()
        p = 0
        running_status = 0
        while p < len(trk):
            delta, p = _read_smf_vlq(trk, p)
            if p >= len(trk):
                break
            out.extend(_encode_hmp_vlq(delta))
            st = trk[p]
            if st & 0x80:
                p += 1
                running_status = st
            else:
                st = running_status

            if st == 0xFF:
                if p >= len(trk):
                    break
                meta_type = trk[p]
                p += 1
                mlen, p = _read_smf_vlq(trk, p)
                payload = trk[p : p + mlen]
                p += mlen
                out.append(0xFF)
                out.append(meta_type)
                # Standard SMF VLQ for meta length
                out.extend(_encode_smf_len(len(payload)))
                out.extend(payload)
                if meta_type == 0x2F:
                    break
            elif st in (0xF0, 0xF7):
                slen, p = _read_smf_vlq(trk, p)
                payload = trk[p : p + slen]
                p += slen
                out.append(st)
                out.extend(_encode_smf_len(len(payload)))
                out.extend(payload)
            else:
                hi = st & 0xF0
                out.append(st)
                if hi in (0xC0, 0xD0):
                    if p < len(trk):
                        out.append(trk[p])
                        p += 1
                elif 0x80 <= hi <= 0xE0:
                    if p + 2 <= len(trk):
                        out.extend(trk[p : p + 2])
                        p += 2

        trk_hdr = struct.pack("<III", trk_idx, 12 + len(out), 0)
        hmp_tracks.append(trk_hdr + bytes(out))

    if not hmp_tracks:
        return None

    # 0x388-byte HMIMIDIP013195 header
    header = bytearray(0x388)
    header[0:14] = b"HMIMIDIP013195"
    struct.pack_into("<I", header, 0x30, len(hmp_tracks))
    struct.pack_into("<I", header, 0x34, division)
    return bytes(header) + b"".join(hmp_tracks)


def _encode_smf_len(val: int) -> bytes:
    buf = [val & 0x7F]
    val >>= 7
    while val > 0:
        buf.append((val & 0x7F) | 0x80)
        val >>= 7
    buf.reverse()
    return bytes(buf)


def pack_music(music_dir: str, out_data_dir: str, base_data_dir: str = "data"):
    if not os.path.isdir(music_dir):
        return
    with Vfs(base_data_dir) as vfs:
        base_res = ResArchive(vfs, 8)
        entries = [base_res.get(i) for i in range(len(base_res))]

    repacked = 0
    pat = re.compile(r"track_(\d+)", re.IGNORECASE)
    for fn in sorted(os.listdir(music_dir)):
        m = pat.search(fn)
        if not m:
            continue
        idx = int(m.group(1))
        full = os.path.join(music_dir, fn)
        if fn.lower().endswith(".hmp"):
            with open(full, "rb") as f:
                blob = f.read()
        elif fn.lower().endswith(".mid"):
            with open(full, "rb") as f:
                blob = midi_to_hmp(f.read())
            if not blob:
                continue
        else:
            continue
        while idx >= len(entries):
            entries.append(b"")
        entries[idx] = blob
        repacked += 1

    if repacked > 0:
        out_path = os.path.join(out_data_dir, "RES.008")
        write_res_archive(out_path, entries, include_eof_offset=True)
        print(f"[pack_music] Wrote {out_path} ({os.path.getsize(out_path)} bytes, {repacked} tracks repacked)")


def main():
    ap = argparse.ArgumentParser(description="Pack .mid / .hmp files back into RES.008")
    ap.add_argument("--in", dest="in_dir", required=True, help="Extracted music directory")
    ap.add_argument("--out", required=True, help="Output DATA directory")
    ap.add_argument("--base-data", default="data", help="Original game data directory for untouched base entries")
    args = ap.parse_args()
    pack_music(args.in_dir, args.out, args.base_data)


if __name__ == "__main__":
    main()
