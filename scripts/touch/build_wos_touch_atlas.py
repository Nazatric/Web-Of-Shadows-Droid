#!/usr/bin/env python3
"""Generate the high-DPI Spider-Man: Web of Shadows Android touch-control atlas.

Zero external dependencies (Python 3 stdlib + zlib/struct only).
Uses 3x supersampled analytical SDF rasterization for razor-sharp anti-aliased icons,
button plates, joystick base/thumb, radial Special Wheel, QTE rings, and prompt glyphs.

Outputs:
  - src/touch/wos_touch_atlas.png          (embedded RGBA sprite atlas)
  - src/touch/wos_touch_sprites.cpp        (sprite rect lookup table)
  - src/touch/wos_touch_atlas_png.cpp.in   (already exists or regenerated if requested)
  - <verify-dir>/icons_grid.png            (visual verification contact sheet)
"""

import argparse
import math
import os
import struct
import zlib

# ---------------------------------------------------------------------------
# Minimal PNG writer (RGBA8, zlib level 6)
# ---------------------------------------------------------------------------

def write_png(path, w, h, rgba_bytes):
    def chunk(ctype, data):
        crc = zlib.crc32(ctype + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + ctype + data + struct.pack(">I", crc)

    raw = bytearray()
    stride = w * 4
    for y in range(h):
        raw.append(0)  # filter type 0 (None)
        raw.extend(rgba_bytes[y * stride:(y + 1) * stride])
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    idat = zlib.compress(bytes(raw), level=6)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "wb") as f:
        f.write(png)


# ---------------------------------------------------------------------------
# Canvas (float RGBA premultiplied alpha, fast bounding-box rasterizer)
# ---------------------------------------------------------------------------

