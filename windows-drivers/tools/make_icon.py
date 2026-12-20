#!/usr/bin/env python3
"""make_icon.py - draws t550.ico: a Galaxy Tab A 9.7 (SM-T550) showing the Windows logo.

    python3 make_icon.py t550.ico [preview.png]

Pure Python, no libraries.  Sizes 16..64 are stored as 32-bit BMP, 256 as PNG.
The tablet is drawn to scale: body 166.8 x 242.5 mm, 9.7" 4:3 screen, home button
below the screen, front camera above it.  The logo uses the proportions of the
Windows 8/10 logo (right side taller, left column narrower).
"""
import math
import struct
import sys
import zlib

SIZES = [16, 20, 24, 32, 40, 48, 64, 256]


def sd_rrect(x, y, x0, y0, x1, y1, r):
    """signed distance to a rounded rectangle (negative inside)"""
    cx, cy = (x0 + x1) * 0.5, (y0 + y1) * 0.5
    qx = abs(x - cx) - ((x1 - x0) * 0.5 - r)
    qy = abs(y - cy) - ((y1 - y0) * 0.5 - r)
    return math.hypot(max(qx, 0.0), max(qy, 0.0)) + min(max(qx, qy), 0.0) - r


def smooth(e0, e1, v):
    t = min(max((v - e0) / (e1 - e0), 0.0), 1.0)
    return t * t * (3.0 - 2.0 * t)


def lerp(a, b, t):
    return tuple(a[i] + (b[i] - a[i]) * t for i in range(3))


def hexc(s):
    return (int(s[0:2], 16) / 255.0, int(s[2:4], 16) / 255.0, int(s[4:6], 16) / 255.0)


THEMES = {
    # body top, body bottom, rim, home fill, home rim, camera
    'dark': dict(body0=hexc('454b54'), body1=hexc('22262c'), rim=hexc('7d8590'),
                 home=hexc('2b3037'), homerim=hexc('808893'), cam=hexc('0b0d10')),
    'light': dict(body0=hexc('ffffff'), body1=hexc('e3e7ec'), rim=hexc('868e98'),
                  home=hexc('eef0f3'), homerim=hexc('9aa2ac'), cam=hexc('4a5058')),
}


class Geo:
    """layout in units of the icon width (0..1), adjusted so small sizes stay readable"""

    def __init__(self, n):
        px = 1.0 / n
        self.n = n
        if n <= 24:     # tiny: use the whole height, no shadow
            self.by0, self.by1 = 0.02, 0.98
        else:
            self.by0, self.by1 = 0.03, 0.95
        h = self.by1 - self.by0
        w = h * 166.8 / 242.5
        self.bx0, self.bx1 = 0.5 - w / 2, 0.5 + w / 2
        self.br = 0.13 * w
        self.rim = max(0.013, 0.85 * px)
        side = max(0.058 * w, self.rim + 0.7 * px)          # 9.6 mm side bezels
        top = max(0.095 * h, self.rim + 1.4 * px)           # 23 mm top/bottom bezels
        self.sx0, self.sx1 = self.bx0 + side, self.bx1 - side
        self.sy0, self.sy1 = self.by0 + top, self.by1 - top
        self.sr = max(0.006, 0.25 * px)
        bottom_mid = (self.sy1 + self.by1) / 2
        self.home = (0.5 - 0.075 * w, bottom_mid - max(0.017, 0.5 * px), 0.5 + 0.075 * w,
                     bottom_mid + max(0.017, 0.5 * px))
        self.cam = (0.5, (self.by0 + self.sy0) / 2, 0.008)
        self.shadow = n >= 32
        # Windows logo (Windows 8/10 proportions, viewBox 88 x 87)
        sw = self.sx1 - self.sx0
        lw = sw * (0.60 if n <= 24 else 0.52)
        self.lx0 = 0.5 - lw / 2
        self.lx1 = 0.5 + lw / 2
        self.lcy = (self.sy0 + self.sy1) / 2 - 0.01
        self.lb = lw * 0.496                                # right half-height
        self.la = self.lb * 0.729                           # left half-height
        self.lgx = self.lx0 + lw * 0.433                    # vertical gap centre
        self.lgw = max(lw * 0.049, 0.8 * px)                # vertical gap width
        self.lgh = 0.088                                    # horizontal gap / local height
        self.lgmin = 0.8 * px


