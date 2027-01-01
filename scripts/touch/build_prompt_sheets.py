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


def draw_menu_disc(dst: bytearray, dw: int, dh: int, cx: int, cy: int, rad: int, glyph: str) -> None:
    """Draws a crisp glossy blue-slate circular UI button matching the artist pack (NO Spidey actions)."""
    for y in range(max(0, cy - rad - 3), min(dh, cy + rad + 3)):
        for x in range(max(0, cx - rad - 3), min(dw, cx + rad + 3)):
            dx = (x + 0.5) - cx
            dy = (y + 0.5) - cy
            d = math.hypot(dx, dy)
            if d > rad + 1.5:
                continue
            di = (y * dw + x) * 4
            if d > rad - 1.5:
                alpha = max(0.0, min(1.0, (rad + 1.5 - d) / 3.0)) * 255.0
                cr, cg, cb = 192, 204, 218
            elif d > rad - 5.5:
                alpha = 255.0
                cr, cg, cb = 205, 216, 230
            else:
                alpha = 255.0
                t = max(0.0, min(1.0, (dy + rad) / max(1.0, float(rad * 2))))
                cr = int(52 + (28 - 52) * t)
                cg = int(76 + (48 - 76) * t)
                cb = int(132 + (96 - 132) * t)
                if t < 0.45:
                    g = (1.0 - t / 0.45) * 0.28
                    cr = min(255, int(cr + 255 * g))
                    cg = min(255, int(cg + 255 * g))
                    cb = min(255, int(cb + 255 * g))
            nx = dx / max(1.0, float(rad))
            ny = dy / max(1.0, float(rad))
            on_glyph = False
            if glyph == "check":  # A = Select / Confirm / Purchase
                # Two crisp line segments: (-0.34, 0.04)->(-0.08, 0.30)->(0.38, -0.26)
                def seg(ax, ay, bx, by):
                    vx, vy = bx - ax, by - ay
                    t2 = max(0.0, min(1.0, ((nx - ax) * vx + (ny - ay) * vy) / (vx * vx + vy * vy)))
                    return math.hypot(nx - (ax + t2 * vx), ny - (ay + t2 * vy))
                on_glyph = min(seg(-0.34, 0.04, -0.08, 0.30), seg(-0.08, 0.30, 0.38, -0.26)) < 0.115
            elif glyph == "back":  # B = Back / Exit (crisp left return arrow)
                def seg(ax, ay, bx, by):
                    vx, vy = bx - ax, by - ay
                    t2 = max(0.0, min(1.0, ((nx - ax) * vx + (ny - ay) * vy) / (vx * vx + vy * vy)))
                    return math.hypot(nx - (ax + t2 * vx), ny - (ay + t2 * vy))
                on_glyph = (
                    seg(-0.34, -0.08, 0.24, -0.08) < 0.095 or
                    seg(-0.34, -0.08, -0.10, -0.30) < 0.095 or
                    seg(-0.34, -0.08, -0.10, 0.14) < 0.095 or
                    seg(0.24, -0.08, 0.24, 0.24) < 0.095 or
                    seg(-0.18, 0.24, 0.24, 0.24) < 0.095
                )
            elif glyph == "x":  # X = Action
                def seg(ax, ay, bx, by):
                    vx, vy = bx - ax, by - ay
                    t2 = max(0.0, min(1.0, ((nx - ax) * vx + (ny - ay) * vy) / (vx * vx + vy * vy)))
                    return math.hypot(nx - (ax + t2 * vx), ny - (ay + t2 * vy))
                on_glyph = min(seg(-0.28, -0.28, 0.28, 0.28), seg(0.28, -0.28, -0.28, 0.28)) < 0.115
            elif glyph == "disk":  # Y = Storage Device / Save / Auto-Upg (matches [💾] UI pill!)
                # Outer floppy body with beveled top-right corner
                in_body = (-0.34 < nx < 0.34) and (-0.34 < ny < 0.34) and (nx - ny < 0.56)
                # Top metal shutter cutout (dark hole)
                in_shutter_hole = (-0.18 < nx < 0.14) and (-0.34 < ny < -0.10)
                in_shutter_slot = (0.01 < nx < 0.09) and (-0.30 < ny < -0.14)
                # Bottom white label recess outline
                in_label_bg = (-0.22 < nx < 0.22) and (0.04 < ny < 0.30)
                in_label_line = (-0.16 < nx < 0.16) and (0.12 < ny < 0.16 or 0.21 < ny < 0.25)
                on_glyph = (in_body and not (in_shutter_hole and not in_shutter_slot)
                            and not (in_label_bg and not in_label_line))
            elif glyph == "prev_tab":  # LT = < Tab
                def seg(ax, ay, bx, by):
                    vx, vy = bx - ax, by - ay
                    t2 = max(0.0, min(1.0, ((nx - ax) * vx + (ny - ay) * vy) / (vx * vx + vy * vy)))
                    return math.hypot(nx - (ax + t2 * vx), ny - (ay + t2 * vy))
                on_glyph = min(seg(0.18, -0.34, -0.22, 0.0), seg(-0.22, 0.0, 0.18, 0.34)) < 0.115
            elif glyph == "next_tab":  # RT = Tab >
                def seg(ax, ay, bx, by):
                    vx, vy = bx - ax, by - ay
                    t2 = max(0.0, min(1.0, ((nx - ax) * vx + (ny - ay) * vy) / (vx * vx + vy * vy)))
                    return math.hypot(nx - (ax + t2 * vx), ny - (ay + t2 * vy))
                on_glyph = min(seg(-0.18, -0.34, 0.22, 0.0), seg(0.22, 0.0, -0.18, 0.34)) < 0.115
            elif glyph == "prev_sub":  # LB = |<
                def seg(ax, ay, bx, by):
                    vx, vy = bx - ax, by - ay
                    t2 = max(0.0, min(1.0, ((nx - ax) * vx + (ny - ay) * vy) / (vx * vx + vy * vy)))
                    return math.hypot(nx - (ax + t2 * vx), ny - (ay + t2 * vy))
                on_glyph = min(
                    seg(-0.28, -0.32, -0.28, 0.32),
                    seg(0.28, -0.30, -0.06, 0.0),
                    seg(-0.06, 0.0, 0.28, 0.30),
                ) < 0.10
            elif glyph == "next_sub":  # RB = >|
                def seg(ax, ay, bx, by):
                    vx, vy = bx - ax, by - ay
                    t2 = max(0.0, min(1.0, ((nx - ax) * vx + (ny - ay) * vy) / (vx * vx + vy * vy)))
                    return math.hypot(nx - (ax + t2 * vx), ny - (ay + t2 * vy))
                on_glyph = min(
                    seg(0.28, -0.32, 0.28, 0.32),
                    seg(-0.28, -0.30, 0.06, 0.0),
                    seg(0.06, 0.0, -0.28, 0.30),
                ) < 0.10
            elif glyph == "l3":  # L3 = simple vertical ring + L dot
                ring = abs(math.hypot(nx, ny) - 0.30) < 0.08
                on_glyph = ring or (abs(nx + 0.06) < 0.06 and -0.16 < ny < 0.16) or (abs(ny - 0.12) < 0.055 and -0.12 < nx < 0.10)
            elif glyph == "r3":  # R3 = crisp crosshair dot
                ring = abs(math.hypot(nx, ny) - 0.30) < 0.08
                on_glyph = ring or math.hypot(nx, ny) < 0.12
            if on_glyph:
                cr, cg, cb = 246, 250, 255
            dst[di] = cr
            dst[di + 1] = cg
            dst[di + 2] = cb
            dst[di + 3] = int(alpha)