class Canvas:
    def __init__(self, w, h):
        self.w = w
        self.h = h
        self.r = [0.0] * (w * h)
        self.g = [0.0] * (w * h)
        self.b = [0.0] * (w * h)
        self.a = [0.0] * (w * h)

    def blend_px(self, idx, cr, cg, cb, ca):
        if ca <= 0.0:
            return
        if ca > 1.0:
            ca = 1.0
        inv = 1.0 - ca
        self.r[idx] = cr * ca + self.r[idx] * inv
        self.g[idx] = cg * ca + self.g[idx] * inv
        self.b[idx] = cb * ca + self.b[idx] * inv
        self.a[idx] = ca + self.a[idx] * inv

    def draw_circle_fill(self, cx, cy, rad, color, aa=1.0):
        cr, cg, cb, ca = color
        x0 = max(0, int(math.floor(cx - rad - aa - 1)))
        x1 = min(self.w - 1, int(math.ceil(cx + rad + aa + 1)))
        y0 = max(0, int(math.floor(cy - rad - aa - 1)))
        y1 = min(self.h - 1, int(math.ceil(cy + rad + aa + 1)))
        for y in range(y0, y1 + 1):
            dy = y + 0.5 - cy
            row = y * self.w
            for x in range(x0, x1 + 1):
                dx = x + 0.5 - cx
                d = math.hypot(dx, dy) - rad
                cov = 0.5 - d / aa
                if cov > 0.0:
                    if cov > 1.0:
                        cov = 1.0
                    self.blend_px(row + x, cr, cg, cb, ca * cov)

    def draw_circle_stroke(self, cx, cy, rad, sw, color, aa=1.0):
        cr, cg, cb, ca = color
        hw = sw * 0.5
        outer = rad + hw + aa + 1
        x0 = max(0, int(math.floor(cx - outer)))
        x1 = min(self.w - 1, int(math.ceil(cx + outer)))
        y0 = max(0, int(math.floor(cy - outer)))
        y1 = min(self.h - 1, int(math.ceil(cy + outer)))
        for y in range(y0, y1 + 1):
            dy = y + 0.5 - cy
            row = y * self.w
            for x in range(x0, x1 + 1):
                dx = x + 0.5 - cx
                d = abs(math.hypot(dx, dy) - rad) - hw
                cov = 0.5 - d / aa
                if cov > 0.0:
                    if cov > 1.0:
                        cov = 1.0
                    self.blend_px(row + x, cr, cg, cb, ca * cov)

    def draw_arc_stroke(self, cx, cy, rad, sw, a_start_deg, a_end_deg, color, aa=1.0):
        cr, cg, cb, ca = color
        hw = sw * 0.5
        outer = rad + hw + aa + 1
        x0 = max(0, int(math.floor(cx - outer)))
        x1 = min(self.w - 1, int(math.ceil(cx + outer)))
        y0 = max(0, int(math.floor(cy - outer)))
        y1 = min(self.h - 1, int(math.ceil(cy + outer)))
        a0 = math.radians(a_start_deg)
        a1 = math.radians(a_end_deg)
        span = a1 - a0
        # Endpoints for round caps
        ex0, ey0 = cx + math.cos(a0) * rad, cy + math.sin(a0) * rad
        ex1, ey1 = cx + math.cos(a1) * rad, cy + math.sin(a1) * rad
        for y in range(y0, y1 + 1):
            dy = y + 0.5 - cy
            row = y * self.w
            for x in range(x0, x1 + 1):
                dx = x + 0.5 - cx
                dist = math.hypot(dx, dy)
                ang = math.atan2(dy, dx)
                rel = (ang - a0) % (2.0 * math.pi)
                if rel <= span:
                    d = abs(dist - rad) - hw
                else:
                    d = min(math.hypot(x + 0.5 - ex0, y + 0.5 - ey0),
                            math.hypot(x + 0.5 - ex1, y + 0.5 - ey1)) - hw
                cov = 0.5 - d / aa
                if cov > 0.0:
                    if cov > 1.0:
                        cov = 1.0
                    self.blend_px(row + x, cr, cg, cb, ca * cov)

    def draw_segment(self, x0, y0, x1, y1, sw, color, aa=1.0):
        cr, cg, cb, ca = color
        hw = sw * 0.5
        bx0 = max(0, int(math.floor(min(x0, x1) - hw - aa - 1)))
        bx1 = min(self.w - 1, int(math.ceil(max(x0, x1) + hw + aa + 1)))
        by0 = max(0, int(math.floor(min(y0, y1) - hw - aa - 1)))
        by1 = min(self.h - 1, int(math.ceil(max(y0, y1) + hw + aa + 1)))
        vx, vy = x1 - x0, y1 - y0
        vv = vx * vx + vy * vy
        for y in range(by0, by1 + 1):
            py = y + 0.5 - y0
            row = y * self.w
            for x in range(bx0, bx1 + 1):
                px = x + 0.5 - x0
                if vv > 1e-8:
                    t = (px * vx + py * vy) / vv
                    if t < 0.0:
                        t = 0.0
                    elif t > 1.0:
                        t = 1.0
                    d = math.hypot(px - t * vx, py - t * vy) - hw
                else:
                    d = math.hypot(px, py) - hw
                cov = 0.5 - d / aa
                if cov > 0.0:
                    if cov > 1.0:
                        cov = 1.0
                    self.blend_px(row + x, cr, cg, cb, ca * cov)

    def draw_polyline(self, pts, sw, color, closed=False, aa=1.0):
        if len(pts) < 2:
            return
        # Single-pass union SDF so semi-transparent strokes don't double-blend at joints!
        cr, cg, cb, ca = color
        hw = sw * 0.5
        xs = [p[0] for p in pts]
        ys = [p[1] for p in pts]
        bx0 = max(0, int(math.floor(min(xs) - hw - aa - 1)))
        bx1 = min(self.w - 1, int(math.ceil(max(xs) + hw + aa + 1)))
        by0 = max(0, int(math.floor(min(ys) - hw - aa - 1)))
        by1 = min(self.h - 1, int(math.ceil(max(ys) + hw + aa + 1)))
        segs = []
        n = len(pts)
        limit = n if closed else n - 1
        for i in range(limit):
            ax, ay = pts[i]
            bx, by = pts[(i + 1) % n]
            vx, vy = bx - ax, by - ay
            vv = vx * vx + vy * vy
            segs.append((ax, ay, vx, vy, vv))
        for y in range(by0, by1 + 1):
            py_abs = y + 0.5
            row = y * self.w
            for x in range(bx0, bx1 + 1):
                px_abs = x + 0.5
                best = 1e9
                for ax, ay, vx, vy, vv in segs:
                    px = px_abs - ax
                    py = py_abs - ay
                    if vv > 1e-8:
                        t = (px * vx + py * vy) / vv
                        if t < 0.0:
                            t = 0.0
                        elif t > 1.0:
                            t = 1.0
                        d = math.hypot(px - t * vx, py - t * vy)
                    else:
                        d = math.hypot(px, py)
                    if d < best:
                        best = d
                cov = 0.5 - (best - hw) / aa
                if cov > 0.0:
                    if cov > 1.0:
                        cov = 1.0
                    self.blend_px(row + x, cr, cg, cb, ca * cov)

    def draw_polygon_fill(self, polys, color, sub=3):
        """Fill one or more closed polygons using even-odd rule with sub×sub supersampling."""
        if not polys:
            return
        cr, cg, cb, ca = color
        all_x = [p[0] for poly in polys for p in poly]
        all_y = [p[1] for poly in polys for p in poly]
        bx0 = max(0, int(math.floor(min(all_x) - 1)))
        bx1 = min(self.w - 1, int(math.ceil(max(all_x) + 1)))
        by0 = max(0, int(math.floor(min(all_y) - 1)))
        by1 = min(self.h - 1, int(math.ceil(max(all_y) + 1)))
        edges = []
        for poly in polys:
            n = len(poly)
            for i in range(n):
                x0, y0 = poly[i]
                x1, y1 = poly[(i + 1) % n]
                if y0 != y1:
                    if y0 > y1:
                        x0, y0, x1, y1 = x1, y1, x0, y0
                    edges.append((x0, y0, x1, y1, (x1 - x0) / (y1 - y0)))
        inv_sub = 1.0 / sub
        inv_area = 1.0 / (sub * sub)
        for y in range(by0, by1 + 1):
            row = y * self.w
            hits_y = []
            for sy in range(sub):
                py = y + (sy + 0.5) * inv_sub
                xs = []
                for x0, y0, x1, y1, slope in edges:
                    if y0 <= py < y1:
                        xs.append(x0 + (py - y0) * slope)
                xs.sort()
                hits_y.append(xs)
            for x in range(bx0, bx1 + 1):
                cnt = 0
                for sx in range(sub):
                    px = x + (sx + 0.5) * inv_sub
                    for xs in hits_y:
                        inside = False
                        for ix in xs:
                            if ix <= px:
                                inside = not inside
                            else:
                                break
                        if inside:
                            cnt += 1
                if cnt > 0:
                    self.blend_px(row + x, cr, cg, cb, ca * (cnt * inv_area))

    def draw_radial_circle(self, cx, cy, rad, c_inner, c_outer, aa=1.0):
        x0 = max(0, int(math.floor(cx - rad - aa - 1)))
        x1 = min(self.w - 1, int(math.ceil(cx + rad + aa + 1)))
        y0 = max(0, int(math.floor(cy - rad - aa - 1)))
        y1 = min(self.h - 1, int(math.ceil(cy + rad + aa + 1)))
        for y in range(y0, y1 + 1):
            dy = y + 0.5 - cy
            row = y * self.w
            for x in range(x0, x1 + 1):
                dx = x + 0.5 - cx
                dist = math.hypot(dx, dy)
                d = dist - rad
                cov = 0.5 - d / aa
                if cov > 0.0:
                    if cov > 1.0:
                        cov = 1.0
                    t = min(1.0, dist / max(rad, 1e-6))
                    cr = c_inner[0] + (c_outer[0] - c_inner[0]) * t
                    cg = c_inner[1] + (c_outer[1] - c_inner[1]) * t
                    cb = c_inner[2] + (c_outer[2] - c_inner[2]) * t
                    ca = c_inner[3] + (c_outer[3] - c_inner[3]) * t
                    self.blend_px(row + x, cr, cg, cb, ca * cov)

    def draw_linear_circle_grad(self, cx, cy, rad, c_top, c_bot, aa=1.0):
        x0 = max(0, int(math.floor(cx - rad - aa - 1)))
        x1 = min(self.w - 1, int(math.ceil(cx + rad + aa + 1)))
        y0 = max(0, int(math.floor(cy - rad - aa - 1)))
        y1 = min(self.h - 1, int(math.ceil(cy + rad + aa + 1)))
        for y in range(y0, y1 + 1):
            dy = y + 0.5 - cy
            t = max(0.0, min(1.0, (dy + rad) / max(2.0 * rad, 1e-6)))
            cr = c_top[0] + (c_bot[0] - c_top[0]) * t
            cg = c_top[1] + (c_bot[1] - c_top[1]) * t
            cb = c_top[2] + (c_bot[2] - c_top[2]) * t
            ca = c_top[3] + (c_bot[3] - c_top[3]) * t
            row = y * self.w
            for x in range(x0, x1 + 1):
                dx = x + 0.5 - cx
                d = math.hypot(dx, dy) - rad
                cov = 0.5 - d / aa
                if cov > 0.0:
                    if cov > 1.0:
                        cov = 1.0
                    self.blend_px(row + x, cr, cg, cb, ca * cov)

    def draw_fan_sector(self, cx, cy, r_in, r_out, a0_deg, a1_deg, fill_col, stroke_col=None, sw=1.5):
        a0 = math.radians(a0_deg)
        a1 = math.radians(a1_deg)
        span = a1 - a0
        x0 = max(0, int(math.floor(cx - r_out - sw - 2)))
        x1 = min(self.w - 1, int(math.ceil(cx + r_out + sw + 2)))
        y0 = max(0, int(math.floor(cy - r_out - sw - 2)))
        y1 = min(self.h - 1, int(math.ceil(cy + r_out + sw + 2)))
        for y in range(y0, y1 + 1):
            dy = y + 0.5 - cy
            row = y * self.w
            for x in range(x0, x1 + 1):
                dx = x + 0.5 - cx
                dist = math.hypot(dx, dy)
                if dist < r_in - 1.5 or dist > r_out + 1.5:
                    continue
                ang = math.atan2(dy, dx)
                rel = (ang - a0) % (2.0 * math.pi)
                if rel <= span:
                    d = max(r_in - dist, dist - r_out)
                    cov = 0.5 - d
                    if cov > 0.0:
                        if cov > 1.0:
                            cov = 1.0
                        self.blend_px(row + x, fill_col[0], fill_col[1], fill_col[2], fill_col[3] * cov)
        if stroke_col:
            self.draw_arc_stroke(cx, cy, r_out, sw, a0_deg, a1_deg, stroke_col)
            self.draw_arc_stroke(cx, cy, r_in, sw, a0_deg, a1_deg, stroke_col)
            for ang in (a0, a1):
                self.draw_segment(cx + math.cos(ang) * r_in, cy + math.sin(ang) * r_in,
                                  cx + math.cos(ang) * r_out, cy + math.sin(ang) * r_out, sw, stroke_col)

    def blit_from(self, src, dst_x, dst_y):
        for y in range(src.h):
            dy = dst_y + y
            if dy < 0 or dy >= self.h:
                continue
            drow = dy * self.w
            srow = y * src.w
            for x in range(src.w):
                dx = dst_x + x
                if 0 <= dx < self.w:
                    si = srow + x
                    di = drow + dx
                    self.r[di] = src.r[si]
                    self.g[di] = src.g[si]
                    self.b[di] = src.b[si]
                    self.a[di] = src.a[si]

    def composite_over(self, src, dst_x, dst_y):
        for y in range(src.h):
            dy = dst_y + y
            if dy < 0 or dy >= self.h:
                continue
            drow = dy * self.w
            srow = y * src.w
            for x in range(src.w):
                dx = dst_x + x
                if 0 <= dx < self.w:
                    si = srow + x
                    sa = src.a[si]
                    if sa > 0.0:
                        self.blend_px(drow + dx, src.r[si], src.g[si], src.b[si], sa)

    def to_rgba_bytes(self):
        out = bytearray(self.w * self.h * 4)
        for i in range(self.w * self.h):
            a = max(0.0, min(1.0, self.a[i]))
            if a > 1e-6:
                r = max(0.0, min(1.0, self.r[i] / a))
                g = max(0.0, min(1.0, self.g[i] / a))
                b = max(0.0, min(1.0, self.b[i] / a))
            else:
                r = g = b = 0.0
            o = i * 4
            out[o] = int(r * 255.0 + 0.5)
            out[o + 1] = int(g * 255.0 + 0.5)
            out[o + 2] = int(b * 255.0 + 0.5)
            out[o + 3] = int(a * 255.0 + 0.5)
        return bytes(out)


