#!/usr/bin/env python3
"""Rasterises the 14 weather icons (Material Design Icons, style 2) from the approved
preview (previews/weather-icons.html) into components/sd_pro_clock/icons_data.h:
4-bit anti-aliased alpha, sizes 28/32/40/48/64, one colour per condition (tinted at
draw time by the firmware).

Pure stdlib. Run: python3 tools/gen_icons.py
"""
import math
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, 'previews', 'weather-icons.html')
OUT = os.path.join(ROOT, 'components', 'sd_pro_clock', 'icons_data.h')
PREVIEW = os.path.join(ROOT, 'tools', 'out', 'icons_preview.txt')

SIZES = [28, 32, 40, 48, 64]
CONDITIONS = ['sunny', 'clear-night', 'partlycloudy', 'cloudy', 'fog', 'rainy', 'pouring',
              'snowy', 'snowy-rainy', 'hail', 'lightning', 'lightning-rainy', 'windy', 'exceptional']
# style-2 colours from the approved preview (verified against the file at runtime)
EXPECT = {
    'sunny': '#FFB300', 'clear-night': '#FFE082', 'partlycloudy': '#CFD8DC', 'cloudy': '#CFD8DC',
    'fog': '#CFD8DC', 'rainy': '#4FC3F7', 'pouring': '#4FC3F7', 'snowy': '#E1F5FE',
    'snowy-rainy': '#4FC3F7', 'hail': '#E1F5FE', 'lightning': '#FFEB3B',
    'lightning-rainy': '#FFEB3B', 'windy': '#CFD8DC', 'exceptional': '#EF5350',
}


# ---------------------------------------------------------------- path parsing