def pack_with_tail(img: bytearray) -> bytes:
    base = encode_level_tiled_dxt5(img, 256, 256)
    mw, mh, m1 = downsample_box2x(img, 256, 256)
    mip1 = encode_level_tiled_dxt5(m1, mw, mh)
    mw2, mh2, m2 = downsample_box2x(m1, mw, mh)
    tail = bytearray(16384)
    m2_enc = encode_level_tiled_dxt5(m2, mw2, mh2)
    tail[:min(len(m2_enc), 16384)] = m2_enc[:min(len(m2_enc), 16384)]
    return base + mip1 + bytes(tail)


def pack_no_tail(img: bytearray) -> bytes:
    base = encode_level_tiled_dxt5(img, 256, 256)
    mw, mh, m1 = downsample_box2x(img, 256, 256)
    mip1 = encode_level_tiled_dxt5(m1, mw, mh)
    return base + mip1


def build_sheet1() -> tuple[bytearray, bytes]:
    # Gameplay Face buttons A/B/X/Y (98304 bytes) — ZERO duplicates, crisp real artist icons!
    img = bytearray(256 * 256 * 4)
    blit_alpha(img, 256, 256, load_rgba("BLUE/attack/punch.png", 122, 122), 122, 122, 3, 3)         # X (TL)
    blit_alpha(img, 256, 256, load_rgba("BLUE/attack/web attack.png", 122, 122), 122, 122, 131, 3)   # Y (TR) - Web-Strike!
    blit_alpha(img, 256, 256, load_rgba("BLUE/jump.png", 122, 122), 122, 122, 3, 131)                # A (BL) - Jump!
    blit_alpha(img, 256, 256, load_rgba("BLUE/attack/webshoot.png", 122, 122), 122, 122, 131, 131)   # B (BR) - Web Shot!
    return img, pack_with_tail(img)