# ---------------------------------------------------------------------------
# Color helpers
# ---------------------------------------------------------------------------

def hex_rgba(h, alpha=1.0):
    h = h.lstrip("#")
    if len(h) == 8:
        return (int(h[0:2], 16) / 255.0, int(h[2:4], 16) / 255.0,
                int(h[4:6], 16) / 255.0, (int(h[6:8], 16) / 255.0) * alpha)
    return (int(h[0:2], 16) / 255.0, int(h[2:4], 16) / 255.0,
            int(h[4:6], 16) / 255.0, alpha)


WHITE = hex_rgba("#FFFFFF")
RED = hex_rgba("#FF394A")
BLACK_SUIT_ACC = hex_rgba("#D8DCFF")
GOLD = hex_rgba("#FFD893")


# ---------------------------------------------------------------------------
# Vector curve sampling helpers (0..100 normalized design grid)
# ---------------------------------------------------------------------------

def qbez(p0, p1, p2, n=20):
    pts = []
    for i in range(n + 1):
        t = i / n
        mt = 1.0 - t
        pts.append((mt * mt * p0[0] + 2 * mt * t * p1[0] + t * t * p2[0],
                    mt * mt * p0[1] + 2 * mt * t * p1[1] + t * t * p2[1]))
    return pts

def cbez(p0, p1, p2, p3, n=20):
    pts = []
    for i in range(n + 1):
        t = i / n
        mt = 1.0 - t
        pts.append((mt**3 * p0[0] + 3*mt*mt*t * p1[0] + 3*mt*t*t * p2[0] + t**3 * p3[0],
                    mt**3 * p0[1] + 3*mt*mt*t * p1[1] + 3*mt*t*t * p2[1] + t**3 * p3[1]))
    return pts