def logo_cov(g, x, y):
    if x < g.lx0 or x > g.lx1:
        return False
    t = (x - g.lx0) / (g.lx1 - g.lx0)
    hh = g.la + (g.lb - g.la) * t
    dy = abs(y - (g.lcy + 0.006 * (0.5 - t)))
    if dy > hh:
        return False
    if abs(x - g.lgx) < g.lgw / 2:
        return False
    if dy < max(g.lgh * hh, g.lgmin) / 2:
        return False
    return True


def over(dst, src, a):
    """dst: premultiplied (r, g, b, a); src: straight colour; a: coverage"""
    if a <= 0.0:
        return dst
    r, gg, b, da = dst
    return (src[0] * a + r * (1 - a), src[1] * a + gg * (1 - a), src[2] * a + b * (1 - a), a + da * (1 - a))


def sample(g, th, x, y):
    c = (0.0, 0.0, 0.0, 0.0)
    # soft shadow under the tablet
    if g.shadow:
        d = sd_rrect(x, y, g.bx0 + 0.004, g.by0 + 0.016, g.bx1 - 0.004, g.by1 + 0.016, g.br)
        a = 0.30 * (1.0 - smooth(-0.01, 0.045, d))
        c = over(c, (0, 0, 0), a)
    d = sd_rrect(x, y, g.bx0, g.by0, g.bx1, g.by1, g.br)
    if d > 0:
        return c
    c = over(c, th['rim'], 1.0)
    if sd_rrect(x, y, g.bx0 + g.rim, g.by0 + g.rim, g.bx1 - g.rim, g.by1 - g.rim, max(g.br - g.rim, 0.001)) <= 0:
        t = (y - g.by0) / (g.by1 - g.by0)
        c = over(c, lerp(th['body0'], th['body1'], t), 1.0)
    # home button and front camera
    hx0, hy0, hx1, hy1 = g.home
    hr = (hy1 - hy0) / 2
    if sd_rrect(x, y, hx0, hy0, hx1, hy1, hr) <= 0:
        c = over(c, th['homerim'], 1.0)
        e = max(0.006, 0.5 / g.n)
        if sd_rrect(x, y, hx0 + e, hy0 + e, hx1 - e, hy1 - e, max(hr - e, 0.001)) <= 0:
            c = over(c, th['home'], 1.0)
    if g.n >= 32 and math.hypot(x - g.cam[0], y - g.cam[1]) <= g.cam[2]:
        c = over(c, th['cam'], 1.0)
    # screen: Windows 10 blue, brightest behind the logo
    if sd_rrect(x, y, g.sx0, g.sy0, g.sx1, g.sy1, g.sr) <= 0:
        dist = math.hypot((x - 0.5) * 1.0, (y - g.lcy) * 0.85)
        col = lerp(hexc('2f8dff'), hexc('03173f'), smooth(0.0, 0.40, dist))
        c = over(c, col, 1.0)
        glow = (0.42 if g.n >= 32 else 0.18) * (1.0 - smooth(0.0, 0.20, dist))
        c = over(c, (0.75, 0.88, 1.0), glow)
        if logo_cov(g, x, y):
            c = over(c, (1.0, 1.0, 1.0), 1.0)
        # faint reflection on the glass
        if g.n >= 48 and (x - g.sx0) + (y - g.sy0) * 0.55 < (g.sx1 - g.sx0) * 0.55:
            c = over(c, (1.0, 1.0, 1.0), 0.045)
    return c