def build_sheet2() -> tuple[bytearray, bytes]:
    # Gameplay L3 (Suit), R3 (Aim/Camera), D-Pad, Start (Pause), Back (Map) (81920 bytes)
    img = bytearray(256 * 256 * 4)
    blit_alpha(img, 256, 256, load_rgba("BLUE/switch to symbiote.png", 122, 122), 122, 122, 3, 3)    # L3 (TL)
    blit_alpha(img, 256, 256, load_rgba("BLUE/aim/aim.png", 122, 122), 122, 122, 131, 3)             # R3 (TR)
    blit_alpha(img, 256, 256, load_rgba("BLUE/joy bg.png", 122, 122), 122, 122, 3, 131)              # D-Pad (BL)
    draw_glossy_pill(img, 256, 256, 146, 136, 240, 188, "pause")                                     # Start
    draw_glossy_pill(img, 256, 256, 146, 196, 240, 248, "map")                                       # Back
    return img, pack_no_tail(img)


def build_sheet3() -> tuple[bytearray, bytes]:
    # Gameplay Triggers LT (Spider-Sense eyes) / RT (Web Swing) (81920 bytes)
    img = bytearray(256 * 256 * 4)
    blit_alpha(img, 256, 256, load_rgba("BLUE/spiderman eyes focus.png", 124, 124), 124, 124, 2, 66) # LT
    blit_alpha(img, 256, 256, load_rgba("BLUE/swing.png", 124, 124), 124, 124, 130, 66)              # RT - Real Swing!
    return img, pack_no_tail(img)


def build_sheet4() -> tuple[bytearray, bytes]:
    # Gameplay Bumpers LB (Wall-Run / Sprint) / RB (Shield / Block) (81920 bytes)
    img = bytearray(256 * 256 * 4)
    blit_alpha(img, 256, 256, load_rgba("Update2/Blue/run in building.png", 122, 122), 122, 122, 67, 3)  # LB
    blit_alpha(img, 256, 256, load_rgba("BLUE/attack/shield.png", 122, 122), 122, 122, 67, 131)          # RB
    return img, pack_no_tail(img)


def build_symbiote_sheet1() -> tuple[bytearray, bytes]:
    # Black Suit / Symbiote gameplay Face buttons A/B/X/Y using RED'S/ artist icons.
    img = bytearray(256 * 256 * 4)
    blit_alpha(img, 256, 256, load_rgba("RED'S/attack/punch.png", 122, 122), 122, 122, 3, 3)
    blit_alpha(img, 256, 256, load_rgba("RED'S/attack/web attack.png", 122, 122), 122, 122, 131, 3)
    blit_alpha(img, 256, 256, load_rgba("RED'S/swing and jump/symbiote jump.png", 122, 122), 122, 122, 3, 131)
    blit_alpha(img, 256, 256, load_rgba("RED'S/attack/web.png", 122, 122), 122, 122, 131, 131)
    return img, pack_with_tail(img)