def arc_pts(cx, cy, r, a0_deg, a1_deg, n=24):
    a0, a1 = math.radians(a0_deg), math.radians(a1_deg)
    return [(cx + math.cos(a0 + (a1 - a0) * i / n) * r,
             cy + math.sin(a0 + (a1 - a0) * i / n) * r) for i in range(n + 1)]

def sc(pt, s):
    return (pt[0] * s, pt[1] * s)

def sc_pts(pts, s):
    return [(p[0] * s, p[1] * s) for p in pts]


# ---------------------------------------------------------------------------
# High-DPI Vector Icon Definitions (pure geometric Spider-Man silhouettes)
# All drawn in 0..100 coordinate space, then scaled cleanly to pixel size.
# ---------------------------------------------------------------------------

def draw_spider_poly(cv, s, col, slash=False):
    spider = [
        (46,36),(41,22),(49,28),(55,22),(50,36),(57,42),(72,31),(70,16),(88,2),
        (76,19),(79,34),(60,50),(79,43),(92,20),(85,48),(61,56),(83,56),(92,81),
        (78,62),(60,61),(76,73),(70,98),(69,77),(57,68),(50,92),(42,68),(30,77),
        (29,98),(23,73),(40,61),(21,62),(7,81),(16,56),(39,56),(14,48),(7,20),
        (20,43),(39,50),(20,34),(23,19),(11,2),(29,16),(27,31),(42,42),
    ]
    cv.draw_polygon_fill([sc_pts(spider, s)], col)
    if slash:
        # Sharp dark cutout + highlight diagonal mark for Black Suit distinction
        cv.draw_segment(22*s, 14*s, 78*s, 86*s, 5.5*s, hex_rgba("#090E1C", 0.85))
        cv.draw_segment(24*s, 16*s, 76*s, 84*s, 2.2*s, hex_rgba("#C8CEFF", 0.95))

def icon_pause(cv, s, col):
    cv.draw_polygon_fill([sc_pts([(26,18),(43,18),(43,82),(26,82)], s),
                          sc_pts([(57,18),(74,18),(74,82),(57,82)], s)], col)

def icon_suit_red(cv, s, col):
    draw_spider_poly(cv, s, col, slash=False)

def icon_suit_black(cv, s, col):
    draw_spider_poly(cv, s, col, slash=True)

def icon_swing(cv, s, col):
    """REDESIGNED: Taut upward-anchored curved web line + bold dynamic pendulum swing arc."""
    ax, ay = 79.0, 17.0
    cv.draw_circle_fill(ax*s, ay*s, 7.2*s, col)
    cv.draw_arc_stroke(ax*s, ay*s, 13.5*s, 3.2*s, 125, 295, (col[0], col[1], col[2], col[3]*0.72))
    strand = qbez((ax, ay), (51, 47), (22, 60), 22)
    cv.draw_polyline(sc_pts(strand, s), 6.8*s, col)
    cv.draw_circle_fill(22*s, 60*s, 8.0*s, col)
    arc = arc_pts(79, 17, 68, 138, 88, 28)
    cv.draw_polyline(sc_pts(arc, s), 5.6*s, (col[0], col[1], col[2], col[3]*0.86))
    end_x, end_y = arc[-1]
    cv.draw_polygon_fill([sc_pts([(end_x + 9, end_y - 3), (end_x - 8, end_y - 11), (end_x - 4, end_y + 10)], s)], col)

def icon_zip(cv, s, col):
    """REDESIGNED: Sharp forward zip-dart anchored by a thin taut web strand."""
    # Two thin trailing speed strands from lower-left
    cv.draw_segment(10*s, 78*s, 54*s, 36*s, 4.0*s, (col[0], col[1], col[2], col[3]*0.72))
    cv.draw_segment(22*s, 86*s, 46*s, 62*s, 3.4*s, (col[0], col[1], col[2], col[3]*0.55))
    cv.draw_segment(14*s, 58*s, 38*s, 34*s, 3.4*s, (col[0], col[1], col[2], col[3]*0.55))
    # Crisp forward zip-dart chevron pointing upper-right
    dart = [(88, 14), (42, 26), (59, 41), (74, 58)]
    cv.draw_polygon_fill([sc_pts(dart, s)], col)
    # Anchor dot at target tip
    cv.draw_circle_fill(86*s, 15*s, 4.0*s, col)

def icon_boost(cv, s, col):
    # Bold double upward chevron (from kit, crisper spacing)
    cv.draw_polygon_fill([
        sc_pts([(12, 54), (50, 12), (88, 54), (50, 35)], s),
        sc_pts([(18, 84), (50, 47), (82, 84), (50, 67)], s),
    ], col)

def icon_jump(cv, s, col):
    cv.draw_polygon_fill([sc_pts([(10, 54), (50, 10), (90, 54), (62, 42), (62, 87), (38, 87), (38, 42)], s)], col)

def icon_attack(cv, s, col):
    # Punching fist silhouette (from kit)
    polys = [
        sc_pts([(11,33),(23,26),(34,47),(23,53)], s),
        sc_pts([(27,22),(40,16),(51,39),(38,45)], s),
        sc_pts([(44,14),(57,10),(67,34),(55,38)], s),
        sc_pts([(62,11),(73,10),(83,29),(71,33)], s),
        sc_pts([(25,58),(51,46),(58,55),(43,64),(49,66),(66,57),(57,42),(84,34),(88,47),(78,72),(80,80),(45,91),(42,81)], s),
    ]
    cv.draw_polygon_fill(polys, col)

