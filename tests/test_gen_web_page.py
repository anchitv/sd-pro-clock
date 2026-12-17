"""Checks tools/gen_web_page.py: the webui page header it emits, the exact
deflate round-trip, and every refusal guard (missing/unreadable input, no
</html>, compressed size over the 110 KB budget, zero-length output) —
including that a failed run leaves no (partial) output file behind.

Run from the project root:
    python3 -I tests/test_gen_web_page.py -v
"""
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile
import types
import unittest
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOL = os.path.join(ROOT, "tools", "gen_web_page.py")

SAMPLE = b"""<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>SD Pro Clock settings</title></head>
<body><h1>Settings</h1><p>some section text</p>
<script>const a = 1; function f(x){return x+1;}</script>
</body></html>"""


def load_tool():
    spec = importlib.util.spec_from_file_location("gen_web_page", TOOL)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def parse_header(text):
    """The bytes of the PAGE_DEFLATED array in a generated header."""
    body = text[text.index("PAGE_DEFLATED[") :]
    body = body[body.index("{") : body.index("};")]
    return bytes(int(h, 16) for h in re.findall(r"0x([0-9a-f]{2})\b", body))


def header_len(text):
    match = re.search(r"PAGE_DEFLATED_LEN\s*=\s*(\d+)\s*;", text)
    return int(match.group(1))


def run_tool(*args):
    return subprocess.run([sys.executable, "-I", TOOL, *args],
                          capture_output=True, text=True)


class CompressTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tool = load_tool()

    def test_roundtrip_small_page(self):
        self.assertEqual(zlib.decompress(self.tool.compress(SAMPLE)), SAMPLE)

    def test_roundtrip_repetitive_page(self):
        data = b"<div>repeated line of markup</div>\n" * 4000 + b"</html>"
        self.assertEqual(zlib.decompress(self.tool.compress(data)), data)

    def test_roundtrip_binary_content(self):
        data = bytes(range(256)) * 40 + b"</html>"
        self.assertEqual(zlib.decompress(self.tool.compress(data)), data)

    def test_stream_is_zlib_wbits15(self):
        # HTTP "deflate" Content-Encoding: a zlib stream with a 32 KiB window,
        # i.e. the first byte is CM=8, CINFO=7 -> 0x78.
        blob = self.tool.compress(SAMPLE)
        self.assertEqual(blob[0], 0x78)
        self.assertEqual(zlib.decompress(blob, 15), SAMPLE)

    def test_compress_rejects_zero_length_output(self):
        class FakeCompressor:
            def compress(self, data):
                return b""

            def flush(self):
                return b""

        fake_zlib = types.SimpleNamespace(
            DEFLATED=zlib.DEFLATED, compressobj=lambda *a, **k: FakeCompressor())
        saved = self.tool.zlib
        self.tool.zlib = fake_zlib
        try:
            with self.assertRaisesRegex(ValueError, "zero-length"):
                self.tool.compress(SAMPLE)
        finally:
            self.tool.zlib = saved


class ValidateTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tool = load_tool()

    def test_accepts_page_with_closing_tag(self):
        self.assertIsNone(self.tool.validate(SAMPLE))

    def test_accepts_uppercase_closing_tag(self):
        self.assertIsNone(self.tool.validate(b"<HTML><body>x</BODY></HTML>"))

    def test_rejects_missing_closing_tag(self):
        with self.assertRaisesRegex(ValueError, "</html>"):
            self.tool.validate(b"<html><body>truncated page</body>")

    def test_rejects_empty_input(self):
        with self.assertRaises(ValueError):
            self.tool.validate(b"")


