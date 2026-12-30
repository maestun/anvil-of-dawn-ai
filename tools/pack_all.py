#!/usr/bin/env python3
"""Master packer: packs extracted Anvil of Dawn assets back into game resource formats."""
import argparse
import os

from pack_audio import pack_audio
from pack_music import pack_music
from pack_sprites import pack_sprites
from pack_text_scripts import pack_anvil_dat, pack_levels, pack_res000
from pack_videos import pack_videos


def main():
    ap = argparse.ArgumentParser(description="Pack extracted Anvil of Dawn assets back to game formats")
    ap.add_argument("--in", dest="in_dir", default="extracted", help="Extracted assets root directory")
    ap.add_argument("--out", required=True, help="Output DATA directory (e.g. data-fr/DATA)")
    ap.add_argument("--base-data", default="data", help="Original game data directory for untouched base entries")
    ap.add_argument(
        "--only",
        nargs="+",
        choices=["text", "sprites", "audio", "music", "videos"],
        help="Pack only the specified categories (default: all present in --in)",
    )
    args = ap.parse_args()

    cats = set(args.only) if args.only else {"text", "sprites", "audio", "music", "videos"}
    os.makedirs(args.out, exist_ok=True)

    if "text" in cats:
        scripts_dir = os.path.join(args.in_dir, "scripts")
        if os.path.isdir(scripts_dir):
            pack_res000(scripts_dir, os.path.join(args.out, "RES.000"), args.base_data)
            pack_anvil_dat(scripts_dir, os.path.join(args.out, "ANVIL.DAT"))
            pack_levels(scripts_dir, args.out, args.base_data)
    if "music" in cats:
        pack_music(os.path.join(args.in_dir, "music"), args.out, args.base_data)
    if "audio" in cats:
        pack_audio(os.path.join(args.in_dir, "audio"), args.out, args.base_data)
    if "sprites" in cats:
        pack_sprites(os.path.join(args.in_dir, "sprites"), args.out, args.base_data)
    if "videos" in cats:
        pack_videos(os.path.join(args.in_dir, "videos"), args.out)

    print(f"\nAll requested packing complete -> {args.out}/")


if __name__ == "__main__":
    main()
