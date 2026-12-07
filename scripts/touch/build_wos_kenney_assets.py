#!/usr/bin/env python3
"""Refreshes third_party/kenney-mobile-controls/ from all three Kenney archives
(mobile-controls-1.zip, kenney_game-icons.zip, kenney_input-prompts_1.5.zip) by
rasterizing their vector SVGs cleanly at high DPI (256px buttons/icons, 512px
joystick/D-pad pads) plus matching 256px Web of Shadows vector action icons.

Zero external dependencies beyond Python's standard library (pure-Python analytical
supersampled SVG vector rasterizer), so it reproduces identically everywhere:
  python3 scripts/touch/build_wos_kenney_assets.py
"""

from __future__ import annotations

import math
import pathlib
import re
import struct
import xml.etree.ElementTree as ET
import zipfile
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
MC_ZIP = ROOT / "mobile-controls-1.zip"
GI_ZIP = ROOT / "kenney_game-icons.zip"
IP_ZIP = ROOT / "kenney_input-prompts_1.5.zip"
DEST = ROOT / "third_party" / "kenney-mobile-controls"

VECTOR_STYLE_G = "Vector/Style G/"
VECTOR_HIGHLIGHTS = "Vector/Highlights A/"
VECTOR_MC_ICONS = "Vector/Icons/"


def write_png_rgba(path: pathlib.Path, width: int, height: int, buf: bytes) -> None:
    raw = b"".join(b"\x00" + buf[y * width * 4 : (y + 1) * width * 4] for y in range(height))

    def chunk(kind: bytes, body: bytes) -> bytes:
        return (
            struct.pack(">I", len(body))
            + kind
            + body
            + struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF)
        )

    path.write_bytes(
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(raw, 9))
        + chunk(b"IEND", b"")
    )


def parse_hex_color(text: str) -> tuple[int, int, int]:
    s = text.strip().lstrip("#")
    if len(s) == 3:
        s = "".join(c * 2 for c in s)
    return int(s[0:2], 16), int(s[2:4], 16), int(s[4:6], 16)


def parse_matrix(text: str | None) -> tuple[float, float, float, float, float, float]:
    if not text:
        return (1.0, 0.0, 0.0, 1.0, 0.0, 0.0)
    m = re.search(r"matrix\(([^)]+)\)", text)
    if not m:
        return (1.0, 0.0, 0.0, 1.0, 0.0, 0.0)
    vals = [float(v) for v in re.findall(r"[-+]?\d*\.?\d+(?:[eE][-+]?\d+)?", m.group(1))]
    if len(vals) != 6:
        return (1.0, 0.0, 0.0, 1.0, 0.0, 0.0)
    return tuple(vals)  # type: ignore[return-value]


class LinearGradient:
    def __init__(
        self,
        p0: tuple[float, float],
        p1: tuple[float, float],
        stops: list[tuple[float, tuple[int, int, int, float]]],
    ) -> None:
        self.x0, self.y0 = p0
        self.x1, self.y1 = p1
        self.dx = self.x1 - self.x0
        self.dy = self.y1 - self.y0
        self.len2 = max(1e-12, self.dx * self.dx + self.dy * self.dy)
        self.stops = sorted(stops, key=lambda s: s[0])

    def sample(self, sx: float, sy: float) -> tuple[int, int, int, float]:
        t = ((sx - self.x0) * self.dx + (sy - self.y0) * self.dy) / self.len2
        t = max(0.0, min(1.0, t))
        if t <= self.stops[0][0]:
            return self.stops[0][1]
        for i in range(1, len(self.stops)):
            t0, c0 = self.stops[i - 1]
            t1, c1 = self.stops[i]
            if t <= t1:
                u = (t - t0) / max(1e-12, t1 - t0)
                return (
                    int(round(c0[0] + (c1[0] - c0[0]) * u)),
                    int(round(c0[1] + (c1[1] - c0[1]) * u)),
                    int(round(c0[2] + (c1[2] - c0[2]) * u)),
                    c0[3] + (c1[3] - c0[3]) * u,
                )
        return self.stops[-1][1]


_TOKEN_RE = re.compile(r"[A-Za-z]|[-+]?(?:\d*\.\d+|\d+\.?)(?:[eE][-+]?\d+)?")


