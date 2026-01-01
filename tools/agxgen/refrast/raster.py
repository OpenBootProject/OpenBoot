# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Geometry of the reference rasteriser: clipping, viewport transform, fixed-point triangle setup, coverage with the top-left rule, MSAA sample patterns, interpolation.

Rules (status P = public D3D11 / Metal rule, H = our assumption; the corpus validation in REFRAST.md says on how many scenes each was exercised):
  P  clip space z in [0, w] (Metal / D3D), clipping against near (z >= 0) and far (z <= w) when depth clip is on; w > 0 always (plane w >= 1e-6).  There is NO clipping against the
     left / right / top / bottom planes (guard-band free): the triangle is rasterised with edge functions in the viewport, and only pixels whose centre lies inside
     viewport and scissor and render area are produced.
  P  viewport transform x = vx + vw * (x/w + 1) / 2, y = vy + vh * (1 - y/w) / 2, z = znear + (zfar - znear) * z/w   (reference 5.5; framebuffer origin top-left, y down)
  P  pixel centres at +0.5; sample positions of 1/2/4/8 samples = the D3D standard patterns in 1/16 pixel (reference 5.11)
  H  vertices are snapped to a fixed-point grid of 8 sub-pixel bits (1/256 pixel), round to nearest (ties to even).  The precision of the hardware is UNKNOWN to us: pixels
     near an edge are where differences will show, which is why every pixel within one pixel of an edge is classified EDGE
  P  top-left fill rule on the snapped coordinates: a sample exactly on an edge is covered iff the edge is a top edge (horizontal, interior below) or a left edge
  P  perspective-correct interpolation: weights b_k / w_k normalised; z (depth) interpolates linearly in screen space; flat takes the provoking (first) vertex; noperspective
     interpolates with the screen-space barycentrics
  P  front face: the triangle is clockwise as seen on the screen (y down) -> front when front_face is 'cw'
  H  lines: a rectangle one pixel wide around the segment (no end extension), same coverage rules, all pixels EDGE;  points: a square of point_size pixels around the vertex, EDGE
