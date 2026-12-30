#!/usr/bin/env python3
"""
Regenerates src/gpu/native/renderer/src/gpu/touch_prompt_sheets.cpp (4 Xenos-tiled DXT5 256x256
in-game button-prompt sheets used in hints, tutorials, Main Menu, Pause Menu, and Upgrades)
using the REAL non-neon custom glossy artist icons from:
  Android touch control implementation/icons/WebOfShadows button/

Zero external Python dependencies: uses ffmpeg (lanczos) + fast Python DXT5 encoder + exact
Xenia/ReXGlue Xenos 2D tiling (16-bit big-endian swap).
"""

import math
import os
import struct
import subprocess
import zlib

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
ICON_ROOT = os.path.join(REPO_ROOT, "Android touch control implementation", "icons", "WebOfShadows button")
OUT_CPP = os.path.join(REPO_ROOT, "src", "gpu", "native", "renderer", "src", "gpu", "touch_prompt_sheets.cpp")
PREVIEW_DIR = os.path.join(os.environ.get("TMPDIR", "/tmp"), "prompt_sheets_new")


def load_rgba(rel_path: str, w: int, h: int) -> bytearray:
    full = os.path.join(ICON_ROOT, rel_path)
    if not os.path.isfile(full):
        raise FileNotFoundError(f"Missing icon: {full}")
    raw = subprocess.check_output([
        "ffmpeg", "-v", "error", "-i", full,
        "-vf", f"scale={w}:{h}:flags=lanczos+accurate_rnd",
        "-f", "rawvideo", "-pix_fmt", "rgba", "-"
    ])
    return bytearray(raw)


def blit_alpha(dst: bytearray, dw: int, dh: int, src: bytearray, sw: int, sh: int, ox: int, oy: int) -> None:
    for y in range(sh):
        dy = oy + y
        if dy < 0 or dy >= dh:
            continue
        for x in range(sw):
            dx = ox + x
            if dx < 0 or dx >= dw:
                continue
            si = (y * sw + x) * 4
            sa = src[si + 3]
            if sa == 0:
                continue
            di = (dy * dw + dx) * 4
            da = dst[di + 3]
            sa_f = sa / 255.0
            da_f = da / 255.0
            out_a = sa_f + da_f * (1.0 - sa_f)
            if out_a <= 1e-6:
                continue
            dst[di] = int(round((src[si] * sa_f + dst[di] * da_f * (1.0 - sa_f)) / out_a))
            dst[di + 1] = int(round((src[si + 1] * sa_f + dst[di + 1] * da_f * (1.0 - sa_f)) / out_a))
            dst[di + 2] = int(round((src[si + 2] * sa_f + dst[di + 2] * da_f * (1.0 - sa_f)) / out_a))
            dst[di + 3] = int(round(out_a * 255.0))


def draw_glossy_pill(dst: bytearray, dw: int, dh: int, x0: int, y0: int, x1: int, y1: int, glyph: str) -> None:
    """Draws a crisp glossy blue-slate rounded pill matching the artist pack (for Start/Back)."""
    w = x1 - x0
    h = y1 - y0
    r = min(w, h) * 0.30
    cx = (x0 + x1) * 0.5
    cy = (y0 + y1) * 0.5
    for y in range(y0, y1):
        for x in range(x0, x1):
            px = abs(x + 0.5 - cx) - (w * 0.5 - r - 2.0)
            py = abs(y + 0.5 - cy) - (h * 0.5 - r - 2.0)
            d = math.hypot(max(px, 0.0), max(py, 0.0)) + min(max(px, py), 0.0) - r
            if d > 1.5:
                continue
            di = (y * dw + x) * 4
            if d > -1.0:
                alpha = max(0.0, min(1.0, 1.5 - d)) * 255.0
                # Glossy gray bezel rim
                cr, cg, cb = 188, 198, 212
            elif d > -4.0:
                alpha = 255.0
                cr, cg, cb = 200, 210, 224
            else:
                alpha = 255.0
                t = (y - y0) / max(1.0, float(h))
                # Match BLUE artist button gradient
                cr = int(56 + (34 - 56) * t)
                cg = int(78 + (52 - 78) * t)
                cb = int(128 + (98 - 128) * t)
                if t < 0.48:
                    g = (1.0 - t / 0.48) * 0.25
                    cr = min(255, int(cr + 255 * g))
                    cg = min(255, int(cg + 255 * g))
                    cb = min(255, int(cb + 255 * g))
            # Overlay clean white glyph
            nx = (x + 0.5 - cx) / (w * 0.5)
            ny = (y + 0.5 - cy) / (h * 0.5)
            on_glyph = False
            if glyph == "pause":
                on_glyph = (abs(ny) < 0.42) and (0.10 < abs(nx) < 0.30)
            elif glyph == "map":
                if abs(nx) < 0.40 and abs(ny) < 0.42:
                    border = (abs(nx) > 0.30 or abs(ny) > 0.30)
                    fold = (abs(nx - (-0.13)) < 0.045) or (abs(nx - 0.13) < 0.045)
                    on_glyph = border or fold
            if on_glyph:
                cr, cg, cb = 246, 250, 255
            dst[di] = cr
            dst[di + 1] = cg
            dst[di + 2] = cb
            dst[di + 3] = int(alpha)