def parse_svg_path_subpaths(d: str, tol_svg: float = 0.08) -> list[tuple[list[tuple[float, float]], bool]]:
    """Parses M/L/Q/C/H/V/Z commands into flattened polylines [(points, closed)]."""
    tokens = _TOKEN_RE.findall(d)
    n = len(tokens)
    i = 0
    cmd = ""
    cx = cy = 0.0
    sx = sy = 0.0
    subpaths: list[tuple[list[tuple[float, float]], bool]] = []
    cur: list[tuple[float, float]] = []

    def next_f() -> float:
        nonlocal i
        v = float(tokens[i])
        i += 1
        return v

    def is_cmd(tok: str) -> bool:
        return len(tok) == 1 and tok.isalpha()

    while i < n:
        if is_cmd(tokens[i]):
            cmd = tokens[i]
            i += 1
            if cmd in ("Z", "z"):
                if cur:
                    subpaths.append((cur, True))
                    cur = []
                cx, cy = sx, sy
                continue
        elif not cmd:
            break

        c = cmd
        if c in ("M", "m"):
            if cur:
                subpaths.append((cur, False))
                cur = []
            x, y = next_f(), next_f()
            if c == "m":
                x, y = cx + x, cy + y
            cx = sx = x
            cy = sy = y
            cur.append((cx, cy))
            cmd = "L" if c == "M" else "l"
        elif c in ("L", "l"):
            x, y = next_f(), next_f()
            if c == "l":
                x, y = cx + x, cy + y
            cur.append((x, y))
            cx, cy = x, y
        elif c in ("H", "h"):
            x = next_f()
            cx = cx + x if c == "h" else x
            cur.append((cx, cy))
        elif c in ("V", "v"):
            y = next_f()
            cy = cy + y if c == "v" else y
            cur.append((cx, cy))
        elif c in ("Q", "q"):
            qx, qy, x, y = next_f(), next_f(), next_f(), next_f()
            if c == "q":
                qx, qy, x, y = cx + qx, cy + qy, cx + x, cy + y
            # Adaptive subdivision bound from second derivative |p0 - 2*q + p1|
            ddx = cx - 2.0 * qx + x
            ddy = cy - 2.0 * qy + y
            err = math.hypot(ddx, ddy) * 0.25
            steps = max(2, min(48, int(math.ceil(math.sqrt(err / max(1e-6, tol_svg))))))
            for k in range(1, steps + 1):
                t = k / steps
                u = 1.0 - t
                px = u * u * cx + 2.0 * u * t * qx + t * t * x
                py = u * u * cy + 2.0 * u * t * qy + t * t * y
                cur.append((px, py))
            cx, cy = x, y
        elif c in ("C", "c"):
            x1, y1, x2, y2, x, y = next_f(), next_f(), next_f(), next_f(), next_f(), next_f()
            if c == "c":
                x1, y1, x2, y2, x, y = cx + x1, cy + y1, cx + x2, cy + y2, cx + x, cy + y
            chord = math.hypot(x - cx, y - cy) + math.hypot(x1 - cx, y1 - cy) + math.hypot(x2 - x1, y2 - y1)
            steps = max(4, min(48, int(math.ceil(chord / max(0.15, tol_svg * 3.0)))))
            for k in range(1, steps + 1):
                t = k / steps
                u = 1.0 - t
                px = u * u * u * cx + 3.0 * u * u * t * x1 + 3.0 * u * t * t * x2 + t * t * t * x
                py = u * u * u * cy + 3.0 * u * u * t * y1 + 3.0 * u * t * t * y2 + t * t * t * y
                cur.append((px, py))
            cx, cy = x, y
        else:
            break

    if cur:
        subpaths.append((cur, False))
    return subpaths


def build_edge_buckets(
    polygons: list[list[tuple[float, float]]],
    width: int,
    height: int,
    subrows: int = 4,
) -> list[list[tuple[float, float, float, int]]]:
    """Builds y-bucketed non-horizontal edges [(y0, y1, x_at_y0, inv_slope, dir)] per sub-scanline."""
    buckets: list[list[tuple[float, float, float, int]]] = [[] for _ in range(height)]
    # Store edges as (y0_px, y1_px, x0_px, dx_dy, direction) in row buckets they touch
    for pts in polygons:
        m = len(pts)
        if m < 2:
            continue
        for i in range(m):
            x0, y0 = pts[i]
            x1, y1 = pts[(i + 1) % m]
            if y0 == y1:
                continue
            if y0 < y1:
                d = 1
            else:
                x0, y0, x1, y1 = x1, y1, x0, y0
                d = -1
            if y1 <= 0.0 or y0 >= height:
                continue
            inv_slope = (x1 - x0) / (y1 - y0)
            r0 = max(0, int(math.floor(y0)))
            r1 = min(height - 1, int(math.floor(y1)))
            edge = (y0, y1, x0, inv_slope, d)
            for r in range(r0, r1 + 1):
                buckets[r].append(edge)  # type: ignore[arg-type]
    return buckets