def build_symbiote_sheet2() -> tuple[bytearray, bytes]:
    # Symbiote L3 (suit switch), R3 (aim lock), D-Pad, Start/Back glossy pills.
    img = bytearray(256 * 256 * 4)
    blit_alpha(img, 256, 256, load_rgba("RED'S/change to normal suit.png", 122, 122), 122, 122, 3, 3)
    blit_alpha(img, 256, 256, load_rgba("RED'S/Aim/aim lock.png", 122, 122), 122, 122, 131, 3)
    blit_alpha(img, 256, 256, load_rgba("RED'S/joy bg.png", 122, 122), 122, 122, 3, 131)
    draw_glossy_pill(img, 256, 256, 146, 136, 240, 188, "pause")
    draw_glossy_pill(img, 256, 256, 146, 196, 240, 248, "map")
    return img, pack_no_tail(img)


def build_symbiote_sheet3() -> tuple[bytearray, bytes]:
    # Symbiote LT (eyes / Spider-Sense) / RT (swing).
    img = bytearray(256 * 256 * 4)
    blit_alpha(img, 256, 256, load_rgba("RED'S/Aim/eyes.png", 124, 124), 124, 124, 2, 66)
    blit_alpha(img, 256, 256, load_rgba("RED'S/swing and jump/swing.png", 124, 124), 124, 124, 130, 66)
    return img, pack_no_tail(img)


def build_symbiote_sheet4() -> tuple[bytearray, bytes]:
    # Symbiote LB (wall run) / RB (symbiote shield).
    img = bytearray(256 * 256 * 4)
    blit_alpha(img, 256, 256, load_rgba("Update2/run in building.png", 122, 122), 122, 122, 67, 3)
    blit_alpha(img, 256, 256, load_rgba("RED'S/attack/symbiote shield.png", 122, 122), 122, 122, 67, 131)
    return img, pack_no_tail(img)


def build_menu_sheet1() -> tuple[bytearray, bytes]:
    # Menu Face buttons: X, Y(Storage Disk), A(Select/Confirm), B(Back/Exit) — NO Spidey actions!
    img = bytearray(256 * 256 * 4)
    draw_menu_disc(img, 256, 256, 64, 64, 58, "x")
    draw_menu_disc(img, 256, 256, 192, 64, 58, "disk")
    draw_menu_disc(img, 256, 256, 64, 192, 58, "check")
    draw_menu_disc(img, 256, 256, 192, 192, 58, "back")
    return img, pack_with_tail(img)


def build_menu_sheet2() -> tuple[bytearray, bytes]:
    # Menu L3, R3, D-Pad, Pause, Map — clean neutral UI glyphs!
    img = bytearray(256 * 256 * 4)
    draw_menu_disc(img, 256, 256, 64, 64, 58, "l3")
    draw_menu_disc(img, 256, 256, 192, 64, 58, "r3")
    blit_alpha(img, 256, 256, load_rgba("BLUE/joy bg.png", 122, 122), 122, 122, 3, 131)
    draw_glossy_pill(img, 256, 256, 146, 136, 240, 188, "pause")
    draw_glossy_pill(img, 256, 256, 146, 196, 240, 248, "map")
    return img, pack_no_tail(img)


def build_menu_sheet3() -> tuple[bytearray, bytes]:
    # Menu LT / RT tabs (< Tab / Tab >) — NO Web-Swing in Pause/Upgrades!
    img = bytearray(256 * 256 * 4)
    draw_menu_disc(img, 256, 256, 64, 128, 58, "prev_tab")
    draw_menu_disc(img, 256, 256, 192, 128, 58, "next_tab")
    return img, pack_no_tail(img)


