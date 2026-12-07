#!/usr/bin/env python3
"""Packs the vendored Kenney Mobile Controls PNGs into one atlas.

Reads every PNG in third_party/kenney-mobile-controls/, shelf-packs them (4 px between sprites so
linear filtering never bleeds one into the next) and writes

  src/touch/kenney_atlas.png      the atlas, RGBA8
  src/touch/kenney_sprites.cpp    the sprite table: name = file name without ".png"

Pure Python (zlib PNG decode/encode), so it runs wherever the build runs. Deterministic: the
packing order is by height, then width, then name. Run from anywhere:

  python3 scripts/touch/make_touch_atlas.py
"""

from __future__ import annotations

import pathlib
import struct
import sys
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = ROOT / "third_party" / "kenney-mobile-controls"
ATLAS = ROOT / "src" / "touch" / "kenney_atlas.png"
TABLE = ROOT / "src" / "touch" / "kenney_sprites.cpp"

ATLAS_WIDTH = 4096
PADDING = 4


class Png:
    def __init__(self, path: pathlib.Path) -> None:
        data = path.read_bytes()
        if data[:8] != b"\x89PNG\r\n\x1a\n":
            sys.exit(f"{path}: not a PNG")
        self.name = path.stem
        chunk = 8
        idat = b""
        palette = None
        trans = None
        while chunk < len(data):
            (length,) = struct.unpack(">I", data[chunk : chunk + 4])
            kind = data[chunk + 4 : chunk + 8]
            body = data[chunk + 8 : chunk + 8 + length]
            chunk += 12 + length
            if kind == b"IHDR":
                self.width, self.height, depth, color, _, _, interlace = struct.unpack(">IIBBBBB", body)
                if depth not in (1, 2, 4, 8) or interlace != 0:
                    sys.exit(f"{path}: unsupported PNG (depth {depth}, interlace {interlace})")
                self.depth = depth
                self.color = color
            elif kind == b"PLTE":
                palette = body
            elif kind == b"tRNS":
                trans = body
            elif kind == b"IDAT":
                idat += body
            elif kind == b"IEND":
                break
        channels = {6: 4, 2: 3, 3: 1, 0: 1, 4: 2}[self.color]
        bits = channels * self.depth
        bpp = max(1, bits // 8)
        stride = (self.width * bits + 7) // 8
        raw = zlib.decompress(idat)
        rows = []
        previous = bytearray(stride)
        pos = 0
        for _ in range(self.height):
            filt = raw[pos]
            pos += 1
            line = bytearray(raw[pos : pos + stride])
            pos += stride
            for x in range(stride):
                a = line[x - bpp] if x >= bpp else 0
                b = previous[x]
                c = previous[x - bpp] if x >= bpp else 0
                if filt == 1:
                    line[x] = (line[x] + a) & 255
                elif filt == 2:
                    line[x] = (line[x] + b) & 255
                elif filt == 3:
                    line[x] = (line[x] + (a + b) // 2) & 255
                elif filt == 4:
                    p = a + b - c
                    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                    predictor = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
                    line[x] = (line[x] + predictor) & 255
            rows.append(bytes(line))
            previous = line
        self.pixels = bytearray(self.width * self.height * 4)
        out = memoryview(self.pixels)

        def sample_at(row: bytes, x: int) -> int:
            """The sample of a sub-byte pixel: the palette index or the gray level, scaled to 8 bits."""
            if self.depth == 8:
                return row[x]
            bit = x * self.depth
            byte = row[bit >> 3]
            shift = 8 - self.depth - (bit & 7)
            value = (byte >> shift) & ((1 << self.depth) - 1)
            return value * 255 // ((1 << self.depth) - 1)

        for y, row in enumerate(rows):
            base = y * self.width * 4
            for x in range(self.width):
                o = base + x * 4
                if self.color == 6:
                    out[o : o + 4] = row[x * 4 : x * 4 + 4]
                elif self.color == 2:
                    out[o : o + 3] = row[x * 3 : x * 3 + 3]
                    out[o + 3] = 255
                elif self.color == 3:
                    bit = x * self.depth
                    byte = row[bit >> 3]
                    index = (byte >> (8 - self.depth - (bit & 7))) & ((1 << self.depth) - 1)
                    out[o : o + 3] = palette[index * 3 : index * 3 + 3]
                    out[o + 3] = trans[index] if trans is not None and index < len(trans) else 255
                elif self.color == 0:
                    level = sample_at(row, x)
                    out[o : o + 3] = bytes([level]) * 3
                    out[o + 3] = 255
                else:  # gray + alpha
                    out[o : o + 3] = row[x * 2 : x * 2 + 1] * 3
                    out[o + 3] = row[x * 2 + 1]


def write_png(path: pathlib.Path, width: int, height: int, rgba: bytes) -> None:
    raw = b"".join(b"\x00" + rgba[y * width * 4 : (y + 1) * width * 4] for y in range(height))

    def chunk(kind: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF)

    path.write_bytes(
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(raw, 9))
        + chunk(b"IEND", b"")
    )


def main() -> None:
    files = sorted(SOURCE.glob("*.png"), key=lambda p: p.name)
    if not files:
        sys.exit(f"no PNGs under {SOURCE}")
    sprites = [Png(p) for p in files]
    # Tallest first, then widest, then by name: a stable shelf order.
    sprites.sort(key=lambda s: (-s.height, -s.width, s.name))

    placements: list[tuple[Png, int, int]] = []
    x = y = shelf = 0
    for s in sprites:
        if x + s.width > ATLAS_WIDTH:
            x = 0
            y += shelf + PADDING
            shelf = 0
        placements.append((s, x, y))
        x += s.width + PADDING
        shelf = max(shelf, s.height)
    height = y + shelf

    atlas = bytearray(ATLAS_WIDTH * height * 4)
    for s, px, py in placements:
        for row in range(s.height):
            dst = ((py + row) * ATLAS_WIDTH + px) * 4
            src = row * s.width * 4
            atlas[dst : dst + s.width * 4] = s.pixels[src : src + s.width * 4]

    ATLAS.parent.mkdir(parents=True, exist_ok=True)
    write_png(ATLAS, ATLAS_WIDTH, height, bytes(atlas))

    ordered = sorted(placements, key=lambda p: p[0].name)
    lines = [
        "// Generated by scripts/touch/make_touch_atlas.py from third_party/kenney-mobile-controls; do not edit.",
        '#include "touch/sprites.h"',
        "",
        "namespace wos::touch::sprites {",
        "",
        f"extern const uint32_t kAtlasWidth = {ATLAS_WIDTH};",
        f"extern const uint32_t kAtlasHeight = {height};",
        "",
        "// Pixel rectangles in kenney_atlas.png; {0, 0} is the top left.",
        "constexpr Sprite kSprites[] = {",
    ]
    for s, px, py in ordered:
        lines.append(f'    {{"{s.name}", {px}, {py}, {s.width}, {s.height}}},')
    lines += [
        "};",
        "",
        "std::span<const Sprite> All() { return kSprites; }",
        "",
        "const Sprite* Find(std::string_view name) {",
        "  for (const Sprite& sprite : kSprites) {",
        "    if (sprite.name == name) {",
        "      return &sprite;",
        "    }",
        "  }",
        "  return nullptr;",
        "}",
        "",
        "}  // namespace wos::touch::sprites",
        "",
    ]
    TABLE.write_text("\n".join(lines))
    print(f"{ATLAS.relative_to(ROOT)}: {ATLAS_WIDTH}x{height}, {len(sprites)} sprites, {ATLAS.stat().st_size} bytes")
    print(f"{TABLE.relative_to(ROOT)}: {len(ordered)} entries")


if __name__ == "__main__":
    main()