def compute_fill_coverage(
    polygons: list[list[tuple[float, float]]],
    width: int,
    height: int,
    subrows: int = 4,
) -> bytearray:
    """Analytical-X + multi-subrow-Y non-zero winding rasterizer returning coverage [0..255]."""
    buckets = build_edge_buckets(polygons, width, height, subrows)
    out = bytearray(width * height)
    offsets = [(s + 0.5) / subrows for s in range(subrows)]
    sub_w = 1.0 / subrows

    for r in range(height):
        edges = buckets[r]
        if not edges:
            continue
        row_cov = [0.0] * width
        for off in offsets:
            sy = r + off
            xs: list[tuple[float, int]] = []
            for y0, y1, x0, inv_s, d in edges:  # type: ignore[misc]
                if y0 <= sy < y1:
                    xs.append((x0 + (sy - y0) * inv_s, d))
            if not xs:
                continue
            xs.sort(key=lambda it: it[0])
            wind = 0
            span_start = 0.0
            for x_pos, d in xs:
                was_in = wind != 0
                wind += d
                is_in = wind != 0
                if not was_in and is_in:
                    span_start = x_pos
                elif was_in and not is_in:
                    x0c = max(0.0, span_start)
                    x1c = min(float(width), x_pos)
                    if x1c > x0c:
                        p0 = int(x0c)
                        p1 = int(math.ceil(x1c)) - 1
                        if p0 == p1:
                            row_cov[p0] += (x1c - x0c) * sub_w
                        else:
                            row_cov[p0] += (p0 + 1.0 - x0c) * sub_w
                            for p in range(p0 + 1, p1):
                                row_cov[p] += sub_w
                            row_cov[p1] += (x1c - p1) * sub_w
        base = r * width
        for px in range(width):
            v = row_cov[px]
            if v > 0.0:
                out[base + px] = min(255, int(round(v * 255.0)))
    return out


def compute_stroke_coverage(
    subpaths: list[tuple[list[tuple[float, float]], bool]],
    half_width_px: float,
    width: int,
    height: int,
) -> bytearray:
    """Renders seamless round-cap/round-join strokes into a single [0..255] coverage buffer."""
    out = bytearray(width * height)
    if half_width_px <= 0.0:
        return out
    aa = 0.85  # crisp ~1px analytical anti-aliasing fringe
    outer_r = half_width_px + aa * 0.5
    inner_r = max(0.0, half_width_px - aa * 0.5)
    denom = max(1e-6, outer_r - inner_r)

    for pts, closed in subpaths:
        m = len(pts)
        if m < 2:
            continue
        segs = m if closed else m - 1
        for i in range(segs):
            ax, ay = pts[i]
            bx, by = pts[(i + 1) % m]
            vx, vy = bx - ax, by - ay
            len2 = vx * vx + vy * vy
            min_x = max(0, int(math.floor(min(ax, bx) - outer_r - 1.0)))
            max_x = min(width - 1, int(math.ceil(max(ax, bx) + outer_r + 1.0)))
            min_y = max(0, int(math.floor(min(ay, by) - outer_r - 1.0)))
            max_y = min(height - 1, int(math.ceil(max(ay, by) + outer_r + 1.0)))
            for py in range(min_y, max_y + 1):
                row_off = py * width
                pcy = py + 0.5
                for px in range(min_x, max_x + 1):
                    pcx = px + 0.5
                    t = 0.0 if len2 <= 1e-12 else max(0.0, min(1.0, ((pcx - ax) * vx + (pcy - ay) * vy) / len2))
                    dist = math.hypot(pcx - (ax + t * vx), pcy - (ay + t * vy))
                    if dist <= outer_r:
                        cov = 255 if dist <= inner_r else int(round(((outer_r - dist) / denom) * 255.0))
                        if cov > out[row_off + px]:
                            out[row_off + px] = cov
    return out