def downsample_box2x(src: bytearray, w: int, h: int) -> tuple[int, int, bytearray]:
    nw, nh = max(1, w // 2), max(1, h // 2)
    out = bytearray(nw * nh * 4)
    for y in range(nh):
        for x in range(nw):
            r = g = b = a = 0.0
            for dy in (0, 1):
                for dx in (0, 1):
                    si = ((y * 2 + dy) * w + (x * 2 + dx)) * 4
                    sa = src[si + 3]
                    r += src[si] * sa
                    g += src[si + 1] * sa
                    b += src[si + 2] * sa
                    a += sa
            di = (y * nw + x) * 4
            if a > 0.0:
                out[di] = int(round(r / a))
                out[di + 1] = int(round(g / a))
                out[di + 2] = int(round(b / a))
                out[di + 3] = int(round(a * 0.25))
    return nw, nh, out


def to_rgb565(r: int, g: int, b: int) -> int:
    return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)


def from_rgb565(c: int) -> tuple[int, int, int]:
    return (((c >> 11) & 31) * 255 // 31, ((c >> 5) & 63) * 255 // 63, (c & 31) * 255 // 31)


def encode_dxt5_block(block_rgba: list[tuple[int, int, int, int]]) -> bytes:
    alphas = [p[3] for p in block_rgba]
    a_min, a_max = min(alphas), max(alphas)
    if a_max == a_min:
        a0, a1 = a_max, a_min
        abits = 0
    else:
        a0, a1 = a_max, a_min
        palette_a = [a0, a1] + [((7 - i) * a0 + i * a1) // 7 for i in range(1, 7)]
        abits = 0
        for i, av in enumerate(alphas):
            best = 0
            best_d = 999
            for k, pa in enumerate(palette_a):
                d = abs(av - pa)
                if d < best_d:
                    best_d = d
                    best = k
            abits |= (best & 7) << (3 * i)

    # Color endpoints from opaque/visible texels
    vis = [p for p in block_rgba if p[3] > 8] or block_rgba
    rs = [p[0] for p in vis]; gs = [p[1] for p in vis]; bs = [p[2] for p in vis]
    r_min, r_max = min(rs), max(rs)
    g_min, g_max = min(gs), max(gs)
    b_min, b_max = min(bs), max(bs)
    c0 = to_rgb565(r_max, g_max, b_max)
    c1 = to_rgb565(r_min, g_min, b_min)
    if c0 < c1:
        c0, c1 = c1, c0
    r0, g0, b0 = from_rgb565(c0)
    r1, g1, b1 = from_rgb565(c1)
    if c0 == c1:
        cbits = 0
    else:
        pal = [
            (r0, g0, b0),
            (r1, g1, b1),
            ((2 * r0 + r1) // 3, (2 * g0 + g1) // 3, (2 * b0 + b1) // 3),
            ((r0 + 2 * r1) // 3, (g0 + 2 * g1) // 3, (b0 + 2 * b1) // 3),
        ]
        cbits = 0
        for i, (pr, pg, pb, pa) in enumerate(block_rgba):
            best = 0
            best_d = 10**9
            for k, (kr, kg, kb) in enumerate(pal):
                d = (pr - kr) ** 2 + (pg - kg) ** 2 + (pb - kb) ** 2
                if d < best_d:
                    best_d = d
                    best = k
            cbits |= (best & 3) << (2 * i)

    raw = bytearray(16)
    raw[0] = a0
    raw[1] = a1
    for i in range(6):
        raw[2 + i] = (abits >> (8 * i)) & 0xFF
    struct.pack_into("<HHI", raw, 8, c0, c1, cbits)
    # Xbox 360 16-bit endian swap
    out = bytearray(16)
    for i in range(0, 16, 2):
        out[i] = raw[i + 1]
        out[i + 1] = raw[i]
    return bytes(out)


def xenos_tiled_offset_2d(x: int, y: int, width: int, log2_bpp: int = 4) -> int:
    aligned_width = (width + 31) & ~31
    macro = ((x >> 5) + (y >> 5) * (aligned_width >> 5)) << (log2_bpp + 7)
    micro = ((x & 7) + ((y & 0xE) << 2)) << log2_bpp
    offset = macro + ((micro & ~0xF) << 1) + (micro & 0xF) + ((y & 1) << 4)
    return (((offset & ~0x1FF) << 3) + ((offset & 0x1C0) << 2) + (offset & 0x3F) +
            ((y & 0x10) << 7) + (((((y & 8) >> 2) + (x >> 3)) & 3) << 6))


def encode_level_tiled_dxt5(rgba: bytearray, w: int, h: int) -> bytes:
    bw, bh = max(1, (w + 3) // 4), max(1, (h + 3) // 4)
    pitch_blocks = (bw + 31) & ~31
    height_blocks = (bh + 31) & ~31
    buf = bytearray(pitch_blocks * height_blocks * 16)
    for by in range(bh):
        for bx in range(bw):
            blk = []
            for py in range(4):
                sy = min(h - 1, by * 4 + py)
                for px in range(4):
                    sx = min(w - 1, bx * 4 + px)
                    p = (sy * w + sx) * 4
                    blk.append((rgba[p], rgba[p + 1], rgba[p + 2], rgba[p + 3]))
            enc = encode_dxt5_block(blk)
            off = xenos_tiled_offset_2d(bx, by, bw, 4)
            buf[off:off + 16] = enc
    return bytes(buf)


def build_sheet1() -> tuple[bytearray, bytes]:
    # Face buttons A/B/X/Y (98304 bytes = 256x256 + 128x128 + packed mip tail)
    img = bytearray(256 * 256 * 4)
    blit_alpha(img, 256, 256, load_rgba("BLUE/attack/punch.png", 122, 122), 122, 122, 3, 3)         # X (TL)
    blit_alpha(img, 256, 256, load_rgba("update/zip2.png", 122, 122), 122, 122, 131, 3)              # Y (TR) - Web-Strike!
    blit_alpha(img, 256, 256, load_rgba("BLUE/jump alt.png", 122, 122), 122, 122, 3, 131)            # A (BL)
    blit_alpha(img, 256, 256, load_rgba("BLUE/attack/webshoot.png", 122, 122), 122, 122, 131, 131)   # B (BR)
    base = encode_level_tiled_dxt5(img, 256, 256)
    mw, mh, m1 = downsample_box2x(img, 256, 256)
    mip1 = encode_level_tiled_dxt5(m1, mw, mh)
    # 16KB mip tail (64x64 at offset 0 of tail matches xenos packed mip layout for 256x256 DXT5)
    mw2, mh2, m2 = downsample_box2x(m1, mw, mh)
    tail = bytearray(16384)
    m2_enc = encode_level_tiled_dxt5(m2, mw2, mh2)
    tail[:min(len(m2_enc), 16384)] = m2_enc[:min(len(m2_enc), 16384)]
    return img, base + mip1 + bytes(tail)


def build_sheet2() -> tuple[bytearray, bytes]:
    # L3 (Suit), R3 (Aim/Camera), D-Pad, Start (Pause), Back (Map) (81920 bytes)
    img = bytearray(256 * 256 * 4)
    blit_alpha(img, 256, 256, load_rgba("BLUE/switch to symbiote.png", 122, 122), 122, 122, 3, 3)    # L3 (TL)
    blit_alpha(img, 256, 256, load_rgba("BLUE/aim/aim.png", 122, 122), 122, 122, 131, 3)             # R3 (TR)
    blit_alpha(img, 256, 256, load_rgba("BLUE/joy bg.png", 122, 122), 122, 122, 3, 131)              # D-Pad (BL)
    draw_glossy_pill(img, 256, 256, 146, 136, 240, 188, "pause")                                     # Start
    draw_glossy_pill(img, 256, 256, 146, 196, 240, 248, "map")                                       # Back
    base = encode_level_tiled_dxt5(img, 256, 256)
    mw, mh, m1 = downsample_box2x(img, 256, 256)
    mip1 = encode_level_tiled_dxt5(m1, mw, mh)
    return img, base + mip1


def build_sheet3() -> tuple[bytearray, bytes]:
    # Triggers LT (Spider-Sense eyes) / RT (Web Swing) (81920 bytes)
    img = bytearray(256 * 256 * 4)
    blit_alpha(img, 256, 256, load_rgba("BLUE/spiderman eyes focus.png", 124, 124), 124, 124, 2, 66)        # LT
    blit_alpha(img, 256, 256, load_rgba("BLUE/swing different style.png", 124, 124), 124, 124, 130, 66)     # RT
    base = encode_level_tiled_dxt5(img, 256, 256)
    mw, mh, m1 = downsample_box2x(img, 256, 256)
    mip1 = encode_level_tiled_dxt5(m1, mw, mh)
    return img, base + mip1


def build_sheet4() -> tuple[bytearray, bytes]:
    # Bumpers LB (Wall-Run / Sprint) / RB (Shield / Block) (81920 bytes)
    img = bytearray(256 * 256 * 4)
    blit_alpha(img, 256, 256, load_rgba("Update2/Blue/run in building but simpler ( very recommended).png", 122, 122), 122, 122, 67, 3)   # LB
    blit_alpha(img, 256, 256, load_rgba("BLUE/attack/shield.png", 122, 122), 122, 122, 67, 131)                                            # RB
    base = encode_level_tiled_dxt5(img, 256, 256)
    mw, mh, m1 = downsample_box2x(img, 256, 256)
    mip1 = encode_level_tiled_dxt5(m1, mw, mh)
    return img, base + mip1


def write_png(path: str, w: int, h: int, rgba: bytearray) -> None:
    def chunk(t: bytes, d: bytes) -> bytes:
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    raw = bytearray((w * 4 + 1) * h)
    for y in range(h):
        raw[y * (w * 4 + 1)] = 0
        raw[y * (w * 4 + 1) + 1:(y + 1) * (w * 4 + 1)] = rgba[y * w * 4:(y + 1) * w * 4]
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + chunk(b"IEND", b""))


def fmt_c_array(name: str, data: bytes) -> list[str]:
    lines = [f"alignas(16) const uint8_t {name}[{len(data)}] = {{"]
    for i in range(0, len(data), 24):
        chunk = data[i:i + 24]
        lines.append("  " + ",".join(f"0x{b:02x}" for b in chunk) + ",")
    lines.append("};")
    return lines


def main() -> int:
    os.makedirs(PREVIEW_DIR, exist_ok=True)
    builders = [
        ("kTouchSheet1", 0xfce657b5dab946f0, build_sheet1),
        ("kTouchSheet2", 0xa3bd42c852159375, build_sheet2),
        ("kTouchSheet3", 0xee16d1066be2cf83, build_sheet3),
        ("kTouchSheet4", 0x1bc1a9ad3707075f, build_sheet4),
    ]
    out_lines = [
        "// Generated by scripts/touch/build_prompt_sheets.py (exact Xenos-tiled DXT5).",
        "// Built from REAL non-neon custom glossy WebOfShadows button icons so hints, tutorials,",
        "// Main Menu, Pause Menu, and Upgrades match on-screen touch controls 1:1.",
        '#include "gpu/touch_prompt_sheets.h"',
        "",
        "namespace eot::gpu {",
        "namespace {",
    ]
    meta = []
    for name, hsh, fn in builders:
        img, blob = fn()
        write_png(os.path.join(PREVIEW_DIR, f"{name}.png"), 256, 256, img)
        out_lines.extend(fmt_c_array(name, blob))
        meta.append((name, hsh, len(blob)))
        print(f"Built {name}: {len(blob)} bytes (hash 0x{hsh:016x})")

    out_lines.append("constexpr TouchPromptSheet kSheets[4] = {")
    for name, hsh, sz in meta:
        out_lines.append(f"  {{0x{hsh:016x}ULL, {sz}u, {name}}},")
    out_lines += [
        "};",
        "}  // namespace",
        "",
        "bool IsPromptSheetHash(uint64_t hash) {",
        "  for (const auto& s : kSheets) if (s.hash == hash) return true;",
        "  return false;",
        "}",
        "",
        "const TouchPromptSheet* FindTouchPromptSheet(uint64_t hash, uint32_t size) {",
        "  for (const auto& s : kSheets) if (s.hash == hash && s.size == size) return &s;",
        "  return nullptr;",
        "}",
        "",
        "}  // namespace eot::gpu",
        "",
    ]
    with open(OUT_CPP, "w", encoding="utf-8") as f:
        f.write("\n".join(out_lines))
    print(f"Wrote {OUT_CPP}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
