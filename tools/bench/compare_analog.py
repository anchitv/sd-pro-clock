#!/usr/bin/env python3
"""Compare the bench's analog frames against the float reference.

  python3 tools/bench/compare_analog.py REF_PPM_DIR NEW_PPM_DIR [PNG_OUT_DIR]

REF_PPM_DIR: frames from `BENCH_ANALOG_REF=1 tools/bench/run.sh --filter analog --ppm DIR`
(ref/analog.h, the per-pixel float renderer); NEW_PPM_DIR: the same from the
current analog.h. Per config it prints, per channel, the max and mean absolute
difference in 8-bit terms, the share of pixels where any channel differs by
more than one RGB565 step, and the max difference in RGB565 steps away from
anti-aliased edges (pixels whose reference 3x3 neighbourhood spans more than 4
steps in some channel count as edge pixels). With PNG_OUT_DIR it writes
reference | new | 8x amplified difference side by side per config.
Standard library only.
"""
import os
import struct
import sys
import zlib


def read_ppm(path):
    with open(path, "rb") as f:
        data = f.read()
    parts = data.split(maxsplit=4)
    assert parts[0] == b"P6"
    w, h, mx = int(parts[1]), int(parts[2]), int(parts[3])
    assert mx == 255
    return w, h, parts[4][: w * h * 3]


def write_png(path, w, h, rgb):
    raw = b"".join(b"\x00" + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))

    def chunk(tag, body):
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xFFFFFFFF)

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


SHIFT = (3, 2, 3)  # 8-bit -> RGB565 level (the PPM expands r5/g6/b5 by bit replication)


def compare(ref, new, w, h):
    n = w * h
    mx = [0, 0, 0]
    tot = [0, 0, 0]
    over1 = 0
    max_steps_flat = 0
    max_steps_all = 0
    lev = [[ref[i * 3 + c] >> SHIFT[c] for i in range(n)] for c in range(3)]
    for i in range(n):
        worst = 0
        for c in range(3):
            a, b = ref[i * 3 + c], new[i * 3 + c]
            d = abs(a - b)
            tot[c] += d
            if d > mx[c]:
                mx[c] = d
            s = abs((a >> SHIFT[c]) - (b >> SHIFT[c]))
            if s > worst:
                worst = s
        if worst > 1:
            over1 += 1
        if worst > max_steps_all:
            max_steps_all = worst
        if worst > max_steps_flat:
            x, y = i % w, i // w
            edge = False
            for c in range(3):
                L = lev[c]
                lo = hi = L[i]
                for yy in range(max(0, y - 1), min(h, y + 2)):
                    for xx in range(max(0, x - 1), min(w, x + 2)):
                        v = L[yy * w + xx]
                        lo = min(lo, v)
                        hi = max(hi, v)
                if hi - lo > 4:
                    edge = True
                    break
            if not edge:
                max_steps_flat = worst
    return mx, [t / n for t in tot], over1 / n, max_steps_all, max_steps_flat


def main():
    ref_dir, new_dir = sys.argv[1], sys.argv[2]
    png_dir = sys.argv[3] if len(sys.argv) > 3 else None
    if png_dir:
        os.makedirs(png_dir, exist_ok=True)
    names = sorted(f for f in os.listdir(ref_dir) if f.startswith("analog_") and f.endswith(".ppm"))
    print("%-30s %-17s %-23s %8s %9s %9s" % ("config", "max |d| R/G/B", "mean |d| R/G/B", ">1 step",
                                             "max steps", "non-edge"))
    for name in names:
        p2 = os.path.join(new_dir, name)
        if not os.path.exists(p2):
            print("%-30s missing in %s" % (name, new_dir))
            continue
        w, h, ref = read_ppm(os.path.join(ref_dir, name))
        w2, h2, new = read_ppm(p2)
        assert (w, h) == (w2, h2)
        mx, mean, over1, steps, flat = compare(ref, new, w, h)
        print("%-30s %3d/%3d/%3d       %5.2f/%5.2f/%5.2f       %7.3f%% %9d %9d" % (
            name[:-4], mx[0], mx[1], mx[2], mean[0], mean[1], mean[2], 100 * over1, steps, flat))
        if png_dir:
            gap = 4
            W3 = w * 3 + gap * 2
            out = bytearray(W3 * h * 3)
            for y in range(h):
                for x in range(w):
                    i = (y * w + x) * 3
                    for k, src in enumerate((ref, new)):
                        o = (y * W3 + k * (w + gap) + x) * 3
                        out[o:o + 3] = src[i:i + 3]
                    o = (y * W3 + 2 * (w + gap) + x) * 3
                    for c in range(3):
                        out[o + c] = min(255, abs(ref[i + c] - new[i + c]) * 8)
            write_png(os.path.join(png_dir, name[:-4] + ".png"), W3, h, bytes(out))


if __name__ == "__main__":
    main()