def composite_layer(
    dst: bytearray,
    width: int,
    height: int,
    cov: bytearray,
    paint: tuple[int, int, int] | LinearGradient,
    opacity: float,
    inv_sx: float,
    inv_sy: float,
) -> None:
    if opacity <= 0.0:
        return
    is_grad = isinstance(paint, LinearGradient)
    r_c = g_c = b_c = 0
    if not is_grad:
        r_c, g_c, b_c = paint  # type: ignore[misc]
    for py in range(height):
        sy = (py + 0.5) * inv_sy
        row_px = py * width
        for px in range(width):
            c = cov[row_px + px]
            if c == 0:
                continue
            if is_grad:
                gr, gg, gb, ga = paint.sample((px + 0.5) * inv_sx, sy)  # type: ignore[union-attr]
                sa = (c / 255.0) * opacity * ga
                sr, sg, sb = gr, gg, gb
            else:
                sa = (c / 255.0) * opacity
                sr, sg, sb = r_c, g_c, b_c
            if sa <= 0.0:
                continue
            o = (row_px + px) * 4
            da = dst[o + 3] / 255.0
            out_a = sa + da * (1.0 - sa)
            if out_a <= 1e-6:
                continue
            # Standard Porter-Duff Over in unpremultiplied RGBA8
            dr, dg, db = dst[o], dst[o + 1], dst[o + 2]
            dst[o] = min(255, int(round((sr * sa + dr * da * (1.0 - sa)) / out_a)))
            dst[o + 1] = min(255, int(round((sg * sa + dg * da * (1.0 - sa)) / out_a)))
            dst[o + 2] = min(255, int(round((sb * sa + db * da * (1.0 - sa)) / out_a)))
            dst[o + 3] = min(255, int(round(out_a * 255.0)))


def rasterize_svg_bytes(svg_bytes: bytes, target_scale: float | None = None, fit_square: int | None = None) -> tuple[int, int, bytearray]:
    root = ET.fromstring(svg_bytes)
    vw = float(root.attrib.get("width", "64"))
    vh = float(root.attrib.get("height", "64"))
    if fit_square is not None:
        out_w = out_h = fit_square
        sx = out_w / vw
        sy = out_h / vh
    else:
        scale = target_scale if target_scale is not None else 4.0
        out_w = int(round(vw * scale))
        out_h = int(round(vh * scale))
        sx = out_w / vw
        sy = out_h / vh

    gradients: dict[str, LinearGradient] = {}
    for el in root.iter():
        if el.tag.endswith("linearGradient"):
            gid = el.attrib.get("id", "")
            x1 = float(el.attrib.get("x1", "0"))
            y1 = float(el.attrib.get("y1", "0"))
            x2 = float(el.attrib.get("x2", "1"))
            y2 = float(el.attrib.get("y2", "0"))
            a, b, c, d, e, f = parse_matrix(el.attrib.get("gradientTransform"))
            p0 = (a * x1 + c * y1 + e, b * x1 + d * y1 + f)
            p1 = (a * x2 + c * y2 + e, b * x2 + d * y2 + f)
            stops: list[tuple[float, tuple[int, int, int, float]]] = []
            for st in el:
                if st.tag.endswith("stop"):
                    off = float(st.attrib.get("offset", "0"))
                    r, g, bl = parse_hex_color(st.attrib.get("stop-color", "#FFFFFF"))
                    op = float(st.attrib.get("stop-opacity", "1"))
                    stops.append((off, (r, g, bl, op)))
            if gid and stops:
                gradients[gid] = LinearGradient(p0, p1, stops)

    canvas = bytearray(out_w * out_h * 4)
    tol_svg = 0.08 / max(sx, sy)

    for el in root.iter():
        if not el.tag.endswith("path") or "d" not in el.attrib:
            continue
        subs_svg = parse_svg_path_subpaths(el.attrib["d"], tol_svg=tol_svg)
        subs_px = [([(px * sx, py * sy) for px, py in pts], closed) for pts, closed in subs_svg]

        fill_attr = el.attrib.get("fill", "none")
        if fill_attr and fill_attr != "none":
            fill_op = float(el.attrib.get("fill-opacity", "1"))
            if fill_attr.startswith("url(#") and fill_attr.endswith(")"):
                paint: tuple[int, int, int] | LinearGradient = gradients[fill_attr[5:-1]]
            else:
                paint = parse_hex_color(fill_attr)
            cov = compute_fill_coverage([pts for pts, _ in subs_px], out_w, out_h, subrows=4)
            composite_layer(canvas, out_w, out_h, cov, paint, fill_op, 1.0 / sx, 1.0 / sy)

        stroke_attr = el.attrib.get("stroke", "none")
        if stroke_attr and stroke_attr != "none":
            sw = float(el.attrib.get("stroke-width", "1")) * ((sx + sy) * 0.5)
            stroke_op = float(el.attrib.get("stroke-opacity", "1"))
            if stroke_attr.startswith("url(#") and stroke_attr.endswith(")"):
                spaint: tuple[int, int, int] | LinearGradient = gradients[stroke_attr[5:-1]]
            else:
                spaint = parse_hex_color(stroke_attr)
            scov = compute_stroke_coverage(subs_px, sw * 0.5, out_w, out_h)
            composite_layer(canvas, out_w, out_h, scov, spaint, stroke_op, 1.0 / sx, 1.0 / sy)

    return out_w, out_h, canvas


