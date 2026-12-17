"""Checks tools/gen_icons.py without writing any files: the rasteriser's
coverage (a fully covered pixel reaches alpha 15, horizontal and vertical
anti-aliasing both count, so a half-covered pixel gets a mid value), the
packing (rows of (size + 1) // 2 bytes, high nibble = even x, as icons.h reads
them) and the path parser's refusal of malformed paths.

Run from the project root:
    python3 -I tests/test_gen_icons.py -v
"""
import importlib.util
import os
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOL = os.path.join(ROOT, "tools", "gen_icons.py")


def load_tool():
    # importing runs no generator code (main() is behind __name__ == "__main__")
    spec = importlib.util.spec_from_file_location("gen_icons", TOOL)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


gi = load_tool()


def nibble(data, size, x, y):
    b = data[y * ((size + 1) // 2) + (x >> 1)]
    return (b >> 4) & 15 if x % 2 == 0 else b & 15


class RasteriseTest(unittest.TestCase):
    def test_full_square_is_solid(self):
        # the whole 24x24 viewBox: every pixel fully covered
        subs = gi.parse_path_d("M0 0H24V24H0Z")
        data, alpha = gi.rasterise(subs, 28)
        self.assertEqual(max(alpha), 16)
        self.assertEqual(len(data), 28 * 14)
        self.assertEqual(set(data), {0xFF})
        self.assertEqual(nibble(data, 28, 0, 0), 15)

    def test_half_covered_pixel_is_mid_value(self):
        # size 24 -> 1 viewBox unit per pixel; the square's left edge at x = 4.5
        subs = gi.parse_path_d("M4.5 4H10V10H4.5Z")
        data, alpha = gi.rasterise(subs, 24)
        self.assertEqual(alpha[5 * 24 + 4], 8)        # half the 4x4 samples
        self.assertEqual(nibble(data, 24, 4, 5), 8)   # (8 * 15 + 8) // 16
        self.assertEqual(nibble(data, 24, 5, 5), 15)  # inside
        self.assertEqual(nibble(data, 24, 3, 5), 0)   # outside
        # a horizontal edge at y = 4.5 gives the same mid value
        data, alpha = gi.rasterise(gi.parse_path_d("M4 4.5H10V10H4Z"), 24)
        self.assertEqual(alpha[4 * 24 + 5], 8)

    def test_odd_size_uses_row_stride(self):
        subs = gi.parse_path_d("M0 0H24V24H0Z")
        data, _ = gi.rasterise(subs, 3)
        self.assertEqual(len(data), 3 * 2)
        # x = 2 is the high nibble of each row's second byte; the pad nibble stays 0
        self.assertEqual([data[1], data[3], data[5]], [0xF0, 0xF0, 0xF0])


class ParsePathTest(unittest.TestCase):
    def test_parses_commas_and_implicit_lineto(self):
        subs = gi.parse_path_d("M1,2 3,4 5,6z")
        self.assertEqual(subs[0], [(1.0, 2.0), (3.0, 4.0), (5.0, 6.0), (1.0, 2.0)])

    def test_command_where_a_number_is_expected_raises(self):
        with self.assertRaises(ValueError):
            gi.parse_path_d("M 1 L 2 Z")

    def test_truncated_path_raises(self):
        with self.assertRaises(ValueError):
            gi.parse_path_d("M1 2 L 3")


if __name__ == "__main__":
    unittest.main()
