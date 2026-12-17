#!/usr/bin/env python3
"""Compress the settings web page into the C++ header the firmware embeds.

Usage: gen_web_page.py <in.html> <out.h>

Emits namespace webui { PAGE_DEFLATED / PAGE_DEFLATED_LEN / PAGE_ETAG }:
a zlib deflate stream (wbits=15 — the standard HTTP "deflate"
Content-Encoding) of the conservatively minified page (see minify()), and
its ETag, "\"<first 16 hex of sha256(deflated)>\"". Exits non-zero, writing
nothing, unless the input is readable, contains a </html> closing tag,
compresses to at most MAX_COMPRESSED bytes (budget guard), and yields
non-empty output.
"""
import hashlib
import re
import sys
import zlib

MAX_COMPRESSED = 110 * 1024  # budget guard (spec §10: page ~90 KB compressed)
CLOSE_TAG = re.compile(rb"</html\s*>", re.IGNORECASE)


def validate(html: bytes) -> None:
    """Raise ValueError unless the page is complete enough to embed."""
    if not html:
        raise ValueError("input is empty")
    if not CLOSE_TAG.search(html):
        raise ValueError("no </html> closing tag")


# ---------------------------------------------------------------------------
# Conservative minification. It only ever
#   - strips leading/trailing blanks of a line,
#   - drops blank lines and lines that hold nothing but a comment
#     (// or /* */ in scripts, /* */ in styles, <!-- --> in markup),
# and never joins lines (so JS automatic semicolon insertion is unaffected).
# <pre> and <textarea> content is copied verbatim. A small scanner tracks JS
# strings, template literals, regex literals and comments; whenever it is
# unsure (a string or template literal continued over a line break, a template
# literal or regex spanning lines, a / right after an if/while/for/with
# condition, an unterminated comment, unbalanced template braces) that script
# or style block is left exactly as written. Markup keeps the blanks just
# before an element on the same line (they may render) and conditional
# comments (<!--[if …]>).
# ---------------------------------------------------------------------------
class _Unsafe(ValueError):
    pass


_WS = " \t\r\n\f\v\u00a0\ufeff\u2028\u2029"
_LINE_END = re.compile("[\n\r\u2028\u2029]")   # JS line terminators (a // comment ends at any)
_KW_COND = {"if", "while", "for", "with"}   # `kw ( … ) /` : the / starts a statement (a regex)
_KW_BEFORE_REGEX = {"return", "typeof", "instanceof", "in", "of", "new", "delete", "void",
                    "throw", "case", "do", "else", "yield", "await"}


def _skip_string(s, i, q):
    """Index after the string literal opening at s[i] (quote q)."""
    i += 1
    while i < len(s):
        c = s[i]
        if c == "\\":
            if s[i + 1:i + 2] in ("\n", "\r"):
                raise _Unsafe("string continued over a line break")
            i += 2
            continue
        if c == q:
            return i + 1
        if c == "\n":
            raise _Unsafe("unterminated string")
        i += 1
    raise _Unsafe("unterminated string")


def _skip_regex(s, i):
    """Index after the regex literal opening at s[i] (flags included)."""
    i += 1
    in_class = False
    while i < len(s):
        c = s[i]
        if c == "\\":
            i += 2
            continue
        if c == "\n":
            raise _Unsafe("regex literal reaches a line break")
        if in_class:
            in_class = c != "]"
        elif c == "[":
            in_class = True
        elif c == "/":
            i += 1
            while i < len(s) and (s[i].isalnum() or s[i] in "_$"):
                i += 1
            return i
        i += 1
    raise _Unsafe("unterminated regex literal")