def rasterize_game_icons_from_sheet(z_gi: zipfile.ZipFile, mapping: dict[str, str], out_size: int = 256) -> int:
    """Matches PNG/White/1x/*.png to exact 50x50 cells in Vector/vector_whiteIcons.svg via pixel IoU,
    then rasterizes each matched vector cell crisply at out_size x out_size."""
    root = ET.fromstring(z_gi.read("Vector/vector_whiteIcons.svg"))
    full_d = root.find(".//{http://www.w3.org/2000/svg}path").attrib["d"]

    cells_d: dict[tuple[int, int], list[str]] = {}
    for sp in re.findall(r"M[^M]+", full_d):
        nums = [float(v) for v in re.findall(r"-?\d+(?:\.\d+)?", sp)]
        xs = nums[0::2]
        ys = nums[1::2]
        cx = int(sum(xs) / len(xs)) // 50
        cy = int(sum(ys) / len(ys)) // 50
        cells_d.setdefault((cx, cy), []).append(sp)

    def decode_png_alpha_50(data: bytes) -> list[int]:
        pos = 8
        idat = b""
        w = h = 0
        while pos < len(data):
            n = struct.unpack(">I", data[pos : pos + 4])[0]
            k = data[pos + 4 : pos + 8]
            body = data[pos + 8 : pos + 8 + n]
            pos += 12 + n
            if k == b"IHDR":
                w, h, *_ = struct.unpack(">IIBBBBB", body)
            elif k == b"IDAT":
                idat += body
        raw = zlib.decompress(idat)
        stride = w * 4
        prev = bytearray(stride)
        alphas = [0] * (w * h)
        p = 0
        for y in range(h):
            f = raw[p]
            p += 1
            row = bytearray(raw[p : p + stride])
            p += stride
            for x in range(stride):
                a = row[x - 4] if x >= 4 else 0
                b = prev[x]
                c = prev[x - 4] if x >= 4 else 0
                if f == 1:
                    row[x] = (row[x] + a) & 255
                elif f == 2:
                    row[x] = (row[x] + b) & 255
                elif f == 3:
                    row[x] = (row[x] + ((a + b) >> 1)) & 255
                elif f == 4:
                    pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                    row[x] = (row[x] + (a if pa <= pb and pa <= pc else (b if pb <= pc else c))) & 255
            prev = row
            for x in range(w):
                alphas[y * w + x] = row[x * 4 + 3]
        return alphas

    # Pre-rasterize every 50x50 SVG cell once at 50x50 so matching takes < 150ms total
    cell_covs: dict[tuple[int, int], bytearray] = {}
    cell_subpaths_rel: dict[tuple[int, int], list[list[tuple[float, float]]]] = {}
    for (cx, cy), sps in cells_d.items():
        polys_50: list[list[tuple[float, float]]] = []
        ox, oy = cx * 50.0, cy * 50.0
        for sp in sps:
            for pts, _ in parse_svg_path_subpaths(sp, tol_svg=0.05):
                polys_50.append([(x - ox, y - oy) for x, y in pts])
        cell_subpaths_rel[(cx, cy)] = polys_50
        cell_covs[(cx, cy)] = compute_fill_coverage(polys_50, 50, 50, subrows=2)

    count = 0
    for icon_name, dst_name in mapping.items():
        png_member = f"PNG/White/1x/{icon_name}.png"
        if png_member not in z_gi.namelist():
            raise SystemExit(f"Missing {png_member} in {GI_ZIP}")
        target = decode_png_alpha_50(z_gi.read(png_member))
        best_cell = None
        best_score = -1.0
        for cell, cand in cell_covs.items():
            inter = union = 0
            for idx in range(2500):
                t_on = target[idx] > 127
                c_on = cand[idx] > 127
                if t_on and c_on:
                    inter += 1
                if t_on or c_on:
                    union += 1
            iou = inter / union if union > 0 else 0.0
            if iou > best_score:
                best_score = iou
                best_cell = cell
        if best_cell is None or best_score < 0.85:
            raise SystemExit(f"Low vector match IoU ({best_score:.3f}) for game-icons/{icon_name}")

        scale = out_size / 50.0
        polys_hi = [[(x * scale, y * scale) for x, y in pts] for pts in cell_subpaths_rel[best_cell]]
        cov = compute_fill_coverage(polys_hi, out_size, out_size, subrows=4)
        canvas = bytearray(out_size * out_size * 4)
        composite_layer(canvas, out_size, out_size, cov, (255, 255, 255), 1.0, 1.0, 1.0)
        write_png_rgba(DEST / dst_name, out_size, out_size, bytes(canvas))
        print(f"  matched game-icons '{icon_name}' -> cell {best_cell} (IoU={best_score:.3f}) -> {dst_name}")
        count += 1
    return count