def icon_strike(cv, s, col):
    """REDESIGNED: Web-line lunging into a crisp directional impact burst."""
    # Lunging web-line sweeping from lower-left to upper-right impact center
    cx, cy = 69.0, 31.0
    cv.draw_segment(12*s, 86*s, cx*s, cy*s, 6.2*s, col)
    cv.draw_segment(12*s, 68*s, 42*s, 40*s, 3.4*s, (col[0], col[1], col[2], col[3]*0.6))
    cv.draw_segment(32*s, 88*s, 58*s, 62*s, 3.4*s, (col[0], col[1], col[2], col[3]*0.6))
    # Crisp 6-point impact starburst at (69, 31)
    burst = []
    for i in range(12):
        ang = math.radians(i * 30 - 45)
        r = 25.0 if i % 2 == 0 else 10.5
        burst.append((cx + math.cos(ang) * r, cy + math.sin(ang) * r))
    cv.draw_polygon_fill([sc_pts(burst, s)], col)

def icon_shot(cv, s, col):
    """Compact wrist-nozzle shooting a crisp radiating web splat."""
    # Shooter burst origin at lower-left
    cv.draw_circle_fill(22*s, 78*s, 6.0*s, col)
    # Three diverging silk jets toward upper-right web target
    cv.draw_segment(22*s, 78*s, 62*s, 38*s, 5.2*s, col)
    cv.draw_segment(20*s, 72*s, 44*s, 28*s, 3.6*s, (col[0], col[1], col[2], col[3]*0.78))
    cv.draw_segment(28*s, 80*s, 72*s, 58*s, 3.6*s, (col[0], col[1], col[2], col[3]*0.78))
    # Compact crisp web target at upper-right
    wx, wy = 66.0, 34.0
    cv.draw_circle_stroke(wx*s, wy*s, 17*s, 3.6*s, col)
    cv.draw_circle_stroke(wx*s, wy*s, 8.5*s, 2.8*s, col)
    for deg in (0, 60, 120, 180, 240, 300):
        a = math.radians(deg)
        cv.draw_segment((wx + math.cos(a)*4)*s, (wy + math.sin(a)*4)*s,
                        (wx + math.cos(a)*21)*s, (wy + math.sin(a)*21)*s, 2.8*s, col)

def icon_grab(cv, s, col):
    """REDESIGNED: Jagged grasping symbiote tendrils / claw silhouette."""
    def taper_claw(pts, w_base, w_tip):
        left, right = [], []
        n = len(pts)
        for i, (px, py) in enumerate(pts):
            t = i / (n - 1)
            tx = pts[min(n-1, i+1)][0] - pts[max(0, i-1)][0]
            ty = pts[min(n-1, i+1)][1] - pts[max(0, i-1)][1]
            ln = math.hypot(tx, ty) or 1.0
            nx, ny = -ty / ln, tx / ln
            hw = 0.5 * (w_base * (1.0 - t) + w_tip * t)
            left.append((px + nx*hw, py + ny*hw))
            right.append((px - nx*hw, py - ny*hw))
        return left + right[::-1]

    # Splayed aggressive symbiote claw tendrils + side whip barbs
    t1 = cbez((26, 76), (6, 48), (12, 22), (30, 10), 18)
    t2 = cbez((46, 74), (38, 42), (46, 18), (54, 8), 18)
    t3 = cbez((66, 76), (82, 48), (88, 28), (76, 12), 18)
    t4 = cbez((72, 82), (92, 68), (94, 54), (86, 46), 14)
    cv.draw_polygon_fill([
        sc_pts(taper_claw(t1, 13.0, 1.4), s),
        sc_pts(taper_claw(t2, 13.5, 1.4), s),
        sc_pts(taper_claw(t3, 13.0, 1.4), s),
        sc_pts(taper_claw(t4, 10.0, 1.2), s),
    ], col)
    # Jagged symbiote palm base
    cv.draw_polygon_fill([sc_pts([(19, 68), (74, 68), (70, 88), (54, 82), (44, 91), (32, 82), (24, 90)], s)], col)

def icon_throw(cv, s, col):
    """REDESIGNED: Arched throw trajectory with impact ring."""
    # Launch orb at lower-left
    cv.draw_circle_fill(18*s, 72*s, 8.2*s, col)
    # Smooth high parabolic throw arc
    arc = qbez((23, 66), (48, 12), (77, 46), 24)
    cv.draw_polyline(sc_pts(arc, s), 5.4*s, col)
    # Crisp directional arrowhead pointing down-right into target ring
    cv.draw_polygon_fill([sc_pts([(82, 54), (78, 34), (63, 46)], s)], col)
    # Impact ring at landing point
    cv.draw_circle_stroke(79*s, 68*s, 14*s, 3.8*s, (col[0], col[1], col[2], col[3]*0.85))
    cv.draw_circle_fill(79*s, 68*s, 4.0*s, col)

def icon_sense(cv, s, col):
    top = qbez((6, 51), (50, 4), (94, 51), 22)
    bot = qbez((94, 51), (50, 98), (6, 51), 22)
    cv.draw_polyline(sc_pts(top + bot[1:], s), 5.2*s, col, closed=True)
    cv.draw_circle_fill(50*s, 51*s, 13.5*s, col)
    # Subtle sense rays above and below
    for (x0, y0, x1, y1) in [(50,15,50,4),(23,23,15,12),(77,23,85,12),(50,86,50,96)]:
        cv.draw_segment(x0*s, y0*s, x1*s, y1*s, 4.6*s, col)

def icon_lock(cv, s, col):
    cv.draw_circle_stroke(50*s, 50*s, 27*s, 5.2*s, col)
    cv.draw_circle_fill(50*s, 50*s, 6.8*s, col)
    for (x0, y0, x1, y1) in [(50,7,50,29),(50,71,50,93),(7,50,29,50),(71,50,93,50)]:
        cv.draw_segment(x0*s, y0*s, x1*s, y1*s, 5.5*s, col)

