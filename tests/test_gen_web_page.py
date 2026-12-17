"""Checks tools/gen_web_page.py: the webui page header it emits (deflate
round-trip, PAGE_ETAG), the conservative minifier, and every refusal guard
(missing/unreadable input, no </html>, compressed size over the 110 KB
budget, zero-length output) — including that a failed run leaves no
(partial) output file behind. Also checks the embedded page itself: the
committed header is current, every inline script parses (node --check),
no external URLs, and the routes / JSON keys it uses exist in webui.h.

Run from the project root:
    python3 -I tests/test_gen_web_page.py -v
"""
import hashlib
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


def inline_scripts(html):
    return re.findall(r"<script>(.*?)</script>", html, re.S)


def node_check(test, source, label):
    """Fail test unless node --check accepts the JS source."""
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "s.js")
        with open(path, "w", encoding="utf-8") as f:
            f.write(source)
        proc = subprocess.run(["node", "--check", path], capture_output=True, text=True)
        test.assertEqual(proc.returncode, 0, f"{label}: {proc.stderr}")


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
        self.assertEqual(zlib.decompress(blob), load_tool().minify(SAMPLE))  # exact round-trip
        self.assertEqual(header_len(text), len(blob))    # LEN matches the array
        self.assertIn("#pragma once", text)
        self.assertIn("namespace webui {", text)
        self.assertIn("static const uint8_t PAGE_DEFLATED[] = {", text)
        self.assertIn(f"static const size_t PAGE_DEFLATED_LEN = {len(blob)};", text)
        self.assertIn("}  // namespace webui", text)

    def test_header_emits_page_etag(self):
        # C5: PAGE_ETAG = "\"<first 16 hex of sha256(deflated blob)>\"", inside namespace webui,
        # and the same input always gives the same header.
        text = self.run_case(SAMPLE, expect_ok=True)
        blob = parse_header(text)
        tag = hashlib.sha256(blob).hexdigest()[:16]
        line = f'static const char PAGE_ETAG[] = "\\"{tag}\\"";'
        self.assertIn(line, text)
        self.assertLess(text.index("namespace webui {"), text.index(line))
        self.assertLess(text.index(line), text.index("}  // namespace webui"))
        self.assertEqual(self.run_case(SAMPLE, expect_ok=True), text)  # deterministic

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

    def test_budget_is_110k(self):
        # The documented budget (spec §10: page ~90 KB compressed, 110 KB guard); a change is deliberate.
        self.assertEqual(self.tool.MAX_COMPRESSED, 110 * 1024)

    def test_refuses_page_over_the_real_limit(self):
        # Incompressible bytes just over MAX_COMPRESSED (the constant as shipped) must be refused.
        payload = os.urandom(self.tool.MAX_COMPRESSED + 1024) + b"</html>"
        self.assertGreater(len(self.tool.compress(payload)), self.tool.MAX_COMPRESSED)
        with tempfile.TemporaryDirectory() as tmp:
            src = os.path.join(tmp, "in.html")
            with open(src, "wb") as f:
                f.write(payload)
            out = os.path.join(tmp, "page.h")
            rc = self.tool.main(["gen_web_page.py", src, out])
            self.assertEqual(rc, 1)
            self.assertFalse(os.path.exists(out))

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


class MinifyTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tool = load_tool()

    def mini(self, html, notes=None):
        return self.tool.minify(html.encode("utf-8"), notes).decode("utf-8")

    def test_strips_indentation_and_comment_lines_only(self):
        src = ("<html>\n  <body>\n    <p>a</p>\n    <!-- note -->\n<script>\n  'use strict';\n"
               "  // a comment\n  /* block\n     comment */\n  let a = 1 /* kept */ + 2\n\n"
               "  let b = a   // trailing comments stay\n  /* c */ let d = 3;\n</script>\n"
               "<style>\n  /* css note */\n  p{color:red}\n</style></body></html>")
        out = self.mini(src)
        self.assertEqual(out, "<html>\n<body>\n<p>a</p>\n<script>\n'use strict';\n"
                              "let a = 1 /* kept */ + 2\nlet b = a   // trailing comments stay\n"
                              "/* c */ let d = 3;\n</script>\n<style>\np{color:red}\n</style></body></html>")

    def test_never_joins_script_lines(self):
        src = "<script>\nlet a = 1\n  // c\n\n  let b = a\n(b)\n</script></html>"
        self.assertEqual(self.mini(src), "<script>\nlet a = 1\nlet b = a\n(b)\n</script></html>")

    def test_comment_markers_inside_literals_are_not_comments(self):
        src = ("<script>\n  const re = /\\/\\/ '\"/g, s = '// no', t = `/* ${1} */`;\n"
               "  const u = \"/* no */\"; const v = a / b / c;\n  //x\n</script></html>")
        out = self.mini(src)
        self.assertIn("const re = /\\/\\/ '\"/g, s = '// no', t = `/* ${1} */`;\n", out)
        self.assertIn('const u = "/* no */"; const v = a / b / c;\n</script>', out)

    def test_unsafe_scripts_are_left_verbatim(self):
        for body in ("\n  const t = `line one\n    line two`;\n  // c\n",   # multi-line template
                     "\n  const s = 'one \\\n    two';\n  // c\n",          # string line continuation
                     "\n  const t = `a\\\n    b`;\n  // c\n",                 # template line continuation
                     "\n  if (p) /^\\/*$/.test(s)\n  // c */\n  x();\n",      # / after an if condition
                     "\n  for await (const x of y) /a/.test(x);\n  // c\n",     # for await (…)
                     "\n  const r = /unterminated\n  // c\n",                  # broken regex
                     "\n  /* never closed\n  x();\n"):                        # unterminated comment
            notes = []
            src = "<script>" + body + "</script></html>"
            self.assertEqual(self.mini(src, notes), src)
            self.assertEqual(len(notes), 1, notes)

    def test_line_comment_ends_at_every_js_line_terminator(self):
        for sep in ("\u2028", "\u2029", "\r"):
            src = "<script>\n  // note" + sep + "doWork()\n  x()\n</script></html>"
            self.assertIn("doWork()", self.mini(src), repr(sep))

    def test_division_after_plain_parens_still_minifies(self):
        src = "<script>\n  const v = (a + b) / (c) / 2;\n  // c\n</script></html>"
        self.assertEqual(self.mini(src), "<script>\nconst v = (a + b) / (c) / 2;\n</script></html>")

    def test_blanks_before_an_element_and_conditional_comments_stay(self):
        src = "<p>\n  text <textarea>x</textarea>\n  <!--[if IE]><p>a</p><![endif]-->\n  <!-- gone -->\n</p></html>"
        self.assertEqual(self.mini(src), "<p>\ntext <textarea>x</textarea>\n<!--[if IE]><p>a</p><![endif]-->\n</p></html>")

    def test_pre_textarea_and_attribute_values_verbatim(self):
        src = ('<pre>\n   keep   \n\n  this\n</pre>\n<textarea>\n  x\n</textarea>\n'
               '<p title="multi\n   line">\n   y</p></html>')
        self.assertEqual(self.mini(src), '<pre>\n   keep   \n\n  this\n</pre>\n<textarea>\n  x\n</textarea>\n'
                                         '<p title="multi\n   line">\ny</p></html>')

    def test_non_utf8_input_is_unchanged(self):
        data = bytes(range(256)) + b"</html>"
        self.assertEqual(self.tool.minify(data), data)


