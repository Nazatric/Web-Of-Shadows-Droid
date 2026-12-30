#!/usr/bin/env python3
"""
Builds the 2048x2048 RGBA dual-suit full-color custom touch atlas from
"Android touch control implementation/icon_manifest.json", preserving all 38 legacy
chrome/fallback sprites from the previous src/touch/wos_touch_atlas.png.

Zero external Python dependencies: uses Pillow if installed, otherwise ffmpeg (lanczos) + stdlib zlib.
Outputs:
  - src/touch/wos_touch_atlas.png
  - src/touch/wos_touch_sprites.cpp
"""

import json
import os
import re
import struct
import subprocess
import sys
import zlib

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
MANIFEST_PATH = os.path.join(REPO_ROOT, "Android touch control implementation", "icon_manifest.json")
LEGACY_PNG_PATH = os.path.join(REPO_ROOT, "src", "touch", "wos_touch_atlas.png")
LEGACY_CPP_PATH = os.path.join(REPO_ROOT, "src", "touch", "wos_touch_sprites.cpp")
OUT_PNG_PATH = os.path.join(REPO_ROOT, "src", "touch", "wos_touch_atlas.png")
OUT_CPP_PATH = os.path.join(REPO_ROOT, "src", "touch", "wos_touch_sprites.cpp")

ATLAS_W = 2048
ATLAS_H = 2048
CELL = 128
BLEED = 4
INNER = CELL - BLEED * 2  # 120x120 sharp artist art inside 128x128 cell
COLS = ATLAS_W // CELL    # 16
MAX_SLOTS = COLS * (ATLAS_H // CELL)  # 256


def decode_rgba_ffmpeg(path: str, out_w: int = 0, out_h: int = 0) -> tuple[int, int, bytearray]:
    cmd = ["ffmpeg", "-v", "error", "-i", path]
    if out_w > 0 and out_h > 0:
        # Scale with Lanczos preserving straight RGBA alpha cleanly (no black premul halos).
        cmd += ["-vf", f"scale={out_w}:{out_h}:flags=lanczos+accurate_rnd"]
    cmd += ["-f", "rawvideo", "-pix_fmt", "rgba", "-"]
    raw = subprocess.check_output(cmd)
    if out_w > 0 and out_h > 0:
        expected = out_w * out_h * 4
        if len(raw) != expected:
            raise RuntimeError(f"ffmpeg decoded {len(raw)} bytes, expected {expected} for {path}")
        return out_w, out_h, bytearray(raw)
    # Probe original dimensions if unscaled
    probe = subprocess.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0",
        "-show_entries", "stream=width,height", "-of", "csv=p=0", path
    ]).decode().strip().split(",")
    w, h = int(probe[0]), int(probe[1])
    return w, h, bytearray(raw)


def write_png_rgba(path: str, width: int, height: int, rgba: bytearray) -> None:
    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    stride = width * 4
    # Filter type 0 per scanline (fast & lossless, great compression on repeating transparent border)
    raw = bytearray((stride + 1) * height)
    for y in range(height):
        src_off = y * stride
        dst_off = y * (stride + 1)
        raw[dst_off] = 0
        raw[dst_off + 1:dst_off + 1 + stride] = rgba[src_off:src_off + stride]

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    idat = zlib.compress(bytes(raw), level=6)
    out = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(out)


def parse_legacy_sprites(cpp_path: str) -> list[tuple[str, int, int, int, int]]:
    text = open(cpp_path, "r", encoding="utf-8").read()
    sprites = []
    for m in re.finditer(r'\{"([^"]+)",\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+)\}', text):
        sprites.append((m.group(1), int(m.group(2)), int(m.group(3)), int(m.group(4)), int(m.group(5))))
    return sprites