def icon_climb(cv, s, col):
    """REDESIGNED: Vertical taut beaded web strand + crisp ascending double chevrons."""
    # Anchor dot + thin taut web line down left side so chevrons read unmistakably as climb!
    cv.draw_circle_fill(28*s, 11*s, 5.2*s, col)
    cv.draw_segment(28*s, 13*s, 28*s, 89*s, 5.0*s, (col[0], col[1], col[2], col[3]*0.86))
    for ky in (32, 54, 76):
        cv.draw_circle_fill(28*s, ky*s, 4.2*s, col)
    # Crisp stacked upward climbing chevrons beside the web line
    cv.draw_polyline(sc_pts([(44, 43), (64, 23), (84, 43)], s), 7.2*s, col)
    cv.draw_polyline(sc_pts([(44, 71), (64, 51), (84, 71)], s), 7.2*s, col)

def icon_wall(cv, s, col):
    """REDESIGNED: Vertical wall edge with bricks + clinging spider/hand silhouette."""
    # Solid vertical building wall face on right (x=72..86) with crisp mortar notches
    cv.draw_polygon_fill([sc_pts([(73, 8), (88, 8), (88, 92), (73, 92)], s)], col)
    dark = hex_rgba("#090E1C", 0.9)
    for by in (28, 50, 72):
        cv.draw_segment(73*s, by*s, 88*s, by*s, 3.2*s, dark)
    # Clinging silhouette pressing onto left edge of the wall
    cv.draw_circle_fill(48*s, 29*s, 9.0*s, col)
    # Reaching clinging arm & gripping legs anchored to wall edge (x=73)
    cv.draw_polyline(sc_pts([(28, 46), (48, 43), (72, 26)], s), 6.0*s, col)
    cv.draw_polyline(sc_pts([(48, 43), (52, 62), (72, 56)], s), 6.0*s, col)
    cv.draw_polyline(sc_pts([(44, 58), (28, 76), (34, 88)], s), 5.6*s, col)
    cv.draw_polyline(sc_pts([(52, 62), (62, 82), (72, 82)], s), 5.6*s, col)

def icon_sprint(cv, s, col):
    # Bold forward double chevron against vertical speed wall edge
    cv.draw_polyline(sc_pts([(12, 42), (38, 18), (64, 42)], s), 6.5*s, col)
    cv.draw_polyline(sc_pts([(12, 74), (38, 50), (64, 74)], s), 6.5*s, col)
    cv.draw_segment(82*s, 12*s, 82*s, 88*s, 6.8*s, col)

def icon_shield(cv, s, col):
    outline = [(50, 8), (85, 22)] + qbez((85, 22), (85, 70), (50, 92), 16)[1:] + \
              qbez((50, 92), (15, 70), (15, 22), 16)[1:]
    cv.draw_polyline(sc_pts(outline, s), 5.5*s, col, closed=True)
    inner = [(50, 22), (71, 31)] + qbez((71, 31), (70, 58), (50, 74), 12)[1:]
    cv.draw_polygon_fill([sc_pts(inner, s)], col)

def icon_dodge(cv, s, col):
    cv.draw_polyline(sc_pts([(42, 20), (12, 50), (42, 80)], s), 7.0*s, col)
    cv.draw_polyline(sc_pts([(78, 20), (48, 50), (78, 80)], s), 7.0*s, (col[0], col[1], col[2], col[3]*0.75))

def icon_special(cv, s, col):
    # Crisp 8-ray explosive burst (matches kit identity)
    pts = []
    for i in range(16):
        ang = math.radians(i * 22.5 - 90)
        r = 46.0 if i % 2 == 0 else 19.0
        pts.append((50 + math.cos(ang)*r, 50 + math.sin(ang)*r))
    cv.draw_polygon_fill([sc_pts(pts, s)], col)

def icon_allies(cv, s, col):
    cv.draw_circle_fill(38*s, 32*s, 14.5*s, col)
    cv.draw_circle_fill(71*s, 36*s, 11.5*s, col)
    p1 = qbez((10, 82), (12, 52), (38, 52), 12) + qbez((38, 52), (64, 52), (66, 82), 12)[1:]
    p2 = qbez((61, 56), (86, 50), (91, 77), 12) + [(73, 77)] + qbez((73, 77), (71, 63), (61, 56), 8)[1:]
    cv.draw_polygon_fill([sc_pts(p1, s), sc_pts(p2, s)], col)

def icon_talk(cv, s, col):
    bubble = [(13, 19), (87, 19), (87, 67), (46, 67), (24, 86), (24, 67), (13, 67)]
    cv.draw_polyline(sc_pts(bubble, s), 5.2*s, col, closed=True)
    cv.draw_segment(30*s, 37*s, 70*s, 37*s, 5.2*s, col)
    cv.draw_segment(30*s, 50*s, 56*s, 50*s, 5.2*s, col)

def icon_camera(cv, s, col):
    # Distinct camera viewfinder corner brackets + centered focus lens ring
    for seg in [
        [(16,32),(16,18),(32,18)], [(68,18),(84,18),(84,32)],
        [(84,68),(84,82),(68,82)], [(32,82),(16,82),(16,68)],
    ]:
        cv.draw_polyline(sc_pts(seg, s), 5.6*s, col)
    cv.draw_circle_stroke(50*s, 50*s, 16*s, 5.0*s, col)
    cv.draw_circle_fill(50*s, 50*s, 5.5*s, col)

def icon_repeat(cv, s, col):
    # Circular double-arrow mash ring icon
    cv.draw_arc_stroke(50*s, 50*s, 30*s, 6.2*s, 200, 345, col)
    cv.draw_arc_stroke(50*s, 50*s, 30*s, 6.2*s, 20, 165, col)
    cv.draw_polygon_fill([
        sc_pts([(82, 46), (69, 34), (86, 26)], s),
        sc_pts([(18, 54), (31, 66), (14, 74)], s),
    ], col)

def icon_swipe(cv, s, col):
    # Bold right-pointing directional swipe arrow (rotate in renderer for L/R/U/D)
    cv.draw_segment(16*s, 50*s, 74*s, 50*s, 7.2*s, col)
    cv.draw_polyline(sc_pts([(52, 24), (80, 50), (52, 76)], s), 7.2*s, col)

def icon_previous(cv, s, col):
    cv.draw_polyline(sc_pts([(64, 18), (32, 50), (64, 82)], s), 7.8*s, col)

def icon_next(cv, s, col):
    cv.draw_polyline(sc_pts([(36, 18), (68, 50), (36, 82)], s), 7.8*s, col)

