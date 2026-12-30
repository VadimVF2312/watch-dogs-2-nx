#!/usr/bin/env python3
"""Converts pictures written by the Switch renderer (wd2_dk_save) to PNG.

    python tools/raw_to_png.py FILE.raw... [--out DIR]
"""
import argparse
import struct
import sys
import zlib
from pathlib import Path

import numpy as np

# DkImageFormat values, see deko3d.h.
NAMES = ["None", "R8", "R8s", "R8u", "R8i", "R16f", "R16", "R16s", "R16u", "R16i", "R32f", "R32u", "R32i", "RG8", "RG8s", "RG8u",
         "RG8i", "RG16f", "RG16", "RG16s", "RG16u", "RG16i", "RG32f", "RG32u", "RG32i", "RGB32f", "RGB32u", "RGB32i", "RGBA8",
         "RGBA8s", "RGBA8u", "RGBA8i", "RGBA16f", "RGBA16", "RGBA16s", "RGBA16u", "RGBA16i", "RGBA32f", "RGBA32u", "RGBA32i"]
RGBA8_SRGB, RGB10A2, RG11B10 = 47, 52, 54


def pixels(data: bytes, w: int, h: int, size: int, fmt: int) -> np.ndarray:
    fmt = 28 if fmt == RGBA8_SRGB else fmt
    name = NAMES[fmt] if fmt < len(NAMES) else ""
    out = np.zeros((h, w, 3), np.float32)
    if fmt == RG11B10:
        v = np.frombuffer(data, "<u4").reshape(h, w)
        for i, (at, man) in enumerate(((0, 6), (11, 6), (22, 5))):
            part = v >> at & ((32 << man) - 1)
            e, m = part >> man, (part & ((1 << man) - 1)).astype(np.float32) / (1 << man)
            out[..., i] = np.where(e == 0, m * 2.0 ** -14, (1 + m) * 2.0 ** (e.astype(np.float32) - 15))
    elif fmt == RGB10A2:
        v = np.frombuffer(data, "<u4").reshape(h, w)
        for i in range(3):
            out[..., i] = (v >> 10 * i & 1023) / 1023.0
    else:
        kind = "f" if name.endswith("f") else "u"
        bits = 32 if "32" in name else 16 if "16" in name else 8
        n = size * 8 // bits
        v = np.frombuffer(data, f"<{kind}{bits // 8}").reshape(h, w, n).astype(np.float32)
        if kind == "u":
            v = v / ((1 << bits) - 1)
        out[..., :min(n, 3)] = v[..., :3]
        if n == 1:
            out[..., 1] = out[..., 2] = out[..., 0]
    return (np.clip(np.nan_to_num(out), 0, 1) * 255 + 0.5).astype(np.uint8)


def write_png(path: Path, rgb: np.ndarray) -> None:
    def chunk(name: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + name + body + struct.pack(">I", zlib.crc32(name + body))
    h, w, _ = rgb.shape
    rows = np.concatenate([np.zeros((h, 1), np.uint8), rgb.reshape(h, -1)], axis=1).tobytes()
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                     chunk(b"IDAT", zlib.compress(rows, 6)) + chunk(b"IEND", b""))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("files", nargs="+", type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    for path in args.files:
        data = path.read_bytes()
        if data[:8] != b"WD2RAW1\0":
            print(f"{path}: not a picture", file=sys.stderr)
            return 1
        w, h, size, fmt = struct.unpack_from("<4I", data, 8)
        rgb = pixels(data[24:24 + w * h * size], w, h, size, fmt & 0xFFFF)
        if fmt & 0x10000:
            rgb = rgb[..., ::-1]
        target = (args.out or path.parent) / (path.stem + ".png")
        write_png(target, rgb)
        print(f"{target}: {w}x{h}, format {fmt & 0xFFFF}, mean {rgb.mean():.1f}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
