#!/usr/bin/env python3
"""Generate Android launcher mipmaps and adaptive icon foreground from a source image.

Supports Pillow (PIL), ffmpeg, or a C++ stb_image + zlib fallback when neither is installed.

Usage:
  python3 scripts/update_app_icon.py [path/to/icon.(jpg|png|webp)]
"""

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

DENSITIES = {
    "mdpi": 48,
    "hdpi": 72,
    "xhdpi": 96,
    "xxhdpi": 144,
    "xxxhdpi": 192,
}

BG_HEX = "#090B10"
BG_RGBA = (9, 11, 16, 255)


def write_png_rgba(path: Path, w: int, h: int, rgba_bytes: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    stride = w * 4
    raw = bytearray()
    for y in range(h):
        raw.append(0)  # filter type None
        raw.extend(rgba_bytes[y * stride : (y + 1) * stride])

    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    idat = zlib.compress(bytes(raw), 9)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")
    path.write_bytes(png)


def find_stb_dir(repo_root: Path) -> Path | None:
    candidates = [
        repo_root / "third_party" / "rexglue-sdk" / "thirdparty" / "stb",
        Path("/data/user/0/ai.antigem/files/home/refs/rexglue-sdk/thirdparty/stb"),
    ]
    for c in candidates:
        if (c / "stb_image.h").is_file():
            return c
    return None


def decode_with_stb(src: Path, repo_root: Path) -> tuple[int, int, bytes]:
    cxx = shutil.which("clang++") or shutil.which("g++")
    stb_dir = find_stb_dir(repo_root)
    if not cxx or not stb_dir:
        raise RuntimeError("Need Pillow, ffmpeg, or clang++/g++ with stb_image.h")

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        cpp = td_path / "decode.cpp"
        exe = td_path / "decode"
        raw_out = td_path / "out.rgba"
        cpp.write_text(
            '#define STB_IMAGE_IMPLEMENTATION\n'
            '#include "stb_image.h"\n'
            '#include <cstdio>\n'
            'int main(int argc, char** argv) {\n'
            '  int w = 0, h = 0, comp = 0;\n'
            '  unsigned char* px = stbi_load(argv[1], &w, &h, &comp, 4);\n'
            '  if (!px) return 1;\n'
            '  FILE* f = std::fopen(argv[2], "wb");\n'
            '  std::fwrite(&w, 4, 1, f);\n'
            '  std::fwrite(&h, 4, 1, f);\n'
            '  std::fwrite(px, 1, static_cast<size_t>(w) * h * 4, f);\n'
            '  std::fclose(f);\n'
            '  stbi_image_free(px);\n'
            '  return 0;\n'
            '}\n'
        )
        subprocess.run([cxx, "-O2", f"-I{stb_dir}", str(cpp), "-o", str(exe)], check=True)
        subprocess.run([str(exe), str(src), str(raw_out)], check=True)
        data = raw_out.read_bytes()
        w, h = struct.unpack("<II", data[:8])
        return w, h, data[8:]


def resample_rgba_box(
    src: bytes, sw: int, sh: int, dw: int, dh: int, cx: int, cy: int, cw: int, ch: int, bg: tuple[int, int, int, int], round_mask: bool, feather: bool
) -> bytes:
    """High-quality area-averaged supersampled resample onto a cw x ch RGBA canvas."""
    out = bytearray(cw * ch * 4)
    for idx in range(0, len(out), 4):
        out[idx : idx + 4] = bytes(bg)

    feather_x = max(2.0, dw * 0.08) if feather else 0.0
    feather_y = max(2.0, dh * 0.06) if feather else 0.0
    def smoothstep(edge0: float, edge1: float, x: float) -> float:
        if edge1 <= edge0:
            return 1.0
        t = max(0.0, min(1.0, (x - edge0) / (edge1 - edge0)))
        return t * t * (3.0 - 2.0 * t)

    for dy in range(dh):
        oy = cy + dy
        if oy < 0 or oy >= ch:
            continue
        vy = (smoothstep(0.0, feather_y, float(dy)) * smoothstep(0.0, feather_y, float(dh - 1 - dy))) if feather else 1.0
        for dx in range(dw):
            ox = cx + dx
            if ox < 0 or ox >= cw:
                continue
            vx = (smoothstep(0.0, feather_x, float(dx)) * smoothstep(0.0, feather_x, float(dw - 1 - dx))) if feather else 1.0
            blend = vx * vy
            ar = ag = ab = aa = 0.0
            for sy_i in range(3):
                fy = ((dy + (sy_i + 0.5) / 3.0) / dh) * sh - 0.5
                y0 = max(0, min(sh - 1, int(fy)))
                y1 = max(0, min(sh - 1, y0 + 1))
                wy = max(0.0, min(1.0, fy - y0))
                for sx_i in range(3):
                    fx = ((dx + (sx_i + 0.5) / 3.0) / dw) * sw - 0.5
                    x0 = max(0, min(sw - 1, int(fx)))
                    x1 = max(0, min(sw - 1, x0 + 1))
                    wx = max(0.0, min(1.0, fx - x0))
                    i00 = (y0 * sw + x0) * 4
                    i10 = (y0 * sw + x1) * 4
                    i01 = (y1 * sw + x0) * 4
                    i11 = (y1 * sw + x1) * 4
                    for c, acc in enumerate((0, 1, 2, 3)):
                        v0 = src[i00 + c] * (1.0 - wx) + src[i10 + c] * wx
                        v1 = src[i01 + c] * (1.0 - wx) + src[i11 + c] * wx
                        v = v0 * (1.0 - wy) + v1 * wy
                        if acc == 0:
                            ar += v
                        elif acc == 1:
                            ag += v
                        elif acc == 2:
                            ab += v
                        else:
                            aa += v
            ar /= 9.0
            ag /= 9.0
            ab /= 9.0
            aa = (aa / 9.0) * blend
            src_a = aa / 255.0
            o = (oy * cw + ox) * 4
            out[o] = max(0, min(255, int(round(ar * src_a + bg[0] * (1.0 - src_a)))))
            out[o + 1] = max(0, min(255, int(round(ag * src_a + bg[1] * (1.0 - src_a)))))
            out[o + 2] = max(0, min(255, int(round(ab * src_a + bg[2] * (1.0 - src_a)))))
            out[o + 3] = max(0, min(255, int(round(aa + bg[3] * (1.0 - src_a)))))

    if round_mask:
        half = cw * 0.5
        rad = cw * 0.47
        for y in range(ch):
            for x in range(cw):
                dist = ((x + 0.5 - half) ** 2 + (y + 0.5 - half) ** 2) ** 0.5
                cov = max(0.0, min(1.0, rad + 0.75 - dist))
                o = (y * cw + x) * 4
                out[o + 3] = int(round(out[o + 3] * cov))
    return bytes(out)


def generate_with_stb(src: Path, res_dir: Path, repo_root: Path) -> None:
    sw, sh, src_rgba = decode_with_stb(src, repo_root)

    # Adaptive icon foreground: 432x432 transparent canvas, 296px safe area (~68.5%)
    # with subtle edge feathering so logo + eyes stay clear inside any adaptive mask.
    scale_fg = min(296.0 / sw, 296.0 / sh)
    fw = max(1, int(round(sw * scale_fg)))
    fh = max(1, int(round(sh * scale_fg)))
    fg_rgba = resample_rgba_box(
        src_rgba, sw, sh, fw, fh, (432 - fw) // 2, (432 - fh) // 2, 432, 432, (0, 0, 0, 0), False, True
    )
    write_png_rgba(res_dir / "drawable-nodpi" / "ic_launcher_foreground.png", 432, 432, fg_rgba)

    is_square = abs(sw - sh) <= 2
    for density, px in DENSITIES.items():
        mip_dir = res_dir / f"mipmap-{density}"
        scale_sq = min(float(px) / sw, float(px) / sh)
        iw = max(1, int(round(sw * scale_sq)))
        ih = max(1, int(round(sh * scale_sq)))
        sq_rgba = resample_rgba_box(
            src_rgba, sw, sh, iw, ih, (px - iw) // 2, (px - ih) // 2, px, px, BG_RGBA, False, not is_square
        )
        write_png_rgba(mip_dir / "ic_launcher.png", px, px, sq_rgba)

        inner = float(px) if is_square else px * 0.88
        scale_rd = min(inner / sw, inner / sh)
        rw = max(1, int(round(sw * scale_rd)))
        rh = max(1, int(round(sh * scale_rd)))
        rd_rgba = resample_rgba_box(
            src_rgba, sw, sh, rw, rh, (px - rw) // 2, (px - rh) // 2, px, px, BG_RGBA, True, not is_square
        )
        write_png_rgba(mip_dir / "ic_launcher_round.png", px, px, rd_rgba)


def generate_with_ffmpeg(src: Path, res_dir: Path) -> None:
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise RuntimeError("ffmpeg not found")

    fg_out = res_dir / "drawable-nodpi" / "ic_launcher_foreground.png"
    fg_out.parent.mkdir(parents=True, exist_ok=True)
    safe = 276
    vf_fg = (
        f"scale={safe}:{safe}:force_original_aspect_ratio=decrease:flags=lanczos,"
        f"format=rgba,"
        f"pad=432:432:(ow-iw)/2:(oh-ih)/2:color=0x00000000"
    )
    subprocess.run([ffmpeg, "-y", "-v", "error", "-i", str(src), "-vf", vf_fg, str(fg_out)], check=True)

    for density, px in DENSITIES.items():
        mip_dir = res_dir / f"mipmap-{density}"
        mip_dir.mkdir(parents=True, exist_ok=True)
        sq_out = mip_dir / "ic_launcher.png"
        vf_sq = (
            f"scale={px}:{px}:force_original_aspect_ratio=decrease:flags=lanczos,"
            f"pad={px}:{px}:(ow-iw)/2:(oh-ih)/2:color={BG_HEX}"
        )
        subprocess.run([ffmpeg, "-y", "-v", "error", "-i", str(src), "-vf", vf_sq, str(sq_out)], check=True)

        rd_out = mip_dir / "ic_launcher_round.png"
        inner = max(16, int(round(px * 0.88)))
        r = px * 0.47
        vf_rd = (
            f"scale={inner}:{inner}:force_original_aspect_ratio=decrease:flags=lanczos,"
            f"pad={px}:{px}:(ow-iw)/2:(oh-ih)/2:color={BG_HEX},"
            f"format=rgba,"
            f"geq=r='r(X,Y)':g='g(X,Y)':b='b(X,Y)':"
            f"a='if(lte(hypot(X-{px/2.0},Y-{px/2.0}),{r-0.8}),255,"
            f"if(lte(hypot(X-{px/2.0},Y-{px/2.0}),{r+0.8}),"
            f"255*({r+0.8}-hypot(X-{px/2.0},Y-{px/2.0}))/1.6,0))'"
        )
        subprocess.run([ffmpeg, "-y", "-v", "error", "-i", str(src), "-vf", vf_rd, str(rd_out)], check=True)


def generate_with_pil(src: Path, res_dir: Path) -> None:
    from PIL import Image, ImageDraw  # type: ignore

    im = Image.open(src).convert("RGBA")

    def fit_on_canvas(size: int, fill_rgba: tuple[int, int, int, int], content_size: int):
        canvas = Image.new("RGBA", (size, size), fill_rgba)
        scale = min(content_size / im.width, content_size / im.height)
        nw = max(1, int(round(im.width * scale)))
        nh = max(1, int(round(im.height * scale)))
        resized = im.resize((nw, nh), Image.Resampling.LANCZOS)
        canvas.alpha_composite(resized, ((size - nw) // 2, (size - nh) // 2))
        return canvas

    fg_out = res_dir / "drawable-nodpi" / "ic_launcher_foreground.png"
    fg_out.parent.mkdir(parents=True, exist_ok=True)
    fit_on_canvas(432, (0, 0, 0, 0), 276).save(fg_out, "PNG")

    for density, px in DENSITIES.items():
        mip_dir = res_dir / f"mipmap-{density}"
        mip_dir.mkdir(parents=True, exist_ok=True)
        fit_on_canvas(px, BG_RGBA, px).save(mip_dir / "ic_launcher.png", "PNG")

        rnd = fit_on_canvas(px, BG_RGBA, int(round(px * 0.88)))
        mask_big = Image.new("L", (px * 4, px * 4), 0)
        ImageDraw.Draw(mask_big).ellipse(
            (int(px * 0.12), int(px * 0.12), int(px * 3.88), int(px * 3.88)), fill=255
        )
        rnd.putalpha(mask_big.resize((px, px), Image.Resampling.LANCZOS))
        rnd.save(mip_dir / "ic_launcher_round.png", "PNG")


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    res_dir = repo_root / "android" / "app" / "src" / "main" / "res"

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "image",
        nargs="?",
        default=str(repo_root / "icons and stuff" / "app_icon.png"),
        help="Path to the source icon image",
    )
    args = parser.parse_args()
    src = Path(args.image)
    if not src.is_file():
        print(f"error: source icon not found: {src}", file=sys.stderr)
        return 1

    try:
        import PIL  # noqa: F401

        generate_with_pil(src, res_dir)
    except ImportError:
        if shutil.which("ffmpeg"):
            generate_with_ffmpeg(src, res_dir)
        else:
            generate_with_stb(src, res_dir, repo_root)

    print(f"Updated Android launcher icons in {res_dir} from {src}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