class EmbeddedPageTest(unittest.TestCase):
    """The committed components/sd_pro_clock/web_page.h is web/index.html
    regenerated (minified), the page's scripts parse, it is self-contained,
    the routes and JSON keys it uses exist in the backend, and its frame-rate
    control offers exactly the contract's fps values."""

    def read(self, rel, mode="r"):
        with open(os.path.join(ROOT, rel), mode) as f:
            return f.read()

    def fps_options_from_logic(self):
        m = re.search(r"kFpsOptions\[\]\s*=\s*\{([^}]*)\}",
                      self.read("components/sd_pro_clock/webui_logic.h"))
        self.assertIsNotNone(m, "kFpsOptions not found in webui_logic.h")
        return [int(v) for v in m.group(1).split(",")]

    def test_committed_header_matches_page(self):
        header = self.read("components/sd_pro_clock/web_page.h")
        blob = parse_header(header)
        self.assertEqual(zlib.decompress(blob), load_tool().minify(self.read("web/index.html", "rb")),
                         "components/sd_pro_clock/web_page.h is stale: run tools/gen_web_page.py")
        self.assertIn(f'PAGE_ETAG[] = "\\"{hashlib.sha256(blob).hexdigest()[:16]}\\""', header)

    @unittest.skipUnless(shutil.which("node"), "node not available")
    def test_inline_scripts_parse(self):
        html = self.read("web/index.html")
        shipped = load_tool().minify(html.encode("utf-8")).decode("utf-8")
        for label, page in (("source", html), ("minified", shipped)):
            scripts = inline_scripts(page)
            self.assertEqual(len(scripts), 4, label)
            for i, src in enumerate(scripts):
                node_check(self, src, f"{label} script {i}")

    def test_no_external_urls(self):
        # The clock may be offline: the page loads nothing from elsewhere. Only the SVG
        # namespace URI (an identifier, never fetched) may appear.
        allowed = {"http://www.w3.org/2000/svg"}
        urls = set(re.findall(r"https?://[^\s\"'<>)]+", self.read("web/index.html")))
        self.assertEqual(urls - allowed, set())

    @unittest.skipUnless(os.path.exists(os.path.join(ROOT, "components", "sd_pro_clock", "webui.h")),
                         "webui.h not present")
    def test_page_routes_and_keys_exist_in_backend(self):
        html = self.read("web/index.html")
        backend = self.read("components/sd_pro_clock/webui.h")
        if os.path.exists(os.path.join(ROOT, "components", "sd_pro_clock", "webui_logic.h")):
            backend += self.read("components/sd_pro_clock/webui_logic.h")
        routes = set(re.findall(r"'(/api/[a-z_/]+)'", html))
        self.assertGreaterEqual(len(routes), 15, routes)
        for route in sorted(routes):
            self.assertIn(f'"{route}"', backend, f"route {route} not served by webui.h")
        # JSON keys and error slugs the page reads or sends (each must also appear in the page).
        keys = """ok error field tries_left retry_after_s name ip firmware wifi ssid signal connected
            uptime_s free_heap chip_temp_c ha_connected face render_as entity has_data updated_ago_s
            cond temp humidity wind wind_unit el current_ssid ap_ssid ap_password networks rssi secure
            host brightness night on from_min to_min cycle interval_s faces show_for hour12 fahrenheit
            bg no_data_fun icon_white wlayout design around fps night_rate pause_dim username password
            current new confirm version settings bad_current bad_password confirm_mismatch
            bad_credentials locked bad_value bad_backup bad_ssid""".split()
        for key in keys:
            self.assertRegex(html, r"\b" + key + r"\b", f"{key} no longer used by the page: update the list")
            self.assertRegex(backend, r'(\\"|")' + key + r'(\\"|")', f"JSON key/slug {key} not in the backend")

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
                        "         && webui::PAGE_DEFLATED[0] == 0x78\n"
                        "         && sizeof(webui::PAGE_ETAG) == 19 && webui::PAGE_ETAG[0] == '\"' ? 0 : 1;\n"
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