def render_custom_vector_icon(size: int, fill_polys: list[list[tuple[float, float]]], stroke_segs: list[tuple[list[tuple[float, float]], bool, float]]) -> bytearray:
    """Renders crisp custom white WoS Spider-Man vector icons at arbitrary pixel resolution."""
    def to_px(pt: tuple[float, float]) -> tuple[float, float]:
        return ((pt[0] + 1.0) * 0.5 * size, (pt[1] + 1.0) * 0.5 * size)

    canvas = bytearray(size * size * 4)
    if fill_polys:
        px_polys = [[to_px(p) for p in poly] for poly in fill_polys]
        cov = compute_fill_coverage(px_polys, size, size, subrows=4)
        composite_layer(canvas, size, size, cov, (255, 255, 255), 1.0, 1.0, 1.0)
    for pts, closed, hw_norm in stroke_segs:
        px_pts = [to_px(p) for p in pts]
        scov = compute_stroke_coverage([(px_pts, closed)], hw_norm * (size * 0.5), size, size)
        composite_layer(canvas, size, size, scov, (255, 255, 255), 1.0, 1.0, 1.0)
    return canvas


def build_wos_custom_icons(size: int = 256) -> int:
    # 1. icon_wos_swing: taut diagonal web line + curved pendulum sweep arc + arrowhead + orb
    swing_arc = [
        (0.12 + 0.70 * math.cos(math.radians(a)), -0.22 + 0.70 * math.sin(math.radians(a)))
        for a in range(42, 148, 4)
    ]
    swing_canvas = render_custom_vector_icon(
        size,
        fill_polys=[
            [(0.74, 0.14), (0.46, 0.34), (0.46, 0.09)],  # crisp arrowhead
            [(-0.08 + 0.13 * math.cos(t), 0.24 + 0.13 * math.sin(t)) for t in [k * math.pi / 12 for k in range(24)]],
        ],
        stroke_segs=[
            ([(-0.05, 0.25), (0.58, -0.64)], False, 0.058),
            (swing_arc, False, 0.072),
        ],
    )
    write_png_rgba(DEST / "icon_wos_swing.png", size, size, bytes(swing_canvas))

    # 2. icon_wos_web: crisp 8-spoke stylized spider web with dual scalloped octagons + center hub
    web_strokes: list[tuple[list[tuple[float, float]], bool, float]] = []
    for k in range(8):
        ang = k * (math.pi / 4.0)
        web_strokes.append(([(0.0, 0.0), (0.74 * math.cos(ang), 0.74 * math.sin(ang))], False, 0.040))
    for base_r, hw in ((0.34, 0.036), (0.65, 0.042)):
        pts = []
        steps = 64
        for s in range(steps):
            theta = s * (2.0 * math.pi / steps)
            a = (theta + math.pi) % (math.pi / 4.0) - (math.pi / 8.0)
            r = base_r * (1.0 - 0.13 * math.cos(a * 4.0))
            pts.append((r * math.cos(theta), r * math.sin(theta)))
        web_strokes.append((pts, True, hw))
    hub = [(0.085 * math.cos(k * math.pi / 12), 0.085 * math.sin(k * math.pi / 12)) for k in range(24)]
    web_canvas = render_custom_vector_icon(size, fill_polys=[hub], stroke_segs=web_strokes)
    write_png_rgba(DEST / "icon_wos_web.png", size, size, bytes(web_canvas))

    # 3. icon_wos_webstrike: razor-sharp diagonal dash spear striking impact target + streaks
    strike_ring = [
        (0.42 + 0.275 * math.cos(k * math.pi / 16), -0.36 + 0.275 * math.sin(k * math.pi / 16))
        for k in range(32)
    ]
    strike_canvas = render_custom_vector_icon(
        size,
        fill_polys=[[(0.45, -0.39), (0.14, -0.29), (0.31, -0.10)]],
        stroke_segs=[
            ([(-0.62, 0.52), (0.28, -0.24)], False, 0.062),
            (strike_ring, True, 0.046),
            ([(-0.68, 0.26), (-0.30, -0.04)], False, 0.034),
            ([(-0.38, 0.60), (-0.05, 0.34)], False, 0.034),
        ],
    )
    write_png_rgba(DEST / "icon_wos_webstrike.png", size, size, bytes(strike_canvas))

    # 4. icon_wos_melee: bold hero fist silhouette with separated knuckles + thumb + impact burst rays
    ang = math.radians(-26.0)
    ca, sa = math.cos(ang), math.sin(ang)

    def rot(u: float, v: float) -> tuple[float, float]:
        # Invert fist rotation back to icon space
        return (ca * (u - 0.08) + sa * (v + 0.06), -sa * (u - 0.08) + ca * (v + 0.06))

    fist_polys: list[list[tuple[float, float]]] = [
        # Main palm + fingers block
        [rot(-0.40, -0.10), rot(0.40, -0.10), rot(0.38, 0.29), rot(-0.36, 0.29)],
        # Separate 4 upper knuckle fingers with crisp spacing gaps
        *[
            [
                rot(kx - 0.075, -0.35),
                rot(kx + 0.075, -0.35),
                rot(kx + 0.082, -0.14),
                rot(kx - 0.082, -0.14),
            ]
            for kx in (-0.30, -0.10, 0.10, 0.30)
        ],
        # Wrist cuff
        [rot(-0.26, 0.36), rot(0.24, 0.36), rot(0.24, 0.64), rot(-0.26, 0.64)],
    ]
    fist_strokes: list[tuple[list[tuple[float, float]], bool, float]] = [
        ([(0.40, -0.38), (0.74, -0.68)], False, 0.048),
        ([(0.47, -0.10), (0.80, -0.18)], False, 0.046),
        ([(0.16, -0.54), (0.31, -0.80)], False, 0.046),
    ]
    melee_canvas = render_custom_vector_icon(size, fill_polys=fist_polys, stroke_segs=fist_strokes)
    write_png_rgba(DEST / "icon_wos_melee.png", size, size, bytes(melee_canvas))

    # 5. icon_wos_suit: split Red/Symbiote dual Spider-Man mask emblem with inverted eye holes
    half_pts_r = [(0.74 * math.cos(t), 0.74 * math.sin(t)) for t in [(-math.pi / 2) + k * math.pi / 32 for k in range(33)]]
    half_pts_r = [(0.04, -0.74), *half_pts_r, (0.04, 0.74)]
    right_lens_hole = [(0.14, -0.04), (0.42, 0.14), (0.54, -0.30)]  # CCW hole cuts out eye from solid right half
    left_lens_solid = [(-0.14, -0.04), (-0.54, -0.30), (-0.42, 0.14)]
    left_arc = [(0.66 * math.cos(t), 0.66 * math.sin(t)) for t in [(math.pi / 2) + k * math.pi / 32 for k in range(33)]]
    suit_canvas = render_custom_vector_icon(
        size,
        fill_polys=[half_pts_r, right_lens_hole, left_lens_solid],
        stroke_segs=[(left_arc, False, 0.070), ([(0.0, -0.70), (0.0, 0.70)], False, 0.040)],
    )
    write_png_rgba(DEST / "icon_wos_suit.png", size, size, bytes(suit_canvas))

    # 6. icon_wos_sense: sharp diamond spider-sense core + crisp double radiating pulse arcs
    sense_strokes: list[tuple[list[tuple[float, float]], bool, float]] = []
    for side in (-1.0, 1.0):
        for rad in (0.42, 0.68):
            pts = [
                (side * (0.04 + rad * math.cos(math.radians(a))), rad * math.sin(math.radians(a)))
                for a in range(-52, 56, 4)
            ]
            sense_strokes.append((pts, False, 0.052))
    sense_canvas = render_custom_vector_icon(
        size,
        fill_polys=[[(0.0, -0.25), (0.25, 0.0), (0.0, 0.25), (-0.25, 0.0)]],
        stroke_segs=sense_strokes,
    )
    write_png_rgba(DEST / "icon_wos_sense.png", size, size, bytes(sense_canvas))
    return 6