def icon_dismiss(cv, s, col):
    cv.draw_segment(24*s, 24*s, 76*s, 76*s, 7.2*s, col)
    cv.draw_segment(76*s, 24*s, 24*s, 76*s, 7.2*s, col)

def icon_call(cv, s, col):
    cv.draw_segment(50*s, 18*s, 50*s, 82*s, 7.2*s, col)
    cv.draw_segment(18*s, 50*s, 82*s, 50*s, 7.2*s, col)

def icon_dpad_arrow(cv, s, col):
    cv.draw_polygon_fill([sc_pts([(50, 22), (80, 68), (20, 68)], s)], col)

def icon_map(cv, s, col):
    # Folded map + pin silhouette
    cv.draw_polyline(sc_pts([(14,26),(38,18),(62,28),(86,18),(86,74),(62,84),(38,74),(14,82)], s), 5.0*s, col, closed=True)
    cv.draw_segment(38*s, 18*s, 38*s, 74*s, 4.2*s, col)
    cv.draw_segment(62*s, 28*s, 62*s, 84*s, 4.2*s, col)


# ---------------------------------------------------------------------------
# Plates & Controls
# ---------------------------------------------------------------------------

def draw_plate_default(cv, sz):
    s = sz / 100.0
    cv.draw_circle_fill(50*s, 50*s, 46.5*s, hex_rgba("#090E1C", 0.72))
    cv.draw_circle_stroke(50*s, 50*s, 46.5*s, 2.0*s, hex_rgba("#FFFFFF", 0.72))
    cv.draw_circle_stroke(50*s, 50*s, 41.5*s, 1.0*s, hex_rgba("#FFFFFF", 0.25))

def draw_plate_primary(cv, sz):
    s = sz / 100.0
    cv.draw_circle_fill(50*s, 50*s, 46.0*s, hex_rgba("#0A0F1F", 0.80))
    cv.draw_circle_stroke(50*s, 50*s, 46.0*s, 2.0*s, hex_rgba("#FFFFFF", 0.86))
    cv.draw_circle_stroke(50*s, 50*s, 41.0*s, 1.0*s, hex_rgba("#FFFFFF", 0.28))
    # Signature split crimson/white accent arc (tintable in renderer for Red vs Black suit!)
    cv.draw_arc_stroke(50*s, 50*s, 47.6*s, 3.2*s, -66, 62, WHITE)
    cv.draw_arc_stroke(50*s, 50*s, 47.6*s, 3.2*s, 114, 242, WHITE)

def draw_plate_prompt(cv, sz):
    s = sz / 100.0
    cv.draw_circle_fill(50*s, 50*s, 46.5*s, hex_rgba("#12100B", 0.82))
    cv.draw_circle_stroke(50*s, 50*s, 46.5*s, 2.8*s, GOLD)
    cv.draw_circle_stroke(50*s, 50*s, 41.0*s, 1.2*s, hex_rgba("#FFD893", 0.35))

def draw_plate_qte(cv, sz):
    s = sz / 100.0
    cv.draw_circle_fill(50*s, 50*s, 46.0*s, hex_rgba("#090A12", 0.88))
    cv.draw_circle_stroke(50*s, 50*s, 46.5*s, 3.0*s, WHITE)
    cv.draw_circle_stroke(50*s, 50*s, 38.0*s, 2.2*s, RED)

def draw_stick_base(cv, sz):
    s = sz / 100.0
    cv.draw_circle_fill(50*s, 50*s, 47.5*s, hex_rgba("#090F20", 0.34))
    cv.draw_circle_stroke(50*s, 50*s, 47.5*s, 1.5*s, hex_rgba("#FFFFFF", 0.62))
    cv.draw_circle_fill(50*s, 50*s, 35.0*s, hex_rgba("#101625", 0.22))
    cv.draw_circle_stroke(50*s, 50*s, 35.0*s, 1.0*s, hex_rgba("#FFFFFF", 0.32))
    for deg in (0, 90, 180, 270):
        a = math.radians(deg)
        ca, sa = math.cos(a), math.sin(a)
        def rot(x, y):
            dx, dy = x - 50, y - 50
            return (50 + dx * ca - dy * sa, 50 + dx * sa + dy * ca)
        tri = [rot(45.5, 13.0), rot(50.0, 6.8), rot(54.5, 13.0), rot(50.0, 10.8)]
        cv.draw_polygon_fill([sc_pts(tri, s)], hex_rgba("#FFFFFF", 0.85))

def draw_stick_thumb(cv, sz):
    s = sz / 100.0
    cv.draw_linear_circle_grad(50*s, 50*s, 45.5*s,
                               hex_rgba("#FFFFFF", 0.46), hex_rgba("#C5CBE1", 0.14))
    cv.draw_circle_stroke(50*s, 50*s, 45.5*s, 2.4*s, hex_rgba("#FFFFFF", 0.90))
    cv.draw_circle_stroke(50*s, 50*s, 38.5*s, 1.1*s, hex_rgba("#FFFFFF", 0.38))

def draw_ring_soft(cv, sz):
    s = sz / 100.0
    cv.draw_circle_stroke(50*s, 50*s, 46.0*s, 4.2*s, WHITE)


# ---------------------------------------------------------------------------
# Sprite registry & atlas packer (1024x1024 RGBA, 8x8 grid of 128x128 tiles!)
# ---------------------------------------------------------------------------

ICON_FUNCS = [
    ("icon_pause", icon_pause),
    ("icon_suit_red", icon_suit_red),
    ("icon_suit_black", icon_suit_black),
    ("icon_swing", icon_swing),
    ("icon_zip", icon_zip),
    ("icon_boost", icon_boost),
    ("icon_jump", icon_jump),
    ("icon_attack", icon_attack),
    ("icon_strike", icon_strike),
    ("icon_shot", icon_shot),
    ("icon_grab", icon_grab),
    ("icon_throw", icon_throw),
    ("icon_sense", icon_sense),
    ("icon_lock", icon_lock),
    ("icon_climb", icon_climb),
    ("icon_wall", icon_wall),
    ("icon_sprint", icon_sprint),
    ("icon_shield", icon_shield),
    ("icon_dodge", icon_dodge),
    ("icon_special", icon_special),
    ("icon_allies", icon_allies),
    ("icon_talk", icon_talk),
    ("icon_camera", icon_camera),
    ("icon_repeat", icon_repeat),
    ("icon_swipe", icon_swipe),
    ("icon_previous", icon_previous),
    ("icon_next", icon_next),
    ("icon_dismiss", icon_dismiss),
    ("icon_call", icon_call),
    ("icon_dpad_arrow", icon_dpad_arrow),
    ("icon_map", icon_map),
]