def parse_path_d(d):
    """Robust parser: returns list of subpaths, each a list of (x,y) points."""
    # tokenise: commands and numbers
    toks = re.findall(r'[MmLlHhVvCcSsQqTtAaZz]|[-+]?(?:\d*\.\d+|\d+)(?:[eE][-+]?\d+)?', d)
    pos = 0

    def next_num():
        nonlocal pos
        if pos >= len(toks):
            raise ValueError('truncated path: expected number')
        if at_cmd():
            raise ValueError(f'malformed path: expected number, got command {toks[pos]!r} at token {pos}')
        v = float(toks[pos])
        pos += 1
        return v

    def at_cmd():
        return pos < len(toks) and bool(re.match(r'^[MmLlHhVvCcSsQqTtAaZz]$', toks[pos]))

    subpaths = []
    cur = []
    x = y = 0.0
    sx = sy = 0.0          # subpath start
    cmd = None
    px = py = None         # previous cubic control point (for S)
    qx = qy = None         # previous quad control point (for T)

    def flatten_cubic(x0, y0, x1, y1, x2, y2, x3, y3, out, depth=0):
        # adaptive subdivision by flatness
        dx, dy = x3 - x0, y3 - y0
        len2 = dx * dx + dy * dy
        if len2 < 1e-9:
            d1 = math.hypot(x1 - x0, y1 - y0)
            d2 = math.hypot(x2 - x3, y2 - y3)
        else:
            t = ((x1 - x0) * dx + (y1 - y0) * dy) / len2
            t = max(0.0, min(1.0, t))
            cx0, cy0 = x0 + t * dx, y0 + t * dy
            d1 = math.hypot(x1 - cx0, y1 - cy0)
            t2 = ((x2 - x0) * dx + (y2 - y0) * dy) / len2
            t2 = max(0.0, min(1.0, t2))
            cx1, cy1 = x0 + t2 * dx, y0 + t2 * dy
            d2 = math.hypot(x2 - cx1, y2 - cy1)
        # flatness: control points close to the chord
        if (d1 + d2) * (d1 + d2) < 0.0004 * len2 + 1e-9 or depth > 12:
            out.append((x3, y3))
            return
        mx1, my1 = (x0 + x1) / 2, (y0 + y1) / 2
        mx2, my2 = (x1 + x2) / 2, (y1 + y2) / 2
        mx, my = (mx1 + mx2) / 2, (my1 + my2) / 2
        flatten_cubic(x0, y0, mx1, my1, mx, my, mx, my, out, depth + 1)
        flatten_cubic(mx, my, mx2, my2, x2, y2, x3, y3, out, depth + 1)

    def flatten_quad(x0, y0, cx, cy, x1, y1, out, depth=0):
        # elevate to cubic then reuse the cubic flattener
        x1c = x0 + 2 / 3 * (cx - x0)
        y1c = y0 + 2 / 3 * (cy - y0)
        x2c = x1 + 2 / 3 * (cx - x1)
        y2c = y1 + 2 / 3 * (cy - y1)
        flatten_cubic(x0, y0, x1c, y1c, x2c, y2c, x1, y1, out, depth)

    def flatten_arc(x0, y0, rx, ry, phi, large, sweep, x1, y1, out):
        # endpoint -> centre parameterisation (SVG spec F.6), then sample
        if rx == 0 or ry == 0:
            out.append((x1, y1))
            return
        rx, ry = abs(rx), abs(ry)
        phi = math.radians(phi)
        cp, sp = math.cos(phi), math.sin(phi)
        dx, dy = (x0 - x1) / 2, (y0 - y1) / 2
        x1p = cp * dx + sp * dy
        y1p = -sp * dx + cp * dy
        lam = x1p * x1p / (rx * rx) + y1p * y1p / (ry * ry)
        if lam > 1:
            s = math.sqrt(lam)
            rx, ry = rx * s, ry * s
        num = rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p
        den = rx * rx * y1p * y1p + ry * ry * x1p * x1p
        co = 0.0 if den == 0 else max(0.0, num / den)
        sq = math.sqrt(co)
        if large == sweep:
            sq = -sq
        cxp = sq * rx * y1p / ry
        cyp = -sq * ry * x1p / rx
        cx = cp * cxp - sp * cyp + (x0 + x1) / 2
        cy = sp * cxp + cp * cyp + (y0 + y1) / 2

        def ang(ux, uy, vx, vy):
            d = math.hypot(ux, uy) * math.hypot(vx, vy)
            if d == 0:
                return 0.0
            c = max(-1.0, min(1.0, (ux * vx + uy * vy) / d))
            a = math.acos(c)
            return -a if (ux * vy - uy * vx) < 0 else a

        th1 = ang(1, 0, (x1p - cxp) / rx, (y1p - cyp) / ry)
        dth = ang((x1p - cxp) / rx, (y1p - cyp) / ry, (-x1p - cxp) / rx, (-y1p - cyp) / ry)
        # dth is the short signed angle between the start and end vectors. The centre
        # selection above already encodes the sweep direction; for large arcs the
        # path takes the long way round, so flip dth to the complementary angle.
        if large:
            dth = dth - 2 * math.pi if dth > 0 else dth + 2 * math.pi
        # sample
        n = max(8, int(abs(dth) / (math.pi / 24)))
        for k in range(1, n + 1):
            th = th1 + dth * k / n
            ux, uy = rx * math.cos(th), ry * math.sin(th)
            out.append((cp * ux - sp * uy + cx, sp * ux + cp * uy + cy))

    while pos < len(toks):
        if at_cmd():
            cmd = toks[pos]
            pos += 1
        elif cmd is None:
            raise ValueError('path does not start with a command')
        c = cmd
        if c == 'M':
            if cur:
                subpaths.append(cur)
            x, y = next_num(), next_num()
            cur = [(x, y)]
            sx, sy = x, y
            cmd = 'L'
        elif c == 'm':
            if cur:
                subpaths.append(cur)
            x, y = x + next_num(), y + next_num()
            cur = [(x, y)]
            sx, sy = x, y
            cmd = 'l'
        elif c == 'L':
            x, y = next_num(), next_num()
            cur.append((x, y))
        elif c == 'l':
            x, y = x + next_num(), y + next_num()
            cur.append((x, y))
        elif c == 'H':
            x = next_num()
            cur.append((x, y))
        elif c == 'h':
            x += next_num()
            cur.append((x, y))
        elif c == 'V':
            y = next_num()
            cur.append((x, y))
        elif c == 'v':
            y += next_num()
            cur.append((x, y))
        elif c == 'C':
            x1, y1, x2, y2, x, y = next_num(), next_num(), next_num(), next_num(), next_num(), next_num()
            flatten_cubic(cur[-1][0], cur[-1][1], x1, y1, x2, y2, x, y, cur)
            px, py = x2, y2
        elif c == 'c':
            x1, y1 = x + next_num(), y + next_num()
            x2, y2 = x + next_num(), y + next_num()
            x, y = x + next_num(), y + next_num()
            flatten_cubic(cur[-1][0], cur[-1][1], x1, y1, x2, y2, x, y, cur)
            px, py = x2, y2
        elif c == 'S':
            x2, y2, x, y = next_num(), next_num(), next_num(), next_num()
            x0, y0 = cur[-1]
            if px is not None:
                x1, y1 = 2 * x0 - px, 2 * y0 - py
            else:
                x1, y1 = x0, y0
            flatten_cubic(x0, y0, x1, y1, x2, y2, x, y, cur)
            px, py = x2, y2
        elif c == 's':
            x2, y2 = x + next_num(), y + next_num()
            x, y = x + next_num(), y + next_num()
            x0, y0 = cur[-1]
            if px is not None:
                x1, y1 = 2 * x0 - px, 2 * y0 - py
            else:
                x1, y1 = x0, y0
            flatten_cubic(x0, y0, x1, y1, x2, y2, x, y, cur)
            px, py = x2, y2
        elif c == 'Q':
            cx, cy, x, y = next_num(), next_num(), next_num(), next_num()
            flatten_quad(cur[-1][0], cur[-1][1], cx, cy, x, y, cur)
            qx, qy = cx, cy
        elif c == 'q':
            cx, cy = x + next_num(), y + next_num()
            x, y = x + next_num(), y + next_num()
            flatten_quad(cur[-1][0], cur[-1][1], cx, cy, x, y, cur)
            qx, qy = cx, cy
        elif c == 'T':
            x, y = next_num(), next_num()
            x0, y0 = cur[-1]
            if qx is not None:
                cx, cy = 2 * x0 - qx, 2 * y0 - qy
            else:
                cx, cy = x0, y0
            flatten_quad(x0, y0, cx, cy, x, y, cur)
            qx, qy = cx, cy
        elif c == 't':
            x, y = x + next_num(), y + next_num()
            x0, y0 = cur[-1]
            if qx is not None:
                cx, cy = 2 * x0 - qx, 2 * y0 - qy
            else:
                cx, cy = x0, y0
            flatten_quad(x0, y0, cx, cy, x, y, cur)
            qx, qy = cx, cy
        elif c in 'Aa':
            rx, ry, rot, large, sweep = next_num(), next_num(), next_num(), next_num(), next_num()
            if c == 'a':
                x, y = x + next_num(), y + next_num()
            else:
                x, y = next_num(), next_num()
            flatten_arc(cur[-1][0], cur[-1][1], rx, ry, rot, int(large), int(sweep), x, y, cur)
        elif c in 'Zz':
            if cur and cur[-1] != (sx, sy):
                cur.append((sx, sy))
            subpaths.append(cur)
            cur = []
            x, y = sx, sy
            px = py = qx = qy = None
        else:
            raise ValueError(f'unsupported command {c}')
        # reset smoothing state on non-curve commands
        if c not in 'CcsS':
            px = py = None
        if c not in 'QqTt':
            qx = qy = None
    if cur:
        subpaths.append(cur)
    return subpaths


