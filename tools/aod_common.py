#!/usr/bin/env python3
"""Shared library for Anvil of Dawn asset extraction tools (pure Python 3, zero external deps)."""
import os
import struct
import zlib
from typing import Dict, List, Optional, Tuple


class Vfs:
    """Case-insensitive Virtual File System reading local data/DATA/ and data/Anvil.dat ISO 9660."""

    def __init__(self, data_dir: str = "data"):
        self.data_dir = data_dir
        self.local_files: Dict[str, str] = {}
        self.iso_files: Dict[str, Tuple[int, int]] = {}  # UPPER_NAME -> (lba, size)
        self.iso_path: Optional[str] = None
        self._iso_fp = None
        self._scan()

    def close(self):
        if self._iso_fp is not None:
            self._iso_fp.close()
            self._iso_fp = None

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()

    def _scan(self):
        for sub in ("", "DATA", "data"):
            d = os.path.join(self.data_dir, sub) if sub else self.data_dir
            if not os.path.isdir(d):
                continue
            for fn in os.listdir(d):
                full = os.path.join(d, fn)
                if os.path.isfile(full):
                    self.local_files[fn.upper()] = full

        # Detect ISO 9660 Anvil.dat
        iso_cand = self.local_files.get("ANVIL.DAT")
        if iso_cand and os.path.isfile(iso_cand):
            with open(iso_cand, "rb") as f:
                f.seek(16 * 2048)
                pvd = f.read(2048)
            if len(pvd) == 2048 and pvd[0] == 1 and pvd[1:6] == b"CD001":
                del self.local_files["ANVIL.DAT"]
                self.iso_path = iso_cand
                self._iso_fp = open(iso_cand, "rb")
                root_lba = struct.unpack_from("<I", pvd, 156 + 2)[0]
                root_size = struct.unpack_from("<I", pvd, 156 + 10)[0]
                self._parse_iso_dir(root_lba, root_size, "")

    def _parse_iso_dir(self, lba: int, size: int, prefix: str):
        if not self._iso_fp or size == 0:
            return
        self._iso_fp.seek(lba * 2048)
        buf = self._iso_fp.read(size)
        pos = 0
        while pos < len(buf):
            rec_len = buf[pos]
            if rec_len == 0:
                pos = ((pos // 2048) + 1) * 2048
                continue
            if pos + rec_len > len(buf):
                break
            ext_lba = struct.unpack_from("<I", buf, pos + 2)[0]
            ext_size = struct.unpack_from("<I", buf, pos + 10)[0]
            flags = buf[pos + 25]
            id_len = buf[pos + 32]
            if id_len > 0 and pos + 33 + id_len <= len(buf):
                raw_id = buf[pos + 33 : pos + 33 + id_len]
                if raw_id not in (b"\x00", b"\x01"):
                    name = raw_id.decode("ascii", errors="ignore").split(";")[0].rstrip(".").upper()
                    if flags & 0x02:
                        sub_prefix = f"{prefix}/{name}" if prefix else name
                        self._parse_iso_dir(ext_lba, ext_size, sub_prefix)
                    else:
                        if prefix == "ANVIL/DATA" or name not in self.iso_files:
                            self.iso_files[name] = (ext_lba, ext_size)
            pos += rec_len

    def list_files(self, ext: Optional[str] = None) -> List[str]:
        names = set(self.local_files.keys()) | set(self.iso_files.keys())
        if ext is not None:
            ext_u = ext.upper()
            if not ext_u.startswith("."):
                ext_u = "." + ext_u
            names = {n for n in names if n.endswith(ext_u)}
        return sorted(names)

    def exists(self, filename: str) -> bool:
        up = os.path.basename(filename).upper()
        return up in self.local_files or up in self.iso_files

    def get_size(self, filename: str) -> Optional[int]:
        up = os.path.basename(filename).upper()
        if up in self.local_files:
            return os.path.getsize(self.local_files[up])
        if up in self.iso_files:
            return self.iso_files[up][1]
        return None

    def read_slice(self, filename: str, offset: int, length: int) -> bytes:
        up = os.path.basename(filename).upper()
        if up in self.local_files:
            with open(self.local_files[up], "rb") as f:
                f.seek(offset)
                return f.read(length)
        if up in self.iso_files and self._iso_fp:
            lba, size = self.iso_files[up]
            if offset + length > size:
                length = max(0, size - offset)
            self._iso_fp.seek(lba * 2048 + offset)
            return self._iso_fp.read(length)
        raise FileNotFoundError(filename)

    def read_file(self, filename: str) -> bytes:
        sz = self.get_size(filename)
        if sz is None:
            raise FileNotFoundError(filename)
        return self.read_slice(filename, 0, sz)


class ResArchive:
    """Reader for RES.000 .. RES.009 resource archives."""

    def __init__(self, vfs: Vfs, file_num: int):
        self.vfs = vfs
        self.file_num = file_num
        self.filename = f"RES.{file_num:03d}"
        self.file_size = vfs.get_size(self.filename) or 0
        self.count = 0
        self.offsets: List[int] = []
        if self.file_size >= 8:
            hdr = vfs.read_slice(self.filename, 0, 8)
            self.count, first_off = struct.unpack("<II", hdr)
            num_offs = self.count + 1 if first_off == 4 + (self.count + 1) * 4 else self.count
            raw = vfs.read_slice(self.filename, 4, num_offs * 4)
            self.offsets = list(struct.unpack(f"<{num_offs}I", raw))
            if num_offs == self.count:
                self.offsets.append(self.file_size)

    def __len__(self) -> int:
        return self.count

    def get(self, index: int) -> bytes:
        if index < 0 or index >= self.count:
            raise IndexError(index)
        start, end = self.offsets[index], self.offsets[index + 1]
        if end <= start or end > self.file_size:
            return b""
        return self.vfs.read_slice(self.filename, start, end - start)


def vga6_to_rgb8(pal6: bytes) -> List[Tuple[int, int, int]]:
    """Convert 6-bit VGA RGB (0..63) triplets to 8-bit RGB tuples."""
    out = []
    for i in range(0, len(pal6) - 2, 3):
        r = min(63, pal6[i])
        g = min(63, pal6[i + 1])
        b = min(63, pal6[i + 2])
        out.append(((r << 2) | (r >> 4), (g << 2) | (g >> 4), (b << 2) | (b >> 4)))
    return out


def default_palette_rgb8(vfs: Vfs) -> List[Tuple[int, int, int]]:
    """Load the master 256-color game palette from RES.001[25]."""
    pal = [(0, 0, 0)] * 256
    res1 = ResArchive(vfs, 1)
    if len(res1) > 25:
        d = D3GR(res1.get(25))
        if d.palette_rgb8:
            for idx, rgb in enumerate(d.palette_rgb8):
                pos = d.palette_start + idx
                if 0 <= pos < 256:
                    pal[pos] = rgb
    return pal


def d3gr_decompress_lzss(src: bytes, dst_size: int) -> bytes:
    """Decompress 16-bit word LZSS payload used by D3GR frames and DFA chunk 3 (0x12d54)."""
    if len(src) < 8:
        return bytes(dst_size)
    token_count, initial_skip = struct.unpack_from("<II", src, 0)
    if token_count == 0:
        return bytes(dst_size)
    out = bytearray(max(dst_size + 2, initial_skip + 2))
    s_pos = 8
    d_pos = initial_skip
    s_len = len(src)

    while token_count > 0 and s_pos + 2 <= s_len:
        mask = struct.unpack_from("<H", src, s_pos)[0]
        s_pos += 2
        for bit in range(16):
            if token_count == 0 or s_pos + 2 > s_len:
                break
            token_count -= 1
            word = struct.unpack_from("<H", src, s_pos)[0]
            s_pos += 2
            if mask & (1 << bit):
                cnt_words = (word >> 13) + 2
                dist_bytes = (word & 0x1FFF) << 1
                m_pos = d_pos - dist_bytes
                need = d_pos + cnt_words * 2
                if need > len(out):
                    out.extend(bytes(need - len(out)))
                if m_pos >= 0:
                    for _ in range(cnt_words):
                        out[d_pos] = out[m_pos]
                        out[d_pos + 1] = out[m_pos + 1]
                        d_pos += 2
                        m_pos += 2
                else:
                    d_pos += cnt_words * 2
            else:
                if d_pos + 2 > len(out):
                    out.extend(bytes(d_pos + 2 - len(out)))
                out[d_pos] = word & 0xFF
                out[d_pos + 1] = (word >> 8) & 0xFF
                d_pos += 2

    return bytes(out[:dst_size])


class D3GR:
    """Parser & decoder for D3GR graphics/font/palette containers."""

    FLAG_HOTSPOTS = 0x00001000
    FLAG_PALETTE = 0x00002000
    FRAME_EMPTY = 0x00000001
    FRAME_COMPRESSED = 0x00000004

    def __init__(self, data: bytes):
        self.data = data
        self.valid = len(data) >= 0x1C and data[:4] == b"D3GR"
        self.flags = 0
        self.frame_data_offset = 0
        self.num_frames = 0
        self.frame_offsets: List[int] = []
        self.palette_start = 0
        self.palette_rgb8: List[Tuple[int, int, int]] = []
        self.hotspots: List[Tuple[int, int]] = []

        if not self.valid:
            return

        (
            self.flags,
            self.frame_data_offset,
            pal_off,
            hs_off,
            _,
            self.num_frames,
            _,
        ) = struct.unpack_from("<IIIIIHH", data, 4)

        if self.num_frames > 0 and 0x1C + self.num_frames * 4 <= len(data):
            self.frame_offsets = list(struct.unpack_from(f"<{self.num_frames}I", data, 0x1C))

        if (self.flags & self.FLAG_PALETTE) and pal_off + 4 <= len(data):
            count, start_idx, _ = struct.unpack_from("<HBB", data, pal_off)
            rgb_bytes = data[pal_off + 4 : pal_off + 4 + count * 3]
            self.palette_start = start_idx
            self.palette_rgb8 = vga6_to_rgb8(rgb_bytes)

        if (self.flags & self.FLAG_HOTSPOTS) and hs_off + self.num_frames * 2 <= len(data):
            for i in range(self.num_frames):
                self.hotspots.append((data[hs_off + i * 2], data[hs_off + i * 2 + 1]))

    def decode_frame(self, idx: int) -> Optional[dict]:
        if not self.valid or idx < 0 or idx >= len(self.frame_offsets):
            return None
        off = self.frame_data_offset + self.frame_offsets[idx]
        if off + 16 > len(self.data):
            return None
        frame_size, flags, x_off, y_off, height, width = struct.unpack_from("<IIHHHH", self.data, off)
        if (flags & self.FRAME_EMPTY) or width == 0 or height == 0:
            return {
                "flags": flags,
                "x": x_off,
                "y": y_off,
                "width": width,
                "height": height,
                "pixels": b"",
            }
        payload_end = off + frame_size if frame_size >= 16 and off + frame_size <= len(self.data) else len(self.data)
        payload = self.data[off + 16 : payload_end]
        npx = width * height
        if flags & self.FRAME_COMPRESSED:
            pixels = d3gr_decompress_lzss(payload, npx)
        else:
            pixels = payload[:npx]
            if len(pixels) < npx:
                pixels = pixels + bytes(npx - len(pixels))
        return {
            "flags": flags,
            "x": x_off,
            "y": y_off,
            "width": width,
            "height": height,
            "pixels": pixels,
        }


def _png_chunk(tag: bytes, data: bytes) -> bytes:
    crc = zlib.crc32(tag)
    crc = zlib.crc32(data, crc) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)


def write_png_indexed(
    path: str,
    width: int,
    height: int,
    pixels: bytes,
    palette_rgb8: List[Tuple[int, int, int]],
    transparent_index: Optional[int] = 0,
):
    """Write an 8-bit indexed-color PNG (small file size, fast, lossless, supports tRNS transparency)."""
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 3, 0, 0, 0)  # color_type=3 (indexed)

    plte = bytearray(256 * 3)
    for i in range(min(256, len(palette_rgb8))):
        r, g, b = palette_rgb8[i]
        plte[i * 3] = r
        plte[i * 3 + 1] = g
        plte[i * 3 + 2] = b

    # Build filtered scanlines (filter byte 0 per row)
    raw = bytearray((width + 1) * height)
    mv = memoryview(pixels)
    for y in range(height):
        dst_row = y * (width + 1)
        raw[dst_row] = 0
        raw[dst_row + 1 : dst_row + 1 + width] = mv[y * width : (y + 1) * width]

    idat = zlib.compress(bytes(raw), level=6)

    chunks = [b"\x89PNG\r\n\x1a\n", _png_chunk(b"IHDR", ihdr), _png_chunk(b"PLTE", bytes(plte))]
    if transparent_index is not None and 0 <= transparent_index < 256:
        trns = bytearray([255] * (transparent_index + 1))
        trns[transparent_index] = 0
        chunks.append(_png_chunk(b"tRNS", bytes(trns)))
    chunks.append(_png_chunk(b"IDAT", idat))
    chunks.append(_png_chunk(b"IEND", b""))

    with open(path, "wb") as f:
        for c in chunks:
            f.write(c)


def write_png_rgb(path: str, width: int, height: int, rgb_bytes: bytes):
    """Write a 24-bit RGB PNG."""
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    stride = width * 3
    raw = bytearray((stride + 1) * height)
    mv = memoryview(rgb_bytes)
    for y in range(height):
        dst_row = y * (stride + 1)
        raw[dst_row] = 0
        raw[dst_row + 1 : dst_row + 1 + stride] = mv[y * stride : (y + 1) * stride]
    idat = zlib.compress(bytes(raw), level=6)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(_png_chunk(b"IHDR", ihdr))
        f.write(_png_chunk(b"IDAT", idat))
        f.write(_png_chunk(b"IEND", b""))
