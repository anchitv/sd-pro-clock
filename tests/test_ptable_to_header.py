"""Checks the partition table ESP-IDF generated for partitions.csv, and the
header tools/ptable_to_header.py makes from it.

Run from the project root after compiling sd-pro-clock.yaml:
    python3 -I tests/test_ptable_to_header.py -v
"""
import hashlib
import importlib.util
import os
import re
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOL = os.path.join(ROOT, "tools", "ptable_to_header.py")
BIN = os.path.join(ROOT, ".esphome", "build", "sd-pro-clock", "build",
                   "partition_table", "partition-table.bin")
HEADER = os.path.join(ROOT, "repartition", "new_ptable.h")


def load_tool():
    spec = importlib.util.spec_from_file_location("ptable_to_header", TOOL)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def parse_header(text):
    """The bytes of the NEW_PTABLE array in a generated header."""
    body = text[text.index("NEW_PTABLE[") :]
    body = body[body.index("{") : body.index("};")]
    return bytes(int(h, 16) for h in re.findall(r"0x([0-9a-f]{2})\b", body))


class PtableToHeaderTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tool = load_tool()
        with open(BIN, "rb") as f:
            cls.data = f.read()

    def test_length_is_0xC00(self):
        self.assertEqual(len(self.data), 0xC00)

    def test_header_entries_match_target(self):
        self.assertEqual(self.tool.parse_entries(self.data),
                         self.tool.TARGET_ENTRIES)

    def test_md5_entry_valid(self):
        end = 32 * len(self.tool.TARGET_ENTRIES)
        md5_entry = self.data[end:end + 32]
        self.assertEqual(md5_entry[:2], b"\xeb\xeb")
        self.assertEqual(md5_entry[-16:], hashlib.md5(self.data[:end]).digest())

    def test_validate_rejects_corruption(self):
        self.tool.validate(self.data)  # the real table is fine
        for i in range(64, 96):  # every byte of entry 2 (app0)
            with self.subTest(byte=i):
                bad = bytearray(self.data)
                bad[i] ^= 0x01
                with self.assertRaises(ValueError):
                    self.tool.validate(bytes(bad))

    def fix_md5(self, bad):
        """Make the MD5 record of a mutated table valid again."""
        end = 32 * len(self.tool.TARGET_ENTRIES)
        bad[end + 16:end + 32] = hashlib.md5(bytes(bad[:end])).digest()

    def test_validate_rejects_wrong_layout_with_valid_md5(self):
        bad = bytearray(self.data)
        struct.pack_into("<I", bad, 3 * 32 + 8, 0x130000)  # app1 size
        self.fix_md5(bad)
        self.assertNotEqual(bytes(bad), self.data)
        with self.assertRaisesRegex(ValueError, "layout"):
            self.tool.validate(bytes(bad))

    def test_validate_rejects_nonzero_flags(self):
        for i in range(2 * 32 + 28, 3 * 32):  # the 4 flag bytes of app0
            with self.subTest(byte=i):
                bad = bytearray(self.data)
                bad[i] = 0x01
                self.fix_md5(bad)
                with self.assertRaisesRegex(ValueError, "flags"):
                    self.tool.validate(bytes(bad))

    def test_validate_rejects_label_bytes_after_nul(self):
        # nvs label is at bytes 12-27 of entry 0, "nvs" then NUL padding.
        for i in (16, 27):  # first byte after the NUL, and the last label byte
            with self.subTest(byte=i):
                bad = bytearray(self.data)
                bad[i] = 0x41
                self.fix_md5(bad)
                with self.assertRaisesRegex(ValueError, "label"):
                    self.tool.validate(bytes(bad))

    def test_validate_rejects_md5_record_padding(self):
        end = 32 * len(self.tool.TARGET_ENTRIES)
        for i in range(end + 2, end + 16):  # bytes 2-15; the MD5 does not cover them
            with self.subTest(byte=i):
                bad = bytearray(self.data)
                bad[i] = 0x00
                with self.assertRaisesRegex(ValueError, "padding"):
                    self.tool.validate(bytes(bad))

    def test_validate_rejects_non_ff_after_md5_record(self):
        end = 32 * len(self.tool.TARGET_ENTRIES)
        for i in (end + 32, 0xC00 - 1):  # first and last byte after the record
            with self.subTest(byte=i):
                bad = bytearray(self.data)
                bad[i] = 0x00
                with self.assertRaisesRegex(ValueError, "after the MD5 record"):
                    self.tool.validate(bytes(bad))

    def test_header_roundtrip(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = os.path.join(tmp, "new_ptable.h")
            subprocess.run([sys.executable, "-I", TOOL, BIN, out], check=True)
            with open(out) as f:
                text = f.read()
        self.assertEqual(parse_header(text), self.data)
        self.assertIn("constexpr size_t NEW_PTABLE_LEN = 0xC00;", text)
        self.assertIn("static const uint8_t NEW_PTABLE[0xC00]", text)

    def test_committed_header_matches_bin(self):
        with open(HEADER) as f:
            self.assertEqual(parse_header(f.read()), self.data)


if __name__ == "__main__":
    unittest.main()