def render(n, theme):
    g = Geo(n)
    th = THEMES[theme]
    ss = 8 if n <= 64 else 3
    rows = []
    for j in range(n):
        row = []
        for i in range(n):
            ar = ag = ab = aa = 0.0
            for sj in range(ss):
                y = (j + (sj + 0.5) / ss) / n
                for si in range(ss):
                    r, gg, b, a = sample(g, th, (i + (si + 0.5) / ss) / n, y)
                    ar += r
                    ag += gg
                    ab += b
                    aa += a
            k = float(ss * ss)
            a = aa / k
            if a > 0.0:
                px = (round(ar / aa * 255), round(ag / aa * 255), round(ab / aa * 255), round(a * 255))
            else:
                px = (0, 0, 0, 0)
            row.append(px)
        rows.append(row)
    return rows


def png(rows):
    n_h, n_w = len(rows), len(rows[0])
    raw = b''.join(b'\x00' + bytes(v for p in row for v in p) for row in rows)

    def chunk(t, d):
        return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)

    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', n_w, n_h, 8, 6, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))


def dib(rows):
    n = len(rows)
    hdr = struct.pack('<IiiHHIIiiII', 40, n, 2 * n, 1, 32, 0, 0, 0, 0, 0, 0)
    xor = b''.join(bytes((p[2], p[1], p[0], p[3])) for row in reversed(rows) for p in row)
    andmask = b'\x00' * (((n + 31) // 32) * 4 * n)
    return hdr + xor + andmask


def ico(images):
    out = struct.pack('<HHH', 0, 1, len(images))
    off = 6 + 16 * len(images)
    data = b''
    for n, blob in images:
        out += struct.pack('<BBBBHHII', n % 256, n % 256, 0, 0, 1, 32, len(blob), off + len(data))
        data += blob
    return out + data


def preview(path, sets):
    """sets: {theme: {size: rows}} -> sheet with every size on a light and a dark background"""
    pad = 12
    zoom = [(16, 8), (32, 4)]
    width = pad + sum(s + pad for s in SIZES if s < 256) + 128 + pad + sum(s * z + pad for s, z in zoom)
    height = (128 + 2 * pad) * 2 * len(sets)
    sheet = [[(0, 0, 0, 255)] * width for _ in range(height)]
    y0 = 0
    for theme in sets:
        for bg in ((255, 255, 255), (32, 32, 32)):
            for j in range(128 + 2 * pad):
                for i in range(width):
                    sheet[y0 + j][i] = bg + (255,)

            def put(rows, x, y, z=1):
                for j, row in enumerate(rows):
                    for i, p in enumerate(row):
                        a = p[3] / 255.0
                        px = tuple(round(p[k] * a + bg[k] * (1 - a)) for k in range(3)) + (255,)
                        for dj in range(z):
                            for di in range(z):
                                sheet[y + j * z + dj][x + i * z + di] = px

            x = pad
            for s in SIZES:
                if s < 256:
                    put(sets[theme][s], x, y0 + pad + 128 - s)
                    x += s + pad
            big = sets[theme][256]
            put([[big[j * 2][i * 2] for i in range(128)] for j in range(128)], x, y0 + pad)
            x += 128 + pad
            for s, z in zoom:
                put(sets[theme][s], x, y0 + pad + 128 - s * z, z)
                x += s * z + pad
            y0 += 128 + 2 * pad
    open(path, 'wb').write(png(sheet))


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else 't550.ico'
    themes = sys.argv[3:] if len(sys.argv) > 3 else ['dark']
    sets = {t: {n: render(n, t) for n in SIZES} for t in themes}
    first = sets[themes[0]]
    blob = ico([(n, png(first[n]) if n >= 256 else dib(first[n])) for n in SIZES])
    open(out, 'wb').write(blob)
    print('%s: %d bytes, sizes %s, theme %s' % (out, len(blob), SIZES, themes[0]))
    if len(sys.argv) > 2:
        preview(sys.argv[2], sets)
        print('preview:', sys.argv[2])


if __name__ == '__main__':
    main()
