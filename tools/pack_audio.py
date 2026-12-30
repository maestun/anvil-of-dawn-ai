#!/usr/bin/env python3
"""Pack extracted .wav audio files back into RES.007 (speech) and RES.009 (SFX) 11025 Hz 8-bit PCM archives."""
import argparse
import os
import re
import struct
import wave

from aod_common import ResArchive, Vfs
from pack_text_scripts import write_res_archive


def read_wav_as_u8_mono(path: str) -> bytes:
    """Read a WAV file and convert to 8-bit unsigned mono PCM (matching RES.007/RES.009)."""
    with wave.open(path, "rb") as wf:
        ch = wf.getnchannels()
        sw = wf.getsampwidth()
        raw = wf.readframes(wf.getnframes())

    if ch == 1 and sw == 1:
        return raw

    # Downmix / convert 16-bit signed to 8-bit unsigned mono
    if sw == 2:
        n_samples = len(raw) // (2 * ch)
        out = bytearray(n_samples)
        for i in range(n_samples):
            acc = 0
            for c in range(ch):
                acc += struct.unpack_from("<h", raw, (i * ch + c) * 2)[0]
            s16 = acc // ch
            out[i] = ((s16 + 32768) >> 8) & 0xFF
        return bytes(out)
    elif sw == 1 and ch > 1:
        n_samples = len(raw) // ch
        out = bytearray(n_samples)
        for i in range(n_samples):
            out[i] = sum(raw[i * ch + c] for c in range(ch)) // ch
        return bytes(out)
    raise ValueError(f"Unsupported WAV format (ch={ch}, width={sw}) in {path}")


def pack_audio(audio_dir: str, out_data_dir: str, base_data_dir: str = "data", include_speech=True, include_sfx=True):
    targets = []
    if include_sfx:
        targets.append((9, "sfx"))
    if include_speech:
        targets.append((7, "speech"))

    with Vfs(base_data_dir) as vfs:
        for res_num, sub in targets:
            sub_dir = os.path.join(audio_dir, sub)
            if not os.path.isdir(sub_dir):
                continue

            base_res = ResArchive(vfs, res_num)
            entries = [base_res.get(i) for i in range(len(base_res))]
            repacked = 0
            pat = re.compile(r"(\d+)\.wav$", re.IGNORECASE)

            for fn in sorted(os.listdir(sub_dir)):
                m = pat.search(fn)
                if not m:
                    continue
                idx = int(m.group(1))
                pcm = read_wav_as_u8_mono(os.path.join(sub_dir, fn))
                while idx >= len(entries):
                    entries.append(b"")
                entries[idx] = pcm
                repacked += 1

            if repacked > 0:
                out_path = os.path.join(out_data_dir, f"RES.{res_num:03d}")
                write_res_archive(out_path, entries, include_eof_offset=True)
                print(f"[pack_audio] Wrote {out_path} ({os.path.getsize(out_path)} bytes, {repacked} WAVs repacked)")


def main():
    ap = argparse.ArgumentParser(description="Pack extracted WAV files back into RES.007 / RES.009")
    ap.add_argument("--in", dest="in_dir", required=True, help="Extracted audio root directory (with sfx/ and/or speech/)")
    ap.add_argument("--out", required=True, help="Output DATA directory")
    ap.add_argument("--base-data", default="data", help="Original game data directory for untouched base entries")
    ap.add_argument("--sfx-only", action="store_true")
    ap.add_argument("--speech-only", action="store_true")
    args = ap.parse_args()
    pack_audio(args.in_dir, args.out, args.base_data, include_speech=not args.sfx_only, include_sfx=not args.speech_only)


if __name__ == "__main__":
    main()