def main() -> None:
    for req in (MC_ZIP, GI_ZIP, IP_ZIP):
        if not req.exists():
            raise SystemExit(f"Missing Kenney archive: {req}")
    DEST.mkdir(parents=True, exist_ok=True)

    # Clear old sprites so stale low-res files don't linger in atlas
    for old_png in DEST.glob("*.png"):
        old_png.unlink()

    rendered = 0
    with zipfile.ZipFile(MC_ZIP) as z:
        for name in ("License.txt", "README.md"):
            if name in z.namelist():
                out = "LICENSE.txt" if name == "License.txt" else name
                (DEST / out).write_bytes(z.read(name))

        for member in sorted(z.namelist()):
            if not member.endswith(".svg"):
                continue
            if member.startswith((VECTOR_STYLE_G, VECTOR_HIGHLIGHTS)):
                filename = pathlib.Path(member).stem + ".png"
                w, h, rgba = rasterize_svg_bytes(z.read(member), target_scale=4.0)
                write_png_rgba(DEST / filename, w, h, bytes(rgba))
                rendered += 1
            elif member.startswith(VECTOR_MC_ICONS):
                filename = pathlib.Path(member).stem + ".png"
                w, h, rgba = rasterize_svg_bytes(z.read(member), fit_square=256)
                write_png_rgba(DEST / filename, w, h, bytes(rgba))
                rendered += 1

    # From kenney_input-prompts_1.5.zip: vector finger-tap prompt for Tap-to-Start & drag hints
    with zipfile.ZipFile(IP_ZIP) as z_ip:
        ip_map = {
            "Generic/Vector/generic_button_finger.svg": "icon_game_start.png",
            # Real touch gestures for the touch-mode contextual prompts: a finger tap for select,
            # a double tap for skip, a held finger, and one-finger swipes for navigation hints.
            "Touch/Vector/touch_tap.svg": "touch_tap.png",
            "Touch/Vector/touch_tap_double.svg": "touch_tap_double.png",
            "Touch/Vector/touch_tap_hold.svg": "touch_tap_hold.png",
            "Touch/Vector/touch_swipe_left.svg": "touch_swipe_left.png",
            "Touch/Vector/touch_swipe_right.svg": "touch_swipe_right.png",
            "Touch/Vector/touch_swipe_up.svg": "touch_swipe_up.png",
            "Touch/Vector/touch_swipe_down.svg": "touch_swipe_down.png",
            "Touch/Vector/touch_hand_open.svg": "touch_hand_open.png",
            "Touch/Vector/touch_two.svg": "touch_two.png",
        }
        for src, dst in ip_map.items():
            w, h, rgba = rasterize_svg_bytes(z_ip.read(src), fit_square=256)
            write_png_rgba(DEST / dst, w, h, bytes(rgba))
            rendered += 1

    # From kenney_game-icons.zip: extract crisp 256x256 vector glyphs via Vector/vector_whiteIcons.svg
    with zipfile.ZipFile(GI_ZIP) as z_gi:
        rendered += rasterize_game_icons_from_sheet(
            z_gi,
            {
                "fastForward": "icon_skip.png",
                "return": "icon_back.png",
                "menuGrid": "icon_map.png",
                "video": "icon_video.png",
                "previous": "icon_prev.png",
                "next": "icon_next.png",
            },
            out_size=256,
        )

    custom_count = build_wos_custom_icons(size=256)
    print(f"Updated {DEST.relative_to(ROOT)}: {rendered} SVG-rasterized Kenney PNGs + {custom_count} 256px custom icons")


if __name__ == "__main__":
    main()