def build_menu_sheet4() -> tuple[bytearray, bytes]:
    # Menu LB / RB sub-tabs (|< / >|) — NO Wall-Run/Shield in Upgrades/Missions!
    img = bytearray(256 * 256 * 4)
    draw_menu_disc(img, 256, 256, 128, 64, 58, "prev_sub")
    draw_menu_disc(img, 256, 256, 128, 192, 58, "next_sub")
    return img, pack_no_tail(img)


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
    gp_builders = [
        ("kGameplaySheet1", 0xfce657b5dab946f0, build_sheet1),
        ("kGameplaySheet2", 0xa3bd42c852159375, build_sheet2),
        ("kGameplaySheet3", 0xee16d1066be2cf83, build_sheet3),
        ("kGameplaySheet4", 0x1bc1a9ad3707075f, build_sheet4),
    ]
    menu_builders = [
        ("kMenuSheet1", 0xfce657b5dab946f0, build_menu_sheet1),
        ("kMenuSheet2", 0xa3bd42c852159375, build_menu_sheet2),
        ("kMenuSheet3", 0xee16d1066be2cf83, build_menu_sheet3),
        ("kMenuSheet4", 0x1bc1a9ad3707075f, build_menu_sheet4),
    ]
    symbiote_builders = [
        ("kSymbioteSheet1", 0xfce657b5dab946f0, build_symbiote_sheet1),
        ("kSymbioteSheet2", 0xa3bd42c852159375, build_symbiote_sheet2),
        ("kSymbioteSheet3", 0xee16d1066be2cf83, build_symbiote_sheet3),
        ("kSymbioteSheet4", 0x1bc1a9ad3707075f, build_symbiote_sheet4),
    ]
    out_lines = [
        "// Generated by scripts/touch/build_prompt_sheets.py (exact Xenos-tiled DXT5).",
        "// Three context sheets sharing guest texture hashes:",
        "//   mode 1 (Gameplay Classic): real non-neon WebOfShadows BLUE action icons.",
        "//   mode 2 (Menus):            clean glossy blue-slate UI navigation glyphs (NO swing/jump in menus!).",
        "//   mode 3 (Gameplay Symbiote): RED'S/ Black Suit action icons matching on-screen buttons.",
        '#include "gpu/touch_prompt_sheets.h"',
        "",
        "namespace eot::gpu {",
        "namespace {",
    ]
    gp_meta = []
    for name, hsh, fn in gp_builders:
        img, blob = fn()
        write_png(os.path.join(PREVIEW_DIR, f"{name}.png"), 256, 256, img)
        out_lines.extend(fmt_c_array(name, blob))
        gp_meta.append((name, hsh, len(blob)))
        print(f"Built {name}: {len(blob)} bytes (hash 0x{hsh:016x})")

    menu_meta = []
    for name, hsh, fn in menu_builders:
        img, blob = fn()
        write_png(os.path.join(PREVIEW_DIR, f"{name}.png"), 256, 256, img)
        out_lines.extend(fmt_c_array(name, blob))
        menu_meta.append((name, hsh, len(blob)))
        print(f"Built {name}: {len(blob)} bytes (hash 0x{hsh:016x})")

    symbiote_meta = []
    for name, hsh, fn in symbiote_builders:
        img, blob = fn()
        write_png(os.path.join(PREVIEW_DIR, f"{name}.png"), 256, 256, img)
        out_lines.extend(fmt_c_array(name, blob))
        symbiote_meta.append((name, hsh, len(blob)))
        print(f"Built {name}: {len(blob)} bytes (hash 0x{hsh:016x})")

    out_lines.append("constexpr TouchPromptSheet kGameplaySheets[4] = {")
    for name, hsh, sz in gp_meta:
        out_lines.append(f"  {{0x{hsh:016x}ULL, {sz}u, {name}}},")
    out_lines.append("};")
    out_lines.append("constexpr TouchPromptSheet kMenuSheets[4] = {")
    for name, hsh, sz in menu_meta:
        out_lines.append(f"  {{0x{hsh:016x}ULL, {sz}u, {name}}},")
    out_lines.append("};")
    out_lines.append("constexpr TouchPromptSheet kSymbioteSheets[4] = {")
    for name, hsh, sz in symbiote_meta:
        out_lines.append(f"  {{0x{hsh:016x}ULL, {sz}u, {name}}},")
    out_lines += [
        "};",
        "}  // namespace",
        "",
        "bool IsPromptSheetHash(uint64_t hash) {",
        "  for (const auto& s : kGameplaySheets) if (s.hash == hash) return true;",
        "  return false;",
        "}",
        "",
        "const TouchPromptSheet* FindTouchPromptSheet(uint64_t hash, uint32_t size, int mode) {",
        "  const auto& table = (mode == 2) ? kMenuSheets",
        "                       : (mode == 3 ? kSymbioteSheets : kGameplaySheets);",
        "  for (const auto& s : table) if (s.hash == hash && s.size == size) return &s;",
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