# ---------------------------------------------------------------- rasterising

def rasterise(subpaths, size):
    """Same as rasterise but simpler/clearer: sample grid then pack."""
    k = size / 24.0
    segs = []
    for sp in subpaths:
        n = len(sp)
        for i in range(n):
            x0, y0 = sp[i]
            x1, y1 = sp[(i + 1) % n]
            segs.append((x0 * k, y0 * k, x1 * k, y1 * k))
    alpha = bytearray(size * size)
    for py in range(size):
        for j in range(4):
            sy = py + (j + 0.5) / 4.0
            xs = []
            for x0, y0, x1, y1 in segs:
                if y0 == y1:
                    continue
                if y0 <= sy < y1:
                    xs.append((x0 + (sy - y0) / (y1 - y0) * (x1 - x0), 1))
                elif y1 <= sy < y0:
                    xs.append((x0 + (sy - y0) / (y1 - y0) * (x1 - x0), -1))
            if not xs:
                continue
            xs.sort()
            intervals = []
            w = 0
            for idx, (x, d) in enumerate(xs):
                w += d
                if idx + 1 < len(xs) and w != 0 and xs[idx + 1][0] > x:
                    intervals.append((x, xs[idx + 1][0]))
            for i in range(4):
                ii = 0
                for px in range(size):
                    sxx = px + (i + 0.5) / 4.0
                    while ii < len(intervals) and intervals[ii][1] <= sxx:
                        ii += 1
                    if ii < len(intervals) and intervals[ii][0] <= sxx:
                        alpha[py * size + px] += 1
    # pack 2 px per byte, high nibble first, rows of (size + 1) // 2 bytes (as icons.h reads them)
    stride = (size + 1) // 2
    out = bytearray(stride * size)
    for py in range(size):
        for px in range(size):
            a = (alpha[py * size + px] * 15 + 8) // 16
            if a > 15:
                a = 15
            if px & 1:
                out[py * stride + (px >> 1)] |= a
            else:
                out[py * stride + (px >> 1)] = a << 4
    return bytes(out), alpha


