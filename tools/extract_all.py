#!/usr/bin/env python3
"""Master extractor: extracts all Anvil of Dawn assets (sprites, audio, music, videos, text, scripts, levels)."""
import argparse
import os

from extract_audio import extract_audio
from extract_music import extract_music
from extract_sprites import extract_sprites
from extract_text_scripts import extract_text_scripts
from extract_videos import extract_videos


def main():
    ap = argparse.ArgumentParser(description="Extract all Anvil of Dawn assets from data/")
    ap.add_argument("--data", default="data", help="Path to game data folder (default: data)")
    ap.add_argument("--out", default="extracted", help="Output root directory (default: extracted)")
    ap.add_argument(
        "--only",
        nargs="+",
        choices=["sprites", "audio", "music", "videos", "text"],
        help="Extract only the specified asset categories (default: all)",
    )
    ap.add_argument("--limit", type=int, default=0, help="Limit items per category (useful for quick test runs)")
    ap.add_argument("--no-mp4", action="store_true", help="Export DFA videos as PNG sequences instead of MP4")
    ap.add_argument("--keep-hmp", action="store_true", help="Keep raw .hmp music files alongside .mid")
    args = ap.parse_args()

    cats = set(args.only) if args.only else {"sprites", "audio", "music", "videos", "text"}
    os.makedirs(args.out, exist_ok=True)

    if "text" in cats:
        extract_text_scripts(args.data, os.path.join(args.out, "scripts"))
    if "music" in cats:
        extract_music(args.data, os.path.join(args.out, "music"), keep_hmp=args.keep_hmp, limit=args.limit)
    if "audio" in cats:
        extract_audio(args.data, os.path.join(args.out, "audio"), limit=args.limit)
    if "sprites" in cats:
        extract_sprites(args.data, os.path.join(args.out, "sprites"), limit_per_archive=args.limit)
    if "videos" in cats:
        extract_videos(args.data, os.path.join(args.out, "videos"), make_mp4=not args.no_mp4, limit=args.limit)

    print(f"\nAll requested extractions complete -> {args.out}/")


if __name__ == "__main__":
    main()