"""
import math

from .pixfmt import f32

SUB = 8
ONE = 1 << SUB
SAMPLE_POS = {1: [(8, 8)],
              2: [(12, 12), (4, 4)],
              4: [(6, 2), (14, 6), (2, 10), (10, 14)],
              8: [(9, 5), (7, 11), (13, 9), (5, 3), (3, 13), (1, 7), (11, 15), (15, 1)]}      # 1/16 pixel from the pixel's top-left corner


class SV:
    """screen-space vertex: fixed-point x, y (1/256 px), float x, y, z (viewport depth), iw = 1/w, varyings dict"""
    __slots__ = ('fx', 'fy', 'x', 'y', 'z', 'iw', 'v')

    def __init__(self, x, y, z, iw, v):
        self.x, self.y, self.z, self.iw, self.v = x, y, z, iw, v
        self.fx = round(x * ONE)
        self.fy = round(y * ONE)


def _lerp_v(a, b, t):
    return {k: tuple(a[k][i] + (b[k][i] - a[k][i]) * t for i in range(len(a[k]))) for k in a}


def clip_polygon(verts, clip_z):
    """verts: list of (pos(x, y, z, w), varyings); Sutherland-Hodgman against z >= 0, z <= w (if clip_z) and w >= 1e-6.  Returns the clipped polygon, same element type"""
    planes = [lambda p: p[3] - 1e-6]
    if clip_z:
        planes = [lambda p: p[2], lambda p: p[3] - p[2]] + planes
    poly = list(verts)
    for d in planes:
        if not poly:
            break
        out = []
        n = len(poly)
        for i in range(n):
            a, b = poly[i], poly[(i + 1) % n]
            da, db = d(a[0]), d(b[0])
            if da >= 0:
                out.append(a)
            if (da >= 0) != (db >= 0):
                t = da / (da - db)
                pos = tuple(a[0][k] + (b[0][k] - a[0][k]) * t for k in range(4))
                out.append((pos, _lerp_v(a[1], b[1], t) if a[1] else {}))
        poly = out
    return poly


def to_screen(pos, v, vp, vz=None):
    x, y, z, w = pos
    iw = 1.0 / w
    sx = vp.x + vp.w * 0.5 * (x * iw + 1.0)
    sy = vp.y + vp.h * 0.5 * (1.0 - y * iw)
    sz = f32(vp.znear + (vp.zfar - vp.znear) * (z * iw))        # the device's vertex depth is a float32: ties of the depth-range transform go to even (m5c, g09)
    return SV(sx, sy, sz, iw, v)


def area2(a, b, c):
    return (b.fx - a.fx) * (c.fy - a.fy) - (c.fx - a.fx) * (b.fy - a.fy)


class Tri:
    """one positively oriented triangle in fixed point (v0, v1, v2 with area2 > 0); `bnd[k]` says whether the edge opposite vertex k is a boundary of the original primitive"""

    def __init__(self, v0, v1, v2, bnd=(True, True, True)):
        a2 = area2(v0, v1, v2)
        self.swapped = a2 < 0
        if a2 < 0:
            v1, v2 = v2, v1
            bnd = (bnd[0], bnd[2], bnd[1])
            a2 = -a2
        self.v = (v0, v1, v2)
        self.a2 = a2
        self.bnd = bnd
        # edge k is opposite vertex k: e0 = v1 -> v2, e1 = v2 -> v0, e2 = v0 -> v1;  e(P) = dx * (Py - ay) - dy * (Px - ax) = A * Px + B * Py + C  (all integers, 1/256 px units)
        self.co = []
        self.tl = []
        self.thr = []
        for a, b in ((v1, v2), (v2, v0), (v0, v1)):
            dx, dy = b.fx - a.fx, b.fy - a.fy
            self.co.append((-dy, dx, -dx * a.fy + dy * a.fx))
            self.tl.append((dy == 0 and dx > 0) or dy < 0)
            self.thr.append(math.hypot(dx, dy) * ONE)          # |e| < thr  <=>  distance to the edge line < 1 pixel

    def bary(self, fx, fy):
        """non-perspective barycentric weights at the fixed-point position (fx, fy) (floats allowed)"""
        a2 = float(self.a2)
        return tuple((A * fx + B * fy + C) / a2 for A, B, C in self.co)

    def slopes(self):
        """|dz/dx|, |dz/dy| of the screen-space depth in depth units per pixel"""
        a2 = float(self.a2)
        dzx = sum(self.v[k].z * self.co[k][0] for k in range(3)) * ONE / a2
        dzy = sum(self.v[k].z * self.co[k][1] for k in range(3)) * ONE / a2
        return dzx, dzy

    def pixels(self, rect, ns, force_edge=False):
        """list of (px, py, covmask, band): covmask has one bit per covered sample, band = EDGE class.  rect = (x0, y0, x1, y1) exclusive pixel bounds"""
        v0, v1, v2 = self.v
        minx = min(v.fx for v in self.v)
        maxx = max(v.fx for v in self.v)
        miny = min(v.fy for v in self.v)
        maxy = max(v.fy for v in self.v)
        # one extra pixel for the classification band
        x0 = max(rect[0], (minx >> SUB) - 1)
        x1 = min(rect[2], (maxx >> SUB) + 2)
        y0 = max(rect[1], (miny >> SUB) - 1)
        y1 = min(rect[3], (maxy >> SUB) + 2)
        out = []
        (A0, B0, C0), (A1, B1, C1), (A2_, B2, C2) = self.co
        t0, t1, t2 = self.tl
        h0, h1, h2 = self.thr
        bn0, bn1, bn2 = self.bnd
        spos = [(sx * 16, sy * 16) for sx, sy in SAMPLE_POS[ns]]
        full = (1 << ns) - 1
        for py in range(y0, y1):
            cy = py * ONE + ONE // 2
            r0 = B0 * cy + C0
            r1 = B1 * cy + C1
            r2 = B2 * cy + C2
            for px in range(x0, x1):
                cx = px * ONE + ONE // 2
                e0 = A0 * cx + r0
                e1 = A1 * cx + r1
                e2 = A2_ * cx + r2
                # band: within one pixel of a boundary edge and not more than one pixel outside any boundary edge (diagonals of a fan: not outside)
                if (e0 <= -h0 if bn0 else e0 < 0) or (e1 <= -h1 if bn1 else e1 < 0) or (e2 <= -h2 if bn2 else e2 < 0):
                    band = False
                    inside_band = False
                else:
                    inside_band = True
                    band = (bn0 and -h0 < e0 < h0) or (bn1 and -h1 < e1 < h1) or (bn2 and -h2 < e2 < h2)
                if ns == 1:
                    cov = 1 if ((e0 > 0 or (e0 == 0 and t0)) and (e1 > 0 or (e1 == 0 and t1)) and (e2 > 0 or (e2 == 0 and t2))) else 0
                else:
                    cov = 0
                    ox, oy = px * ONE, py * ONE
                    for s, (sx, sy) in enumerate(spos):
                        X, Y = ox + sx, oy + sy
                        f0 = A0 * X + B0 * Y + C0
                        f1 = A1 * X + B1 * Y + C1
                        f2 = A2_ * X + B2 * Y + C2
                        if (f0 > 0 or (f0 == 0 and t0)) and (f1 > 0 or (f1 == 0 and t1)) and (f2 > 0 or (f2 == 0 and t2)):
                            cov |= 1 << s
                    if cov and cov != full:
                        band = True
                if cov or (band and inside_band):
                    out.append((px, py, cov, band or force_edge))
        return out