PLATE_FUNCS = [
    ("plate_default", draw_plate_default),
    ("plate_primary", draw_plate_primary),
    ("plate_prompt", draw_plate_prompt),
    ("plate_qte", draw_plate_qte),
    ("stick_base", draw_stick_base),
    ("stick_thumb", draw_stick_thumb),
    ("ring_solid", draw_ring_soft),
]

TILE = 128  # crisp at 2712x1220 (even largest 164px button draws ~1:1 with linear filtering!)
PAD = 6     # bleed guard so linear sampling never touches neighbor tile
COLS = 8
ROWS = 6
ATLAS_W = COLS * TILE
ATLAS_H = ROWS * TILE


def build_atlas(out_dir, verify_dir):
    atlas = Canvas(ATLAS_W, ATLAS_H)
    entries = []
    idx = 0

    for name, fn in PLATE_FUNCS:
        col = idx % COLS
        row = idx // COLS
        inner = TILE - 2 * PAD
        c = Canvas(inner, inner)
        fn(c, inner)
        atlas.blit_from(c, col * TILE + PAD, row * TILE + PAD)
        entries.append((name, col * TILE + PAD, row * TILE + PAD, inner, inner))
        idx += 1

    # Advance icons to row 1 for super-clean contact sheet layout
    idx = COLS
    for name, fn in ICON_FUNCS:
        col = idx % COLS
        row = idx // COLS
        inner = TILE - 2 * PAD
        c = Canvas(inner, inner)
        fn(c, inner / 100.0, WHITE)
        atlas.blit_from(c, col * TILE + PAD, row * TILE + PAD)
        entries.append((name, col * TILE + PAD, row * TILE + PAD, inner, inner))
        idx += 1

    atlas_path = os.path.join(out_dir, "wos_touch_atlas.png")
    write_png(atlas_path, ATLAS_W, ATLAS_H, atlas.to_rgba_bytes())

    # Write C++ sprite table
    cpp_path = os.path.join(out_dir, "wos_touch_sprites.cpp")
    lines = [
        "// Generated by scripts/touch/build_wos_touch_atlas.py. Do not edit by hand.",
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
    with open(cpp_path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines))

    # Build visual verification contact sheet on dark charcoal backdrop
    if verify_dir:
        os.makedirs(verify_dir, exist_ok=True)
        grid_w = COLS * (TILE + 8) + 8
        grid_h = ROWS * (TILE + 8) + 8
        grid = Canvas(grid_w, grid_h)
        bg = hex_rgba("#11131B", 1.0)
        for i in range(grid_w * grid_h):
            grid.r[i], grid.g[i], grid.b[i], grid.a[i] = bg
        plate_cell = Canvas(TILE - 2 * PAD, TILE - 2 * PAD)
        draw_plate_default(plate_cell, TILE - 2 * PAD)
        for i, (name, x, y, w, h) in enumerate(entries):
            c = i % COLS if name.startswith("plate_") or name.startswith("stick_") or name == "ring_solid" else (i - len(PLATE_FUNCS)) % COLS
            r = 0 if (name.startswith("plate_") or name.startswith("stick_") or name == "ring_solid") else 1 + (i - len(PLATE_FUNCS)) // COLS
            dx = 8 + c * (TILE + 8) + PAD
            dy = 8 + r * (TILE + 8) + PAD
            # Subtle tile border
            tile_bg = hex_rgba("#1B1E29", 1.0)
            for ty in range(TILE):
                row_i = (8 + r * (TILE + 8) + ty) * grid_w
                for tx in range(TILE):
                    di = row_i + (8 + c * (TILE + 8) + tx)
                    grid.r[di], grid.g[di], grid.b[di], grid.a[di] = tile_bg
            if name.startswith("icon_"):
                grid.composite_over(plate_cell, dx, dy)
            # Composite sprite from atlas
            src = Canvas(w, h)
            for sy in range(h):
                srow = (y + sy) * ATLAS_W
                drow = sy * w
                for sx in range(w):
                    si = srow + x + sx
                    di = drow + sx
                    src.r[di], src.g[di], src.b[di], src.a[di] = atlas.r[si], atlas.g[si], atlas.b[si], atlas.a[si]
            # Draw icon centered at 62% scale inside plate for true in-game visual preview!
            if name.startswith("icon_"):
                icon_small = Canvas(int(w * 0.62), int(h * 0.62))
                for fn_name, fn in ICON_FUNCS:
                    if fn_name == name:
                        col_draw = RED if name == "icon_suit_red" else (BLACK_SUIT_ACC if name == "icon_suit_black" else WHITE)
                        fn(icon_small, icon_small.w / 100.0, col_draw)
                        break
                ox = dx + (w - icon_small.w) // 2
                oy = dy + (h - icon_small.h) // 2
                grid.composite_over(icon_small, ox, oy)
            else:
                grid.composite_over(src, dx, dy)

        grid_path = os.path.join(verify_dir, "icons_grid.png")
        write_png(grid_path, grid_w, grid_h, grid.to_rgba_bytes())
        print(f"Wrote {grid_path} ({grid_w}x{grid_h})")

    print(f"Wrote {atlas_path} ({ATLAS_W}x{ATLAS_H}, {len(entries)} sprites)")
    print(f"Wrote {cpp_path}")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="/storage/emulated/0/WOB/src/touch")
    ap.add_argument("--verify", default=os.path.join(os.environ.get("TMPDIR", "/tmp"), "touch_verify"))
    args = ap.parse_args()
    build_atlas(args.out, args.verify)
