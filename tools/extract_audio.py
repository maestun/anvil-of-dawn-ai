#!/usr/bin/env python3
"""Extract all 11025 Hz 8-bit unsigned mono PCM sounds & speech from RES.007 and RES.009 as WAV files."""
import argparse
import os
import wave

from aod_common import ResArchive, Vfs

SAMPLE_RATE = 11025


def write_wav_u8_mono(path: str, pcm: bytes, sample_rate: int = SAMPLE_RATE):
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with wave.open(path, "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(1)  # 8-bit unsigned PCM
        wf.setframerate(sample_rate)
        wf.writeframes(pcm)


def extract_audio(data_dir: str, out_dir: str, include_speech: bool = True, include_sfx: bool = True, limit: int = 0):
    with Vfs(data_dir) as vfs:
        targets = []
        if include_sfx:
            targets.append((9, "sfx"))
        if include_speech:
            targets.append((7, "speech"))

        total = 0
        for res_num, sub in targets:
            res = ResArchive(vfs, res_num)
            if len(res) == 0:
                print(f"[audio] RES.{res_num:03d}: not found or empty")
                continue

            sub_dir = os.path.join(out_dir, sub)
            os.makedirs(sub_dir, exist_ok=True)
            max_idx = min(len(res), limit) if limit > 0 else len(res)
            count = 0
            for idx in range(max_idx):
                pcm = res.get(idx)
                if not pcm:
                    continue
                wav_path = os.path.join(sub_dir, f"{sub}_{idx:04d}.wav")
                write_wav_u8_mono(wav_path, pcm)
                count += 1
                total += 1
            print(f"[audio] RES.{res_num:03d} ({sub}): extracted {count} WAV files ({SAMPLE_RATE} Hz, 8-bit mono)")

        print(f"[audio] Done: {total} WAV files extracted.")


def main():
    ap = argparse.ArgumentParser(description="Extract Anvil of Dawn speech (RES.007) and SFX (RES.009) as WAVs")
    ap.add_argument("--data", default="data", help="Path to game data folder (default: data)")
    ap.add_argument("--out", default="extracted/audio", help="Output directory (default: extracted/audio)")
    ap.add_argument("--sfx-only", action="store_true", help="Only extract SFX (RES.009)")
    ap.add_argument("--speech-only", action="store_true", help="Only extract speech/voices (RES.007)")
    ap.add_argument("--limit", type=int, default=0, help="Max entries per archive (0 = all)")
    args = ap.parse_args()

    inc_speech = not args.sfx_only
    inc_sfx = not args.speech_only
    extract_audio(args.data, args.out, include_speech=inc_speech, include_sfx=inc_sfx, limit=args.limit)


if __name__ == "__main__":
    main()