def _js_comments(s):
    """(start, end) spans of every comment in JS source s; raises _Unsafe."""
    spans = []
    i, n = 0, len(s)
    prev, word = "", ""   # last significant token: '' start, 'id', 'num', 'val', 'punct'
    braces = 0            # open { depth
    tmpl = []             # brace depth at each open template ${ … }
    parens = []           # per open (: was it an if/while/for/with condition?
    while i < n:
        c = s[i]
        if c in _WS:
            i += 1
        elif s.startswith("//", i):
            m = _LINE_END.search(s, i)
            j = n if m is None else m.start()
            spans.append((i, j))
            i = j
        elif s.startswith("/*", i):
            j = s.find("*/", i + 2)
            if j < 0:
                raise _Unsafe("unterminated comment")
            spans.append((i, j + 2))
            i = j + 2
        elif c in "'\"":
            i, prev = _skip_string(s, i, c), "val"
        elif c == "`" or (c == "}" and tmpl and tmpl[-1] == braces):
            if c == "}":          # end of a ${ … } substitution: back into the template text
                tmpl.pop()
            i += 1
            while True:           # template text up to ` or ${
                if i >= n:
                    raise _Unsafe("unterminated template literal")
                t = s[i]
                if t == "\\":
                    if s[i + 1:i + 2] in ("\n", "\r", "\u2028", "\u2029"):
                        raise _Unsafe("template literal continued over a line break")
                    i += 2
                elif t in "\n\r\u2028\u2029":
                    raise _Unsafe("template literal spans lines")
                elif t == "`":
                    i, prev = i + 1, "val"
                    break
                elif s.startswith("${", i):
                    tmpl.append(braces)
                    i, prev = i + 2, "punct"
                    break
                else:
                    i += 1
        elif c == "/":
            if prev == "cond)":
                raise _Unsafe("/ after an if/while/for/with condition (regex or division?)")
            if prev in ("", "punct") or (prev == "id" and word in _KW_BEFORE_REGEX):
                i, prev = _skip_regex(s, i), "val"
            else:
                i, prev = i + 1, "punct"   # division
        elif c.isalnum() or c in "_$" or ord(c) > 127:
            j = i
            while j < n and (s[j].isalnum() or s[j] in "_$" or ord(s[j]) > 127):
                j += 1
            if s[i:j] == "await" and prev == "id" and word == "for":
                raise _Unsafe("for await (…) loop: its ) would not be seen as a condition")
            word = s[i:j]
            prev = "num" if c.isdigit() else "id"
            i = j
        else:
            if c == "{":
                braces += 1
            elif c == "}":
                braces -= 1
            elif c == "(":
                parens.append(prev == "id" and word in _KW_COND)
            # ) ] end a value (a following / divides), except the ) closing an if/while/for/with
            # condition (refused above if a / follows); } usually ends a block (a / starts a regex)
            if c == ")":
                prev = "cond)" if parens and parens.pop() else "val"
            else:
                prev = "val" if c == "]" else "punct"
            i += 1
    if tmpl:
        raise _Unsafe("unbalanced template substitution")
    return spans


def _css_comments(s):
    """(start, end) spans of every comment in CSS source s; raises _Unsafe."""
    spans = []
    i, n = 0, len(s)
    while i < n:
        c = s[i]
        if s.startswith("/*", i):
            j = s.find("*/", i + 2)
            if j < 0:
                raise _Unsafe("unterminated comment")
            spans.append((i, j + 2))
            i = j + 2
        elif c in "'\"":
            i = _skip_string(s, i, c)
        else:
            i += 1
    return spans


def _squeeze(src, spans):
    """src with lines stripped, blank and comment-only lines dropped.
    spans: comment (start, end) spans. A line starting inside a comment is only
    stripped (comment text is inert); the scanners already refused sources where
    a line starts inside a string, template or regex literal."""
    starts = {a: b for a, b in spans}
    out, pos = [], 0
    lines = src.split("\n")
    k = 0
    while k < len(lines):
        line = lines[k]
        lead = len(line) - len(line.lstrip(" \t"))
        a = pos + lead
        if a in starts:   # the line starts with a comment: drop it if nothing follows the comment
            b = starts[a]
            nl = src.find("\n", b)
            nl = len(src) if nl < 0 else nl
            if src[b:nl].strip(" \t\r") == "":
                skipped = src.count("\n", pos, nl) + 1
                pos = nl + 1
                k += skipped
                continue
        stripped = line.strip(" \t\r")
        if stripped or k == 0 or k == len(lines) - 1:
            out.append(stripped)
        pos += len(line) + 1
        k += 1
    return "\n".join(out)