class ToolCliTest(unittest.TestCase):
    def run_case(self, in_bytes, expect_ok):
        """Write in_bytes to a temp file, run the tool on it, check the exit."""
        with tempfile.TemporaryDirectory() as tmp:
            src = os.path.join(tmp, "in.html")
            with open(src, "wb") as f:
                f.write(in_bytes)
            out = os.path.join(tmp, "page.h")
            proc = run_tool(src, out)
            if expect_ok:
                self.assertEqual(proc.returncode, 0, proc.stderr)
                with open(out) as f:
                    return f.read()
            self.assertNotEqual(proc.returncode, 0)
            self.assertFalse(os.path.exists(out),
                             "a failed run must not create the output file")
            return None

    def test_header_roundtrip_and_format(self):
        text = self.run_case(SAMPLE, expect_ok=True)
        blob = parse_header(text)
        self.assertEqual(zlib.decompress(blob), SAMPLE)  # exact round-trip
        self.assertEqual(header_len(text), len(blob))    # LEN matches the array
        self.assertIn("#pragma once", text)
        self.assertIn("namespace webui {", text)
        self.assertIn("static const uint8_t PAGE_DEFLATED[] = {", text)
        self.assertIn(f"static const size_t PAGE_DEFLATED_LEN = {len(blob)};", text)
        self.assertIn("}  // namespace webui", text)

    def test_missing_input_fails_without_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = os.path.join(tmp, "page.h")
            proc = run_tool(os.path.join(tmp, "nope.html"), out)
            self.assertNotEqual(proc.returncode, 0)
            self.assertFalse(os.path.exists(out))
            self.assertIn("nope.html", proc.stderr)

    def test_no_closing_tag_fails_without_output(self):
        self.run_case(b"<html><body>hello, truncated</body>", expect_ok=False)

    def test_empty_input_fails_without_output(self):
        self.run_case(b"", expect_ok=False)

    def test_oversize_fails_without_output(self):
        # 200 KB of random data cannot compress below the 110 KB guard.
        payload = os.urandom(200 * 1024) + b"</html>"
        self.run_case(payload, expect_ok=False)

    def test_failed_run_leaves_existing_output_untouched(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = os.path.join(tmp, "in.html")
            with open(src, "wb") as f:
                f.write(b"<html>truncated, no closing tag")
            out = os.path.join(tmp, "page.h")
            with open(out, "w") as f:
                f.write("SENTINEL\n")
            proc = run_tool(src, out)
            self.assertNotEqual(proc.returncode, 0)
            with open(out) as f:
                self.assertEqual(f.read(), "SENTINEL\n")

    def test_bad_arg_count_exits_2(self):
        proc = subprocess.run([sys.executable, "-I", TOOL],
                              capture_output=True, text=True)
        self.assertEqual(proc.returncode, 2)


class MainInProcessTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tool = load_tool()

    def test_limit_constant_is_110k(self):
        self.assertEqual(self.tool.MAX_COMPRESSED, 110 * 1024)

    def test_monkeypatched_limit_rejects(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = os.path.join(tmp, "in.html")
            with open(src, "wb") as f:
                f.write(SAMPLE)
            out = os.path.join(tmp, "page.h")
            saved = self.tool.MAX_COMPRESSED
            self.tool.MAX_COMPRESSED = 10
            try:
                rc = self.tool.main(["gen_web_page.py", src, out])
            finally:
                self.tool.MAX_COMPRESSED = saved
            self.assertEqual(rc, 1)
            self.assertFalse(os.path.exists(out))


class EmbeddedPageTest(unittest.TestCase):
    """The committed web/web_page.h is web/index.html regenerated, and the
    page's frame-rate control offers exactly the contract's fps values."""

    def read(self, rel, mode="r"):
        with open(os.path.join(ROOT, rel), mode) as f:
            return f.read()

    def fps_options_from_logic(self):
        m = re.search(r"kFpsOptions\[\]\s*=\s*\{([^}]*)\}", self.read("webui_logic.h"))
        self.assertIsNotNone(m, "kFpsOptions not found in webui_logic.h")
        return [int(v) for v in m.group(1).split(",")]

    def test_committed_header_matches_page(self):
        blob = parse_header(self.read("web/web_page.h"))
        self.assertEqual(zlib.decompress(blob), self.read("web/index.html", "rb"),
                         "web/web_page.h is stale: run tools/gen_web_page.py")

    def test_page_fps_options_match_contract(self):
        html = self.read("web/index.html")
        m = re.search(r'<select id="ap-fps"[^>]*>(.*?)</select>', html, re.S)
        self.assertIsNotNone(m, "#ap-fps select not found")
        opts = re.findall(r'<option value="(\d+)"( selected)?>(\d+) fps</option>', m.group(1))
        self.assertEqual([int(v) for v, _, _ in opts], self.fps_options_from_logic())
        self.assertEqual([int(v) for v, _, _ in opts], [1, 2, 3, 4, 8])
        self.assertTrue(all(v == label for v, _, label in opts))
        self.assertEqual([int(v) for v, sel, _ in opts if sel], [8])  # the default

    def test_yaml_select_matches_contract(self):
        yaml = self.read("sd-pro-clock.yaml")
        m = re.search(r"id: sel_fps\n(?:.*\n)*?\s+options: \[([^\]]*)\]\n\s+initial_option: (\d+) fps",
                      yaml)
        self.assertIsNotNone(m, "sel_fps options/initial_option not found")
        opts = [int(o.strip().split()[0]) for o in m.group(1).split(",")]
        self.assertEqual(opts, self.fps_options_from_logic())  # index order = kFpsOptions
        self.assertEqual(int(m.group(2)), 8)


@unittest.skipUnless(shutil.which("g++"), "g++ not available")
class HeaderCompilesTest(unittest.TestCase):
    def test_generated_header_is_valid_cxx17(self):
        tool = load_tool()
        blob = tool.compress(SAMPLE)
        with tempfile.TemporaryDirectory() as tmp:
            header = os.path.join(tmp, "web_page.h")
            with open(header, "w") as f:
                f.write(tool.render_header(blob))
            cpp = os.path.join(tmp, "check.cpp")
            with open(cpp, "w") as f:
                f.write(f'#include "{header}"\n'
                        "#include <stdio.h>\n"
                        "int main() {\n"
                        '  printf("%zu\\n", webui::PAGE_DEFLATED_LEN);\n'
                        "  return webui::PAGE_DEFLATED_LEN == sizeof(webui::PAGE_DEFLATED)\n"
                        "         && webui::PAGE_DEFLATED[0] == 0x78 ? 0 : 1;\n"
                        "}\n")
            exe = os.path.join(tmp, "check")
            proc = subprocess.run(["g++", "-std=c++17", cpp, "-o", exe],
                                  capture_output=True, text=True)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            run = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertEqual(int(run.stdout.strip()), len(blob))


if __name__ == "__main__":
    unittest.main()