# ---------------------------------------------------------------- extraction

def extract():
    html = open(SRC).read()
    m = re.search(r'<section id="style-2">(.*?)</section>', html, re.S)
    if not m:
        sys.exit('style-2 section not found')
    sec = m.group(1)
    cells = re.findall(
        r'<div class="cell"><div class="cellico"><svg[^>]*fill="(#[0-9A-Fa-f]{6})"[^>]*>.*?<path d="([^"]+)"\s*/?>.*?</svg></div><div class="cellname">([^<]+)</div>',
        sec, re.S)
    if len(cells) != 14:
        sys.exit(f'expected 14 cells, found {len(cells)}')
    icons = []
    for fill, d, name in cells:
        name = name.strip()
        cond = 'windy' if name.startswith('windy') else name
        if cond not in CONDITIONS:
            sys.exit(f'unexpected cell name {name!r}')
        if fill.upper() != EXPECT[cond]:
            sys.exit(f'colour mismatch for {cond}: {fill} != {EXPECT[cond]}')
        icons.append((cond, fill.upper(), d))
    order = {c: i for i, c in enumerate(CONDITIONS)}
    icons.sort(key=lambda t: order[t[0]])
    return icons


def main():
    icons = extract()
    blobs = []
    table = []  # (offset, size) per (cond, size)
    report = []
    for cond, fill, d in icons:
        subs = parse_path_d(d)
        row = []
        for size in SIZES:
            data, alpha = rasterise(subs, size)
            off = sum(len(b) for b in blobs)
            blobs.append(data)
            row.append((off, size))
            if size == 64:
                ink = sum(1 for a in alpha if a > 0)
                report.append((cond, fill, 100.0 * ink / (size * size)))
        table.append(row)
    blob = b''.join(blobs)
    total = len(blob)

    # ---- C header
    out = []
    out.append('// Generated by tools/gen_icons.py from previews/weather-icons.html (style 2) — do not edit.')
    out.append('// Material Design Icons (Pictogrammers, Apache 2.0). One colour per condition;')
    out.append('// the firmware tints the 4-bit alpha at draw time. Total pixel data: %d bytes.' % total)
    out.append('#pragma once')
    out.append('#include <cstdint>')
    out.append('')
    out.append('namespace icons {')
    out.append('')
    out.append('// Condition indices, shared with sky.h:')
    out.append('//  0 sunny           1 clear-night      2 partlycloudy       3 cloudy')
    out.append('//  4 fog             5 rainy            6 pouring            7 snowy')
    out.append('//  8 snowy-rainy     9 hail            10 lightning         11 lightning-rainy')
    out.append('// 12 windy           13 exceptional')
    out.append('struct IconSlice {')
    out.append('  const uint8_t *data;  // 4-bit alpha: pixel (x,y) = data[y*((w+1)/2) + (x>>1)], high nibble = even x')
    out.append('  uint8_t size;         // width = height in px')
    out.append('};')
    out.append('')
    out.append('// [condition][size index]; size index 0..4 = 28, 32, 40, 48, 64 px.')
    out.append('extern const IconSlice kIcon[14][5];')
    out.append('')
    out.append('// Style-2 colour per condition, RGB565.')
    out.append('extern const uint16_t kColor[14];')
    out.append('')
    out.append('namespace impl {')
    out.append(f'inline constexpr uint8_t kBlob[{total}] = {{')
    for i in range(0, total, 20):
        out.append('  ' + ','.join('0x%02x' % b for b in blob[i:i + 20]) + ',')
    out.append('};')
    out.append('')
    out.append('}  // namespace impl')
    out.append('')
    out.append('inline const IconSlice kIcon[14][5] = {')
    for ci, row in enumerate(table):
        out.append('  {')
        for off, size in row:
            out.append(f'    {{impl::kBlob + {off}, {size}}},')
        out.append('  },')
    out.append('};')
    out.append('')
    out.append('inline const uint16_t kColor[14] = {')
    line = '  '
    for cond, fill, d in icons:
        r, g, b = int(fill[1:3], 16), int(fill[3:5], 16), int(fill[5:7], 16)
        v = (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3)
        line += f'0x{v:04x}, '
        if len(line) > 90:
            out.append(line.rstrip())
            line = '  '
    out.append(line.rstrip())
    out.append('};')
    out.append('')
    out.append('}  // namespace icons')

    # ---- ASCII preview (coverage 0..16 scaled onto the ramp)
    chars = ' .:-+*#'

    def ramp(a):
        return chars[(a * (len(chars) - 1) + 8) // 16]

    pv = []
    for cond, fill, d in icons:
        subs = parse_path_d(d)
        data, alpha = rasterise(subs, 64)
        pv.append(f'=== {cond}  {fill}  (64px)\n')
        for py in range(64):
            pv.append(''.join(ramp(alpha[py * 64 + px]) for px in range(64)) + '\n')
        data28, alpha28 = rasterise(subs, 28)
        pv.append(f'--- {cond} (28px)\n')
        for py in range(28):
            pv.append(''.join(ramp(alpha28[py * 28 + px]) for px in range(28)) + '\n')
        pv.append('\n')

    # everything built: write both to temp files beside their targets, then
    # move them into place (a failed write leaves both old files untouched)
    os.makedirs(os.path.dirname(PREVIEW), exist_ok=True)
    tmp_out, tmp_pv = OUT + '.tmp', PREVIEW + '.tmp'
    try:
        with open(tmp_out, 'w') as f:
            f.write('\n'.join(out) + '\n')
        with open(tmp_pv, 'w') as f:
            f.write(''.join(pv))
        os.replace(tmp_out, OUT)
        os.replace(tmp_pv, PREVIEW)
    finally:
        for t in (tmp_out, tmp_pv):
            if os.path.exists(t):
                os.remove(t)

    print(f'wrote {OUT} ({os.path.getsize(OUT)} bytes, {total} bytes of pixel data)')
    print(f'wrote {PREVIEW}')
    for cond, fill, cov in report:
        print(f'  {cond:16s} {fill}  ink {cov:5.1f}%')


if __name__ == '__main__':
    main()