def _markup(text):
    """Markup between elements: strip lines, drop blank and one-line <!-- --> lines
    (conditional comments stay). Lines starting inside a tag's quoted attribute value
    or a comment are kept as they are, and so are the blanks at the end of the last
    piece, which runs into the next element on the same line."""
    out = []
    state, quote = "text", ""
    pieces = text.split("\n")
    for k, piece in enumerate(pieces):
        start_state = state
        i = 0
        while i < len(piece):   # advance the tag/attribute state over this line
            c = piece[i]
            if state == "text":
                if piece.startswith("<!--", i):
                    j = piece.find("-->", i + 4)
                    if j < 0:
                        state = "comment"
                        break
                    i = j + 3
                    continue
                if c == "<":
                    state = "tag"
            elif state == "tag":
                if c in "'\"":
                    state, quote = "quote", c
                elif c == ">":
                    state = "text"
            elif state == "quote":
                if c == quote:
                    state = "tag"
            elif state == "comment":
                j = piece.find("-->", i)
                if j < 0:
                    break
                state, i = "text", j + 3
                continue
            i += 1
        if start_state in ("quote", "comment"):
            out.append(piece)
            continue
        last = k == len(pieces) - 1
        s = piece.lstrip(" \t") if k > 0 else piece
        if not last and state != "quote":
            # blanks before a line break collapse with it; the last piece runs into the next
            # element on the same line (e.g. text before <textarea>), so its blanks stay
            s = s.rstrip(" \t\r")
        t = s.strip(" \t\r")
        if (re.fullmatch(r"<!--.*?-->", t, re.S) and "-->" not in t[4:-3]
                and "[if" not in t and "[endif]" not in t):   # conditional comments stay
            s = ""
        if s or k == 0 or last:
            out.append(s)
    return "\n".join(out)


_BLOCK = re.compile(r"(<(script|style|pre|textarea)\b[^>]*>)(.*?)(</\2\s*>)", re.I | re.S)


def minify(html: bytes, notes=None) -> bytes:
    """Conservatively minified html (see the comment above); notes collects
    the blocks left unminified. Input that is not UTF-8 is returned as is."""
    try:
        text = html.decode("utf-8")
    except UnicodeDecodeError:
        return html
    out, pos, n = [], 0, 0
    for m in _BLOCK.finditer(text):
        out.append(_markup(text[pos:m.start()]))
        kind, body = m.group(2).lower(), m.group(3)
        if kind in ("script", "style"):
            n += 1
            try:
                spans = _js_comments(body) if kind == "script" else _css_comments(body)
                body = _squeeze(body, spans)
            except _Unsafe as e:
                if notes is not None:
                    notes.append(f"{kind} block {n} left unminified: {e}")
        out.append(m.group(1) + body + m.group(4))
        pos = m.end()
    out.append(_markup(text[pos:]))
    return "".join(out).encode("utf-8")


def compress(data: bytes) -> bytes:
    """zlib deflate stream (wbits=15) of data, for Content-Encoding: deflate."""
    co = zlib.compressobj(9, zlib.DEFLATED, 15)
    out = co.compress(data) + co.flush()
    if not out:
        raise ValueError("compressed output is zero-length")
    return out


def etag(blob: bytes) -> str:
    """The page's strong ETag value (quotes included), from the deflated bytes."""
    return '"' + hashlib.sha256(blob).hexdigest()[:16] + '"'


def render_header(blob: bytes) -> str:
    lines = []
    for i in range(0, len(blob), 16):
        lines.append("    " + ", ".join(f"0x{b:02x}" for b in blob[i:i + 16]) + ",")
    tag = etag(blob).replace('"', '\\"')
    return (
        "// Generated by tools/gen_web_page.py from the settings page HTML. Do not edit.\n"
        "#pragma once\n"
        "#include <stddef.h>\n"
        "#include <stdint.h>\n"
        "\n"
        "namespace webui {\n"
        "\n"
        f"static const char PAGE_ETAG[] = \"{tag}\";\n"
        f"static const size_t PAGE_DEFLATED_LEN = {len(blob)};\n"
        f"static const uint8_t PAGE_DEFLATED[] = {{\n"
        + "\n".join(lines) + "\n"
        "};\n"
        "\n"
        "}  // namespace webui\n"
    )


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    src, dst = argv[1], argv[2]
    try:
        with open(src, "rb") as f:
            data = f.read()
    except OSError as e:
        print(f"gen_web_page: {src}: {e}", file=sys.stderr)
        return 1
    notes = []
    try:
        validate(data)
        page = minify(data, notes)
        validate(page)
        blob = compress(page)
    except ValueError as e:
        print(f"gen_web_page: {src}: {e}", file=sys.stderr)
        return 1
    for note in notes:
        print(f"gen_web_page: {src}: note: {note}", file=sys.stderr)
    if len(blob) > MAX_COMPRESSED:
        print(f"gen_web_page: {src}: compressed size {len(blob)} > {MAX_COMPRESSED}",
              file=sys.stderr)
        return 1
    # Every guard passed; only now touch the output file.
    with open(dst, "w") as f:
        f.write(render_header(blob))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