def blit_with_bleed(atlas: bytearray, cell_idx: int, src: bytearray, sw: int, sh: int, bleed: int) -> tuple[int, int, int, int]:
    cx = (cell_idx % COLS) * CELL
    cy = (cell_idx // COLS) * CELL
    ox = cx + (CELL - sw) // 2
    oy = cy + (CELL - sh) // 2
    for y in range(sh):
        dst_off = ((oy + y) * ATLAS_W + ox) * 4
        src_off = y * sw * 4
        atlas[dst_off:dst_off + sw * 4] = src[src_off:src_off + sw * 4]
    # 1..bleed px edge replication so linear sampling never leaks neighboring cells
    for b in range(1, bleed + 1):
        # Top & bottom rows
        if oy - b >= cy:
            d0 = ((oy - b) * ATLAS_W + ox) * 4
            s0 = (oy * ATLAS_W + ox) * 4
            atlas[d0:d0 + sw * 4] = atlas[s0:s0 + sw * 4]
        if oy + sh - 1 + b < cy + CELL:
            d0 = ((oy + sh - 1 + b) * ATLAS_W + ox) * 4
            s0 = ((oy + sh - 1) * ATLAS_W + ox) * 4
            atlas[d0:d0 + sw * 4] = atlas[s0:s0 + sw * 4]
    for y in range(max(cy, oy - bleed), min(cy + CELL, oy + sh + bleed)):
        left_px = atlas[(y * ATLAS_W + ox) * 4:(y * ATLAS_W + ox) * 4 + 4]
        right_px = atlas[(y * ATLAS_W + ox + sw - 1) * 4:(y * ATLAS_W + ox + sw - 1) * 4 + 4]
        for b in range(1, bleed + 1):
            if ox - b >= cx:
                d = (y * ATLAS_W + ox - b) * 4
                atlas[d:d + 4] = left_px
            if ox + sw - 1 + b < cx + CELL:
                d = (y * ATLAS_W + ox + sw - 1 + b) * 4
                atlas[d:d + 4] = right_px
    return ox, oy, sw, sh


def main() -> int:
    manifest = json.load(open(MANIFEST_PATH, "r", encoding="utf-8"))
    icon_root = os.path.join(REPO_ROOT, manifest["icon_root"])

    atlas = bytearray(ATLAS_W * ATLAS_H * 4)
    entries: list[tuple[str, int, int, int, int]] = []
    cell_idx = 0

    # 1. Preserve all legacy chrome/fallback sprites verbatim (skipped if already __ variant)
    legacy_sprites = [s for s in parse_legacy_sprites(LEGACY_CPP_PATH) if "__" not in s[0]]
    leg_w, leg_h, leg_rgba = decode_rgba_ffmpeg(LEGACY_PNG_PATH)
    for name, lx, ly, lw, lh in legacy_sprites:
        if cell_idx >= MAX_SLOTS:
            raise RuntimeError("Atlas full during legacy copy!")
        crop = bytearray(lw * lh * 4)
        for y in range(lh):
            s_off = ((ly + y) * leg_w + lx) * 4
            d_off = y * lw * 4
            crop[d_off:d_off + lw * 4] = leg_rgba[s_off:s_off + lw * 4]
        ox, oy, sw, sh = blit_with_bleed(atlas, cell_idx, crop, lw, lh, BLEED)
        entries.append((name, ox, oy, sw, sh))
        cell_idx += 1

    print(f"Preserved {len(legacy_sprites)} legacy sprites ({cell_idx} cells used).")

    # 2. Pack all real artist dual-suit + _pressed icons from icon_manifest.json
    packed_artist = 0
    for slot in manifest["slots"]:
        slot_id = slot["id"]
        for variant in ("classic", "classic_pressed", "symbiote", "symbiote_pressed"):
            rel = slot.get(variant)
            if not rel:
                continue
            full_path = os.path.join(icon_root, rel)
            if not os.path.isfile(full_path):
                print(f"WARNING: missing artist icon {slot_id}/{variant}: {rel}", file=sys.stderr)
                continue
            if cell_idx >= MAX_SLOTS:
                raise RuntimeError(f"Atlas full at {slot_id}/{variant}!")
            sw, sh, pixels = decode_rgba_ffmpeg(full_path, INNER, INNER)
            ox, oy, pw, ph = blit_with_bleed(atlas, cell_idx, pixels, sw, sh, BLEED)
            entries.append((f"{slot_id}__{variant}", ox, oy, pw, ph))
            cell_idx += 1
            packed_artist += 1

    print(f"Packed {packed_artist} artist dual-suit PNGs ({cell_idx}/{MAX_SLOTS} cells used).")

    write_png_rgba(OUT_PNG_PATH, ATLAS_W, ATLAS_H, atlas)
    png_bytes = os.path.getsize(OUT_PNG_PATH)
    print(f"Wrote {OUT_PNG_PATH} ({ATLAS_W}x{ATLAS_H} RGBA, {png_bytes / 1024:.1f} KiB)")

    lines = [
        "// Generated by scripts/touch/build_dual_suit_atlas.py from icon_manifest.json v2. Do not edit by hand.",
        '#include "touch/wos_touch_sprites.h"',
        "",
        "namespace wos::touch::wos_sprites {",
        "",
        f"const uint32_t kAtlasWidth = {ATLAS_W};",
        f"const uint32_t kAtlasHeight = {ATLAS_H};",
        "",
        "namespace {",
        "constexpr sprites::Sprite kSprites[] = {",
    ]
    for name, x, y, w, h in entries:
        lines.append(f'    {{"{name}", {x}, {y}, {w}, {h}}},')
    lines += [
        "};",
        "}  // namespace",
        "",
        "std::span<const sprites::Sprite> All() { return kSprites; }",
        "",
        "const sprites::Sprite* Find(std::string_view name) {",
        "  for (const sprites::Sprite& s : kSprites) {",
        "    if (s.name == name) return &s;",
        "  }",
        "  return nullptr;",
        "}",
        "",
        "}  // namespace wos::touch::wos_sprites",
        "",
    ]
    with open(OUT_CPP_PATH, "w", encoding="utf-8") as f:
        f.write("\n".join(lines))
    print(f"Wrote {OUT_CPP_PATH} ({len(entries)} sprite entries)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
