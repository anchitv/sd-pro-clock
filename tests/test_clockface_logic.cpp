// tests/test_clockface_logic.cpp — host-side tests for the clock face helpers:
// clockui::parse_fc (forecast rows from ha/clock-forecast.yaml),
// clockui::text_in_strip (per-font extent cache), the icons.h coverage blend
// and the analog.h hand-list capacity.
//
// The headers include ESPHome's display/font headers; the bench's stand-ins in
// tools/bench/src/stub provide them (the few Font members the headers need at
// link time are stubbed below). Run it through the project's single test entry
// point, from the project root:
//   tools/run_tests.sh
// or build and run it directly (zig's bundled clang; `zig` is on PATH or under
// ~/.cache/uv/archive-v0/*/ziglang/). It must be a 32-bit build: analog.h's
// Key static_assert expects 4-byte pointers, as on the ESP32-C2:
//   zig c++ -target x86-linux-musl -static -std=gnu++20 -Wall -Wextra \
//       -fconstexpr-steps=100000000 -I. -Icomponents/sd_pro_clock -Itools/bench/src/stub \
//       tests/test_clockface_logic.cpp -o /tmp/tcl && /tmp/tcl
// (g++: -m32 instead of -target ...; clang also needs -fconstexpr-steps for
// the compile-time tables.)
//
// Prints "N checks passed" and returns 0 on success; prints each failed check
// and returns 1 otherwise.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "esphome/components/display/display.h"
#include "esphome/components/font/font.h"
#include "sky.h"
#include "icons.h"
#include "analog.h"
#include "clockface.h"

// ------------------------------------------------------------- font stubs
// (the bench defines these in esphome_copy.cpp; only the constructor matters
// here, the rest just has to link)
namespace esphome {
namespace font {
Font::Font(const Glyph *data, int data_nr, int baseline, int height, int descender, int xheight, int capheight,
           uint8_t bpp)
    : glyphs_(ConstVector<Glyph>(data, data_nr)),
      baseline_(baseline),
      height_(height),
      descender_(descender),
      linegap_(0),
      xheight_(xheight),
      capheight_(capheight),
      bpp_(bpp) {}
const Glyph *Font::find_glyph(uint32_t) const { return nullptr; }
void Font::print(int, int, display::Display *, Color, const char *, Color) {}
void Font::measure(const char *, int *, int *, int *, int *) {}
}  // namespace font
}  // namespace esphome

// ------------------------------------------------------------------ harness

static int g_checks = 0;
static int g_fail = 0;

#define CHECK(cond)                                                              \
  do {                                                                           \
    ++g_checks;                                                                  \
    if (!(cond)) {                                                               \
      ++g_fail;                                                                  \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                \
    }                                                                            \
  } while (0)

#define CHECK_EQ(a, b) CHECK((a) == (b))

using clockui::FcRow;
using clockui::parse_fc;

static void fill_garbage(FcRow *r, int n) { std::memset(r, 0x5A, sizeof(FcRow) * n); }

static bool row_empty(const FcRow &r) {
  for (int k = 0; k < 5; k++)
    if (r.v[k] != 0) return false;
  return r.has == 0 && r.cond == -1 && r.dt[0] == 0;
}

// ---------------------------------------------------------------- parse_fc

static void test_parse_degenerate() {
  FcRow r[4];
  fill_garbage(r, 4);
  CHECK_EQ(parse_fc(nullptr, r, 3, 7), 0);
  CHECK_EQ(parse_fc("", r, 3, 7), 0);
  // '|' alone: one empty row (the pages check valid_iso_date / has bits)
  CHECK_EQ(parse_fc("|", r, 3, 7), 1);
  CHECK(row_empty(r[0]));
  fill_garbage(r, 4);
  CHECK_EQ(parse_fc("||", r, 3, 7), 2);
  CHECK(row_empty(r[0]));
  CHECK(row_empty(r[1]));
}

static void test_parse_full_rows() {
  FcRow r[3];
  fill_garbage(r, 3);
  CHECK_EQ(parse_fc("2026-12-17 00:00:00;sunny;12;-3;5;40;2", r, 3, 7), 1);
  CHECK_EQ(r[0].cond, (int)sky::COND_SUNNY);
  CHECK_EQ(r[0].has, 0x1F);
  CHECK(r[0].v[0] == 12 && r[0].v[1] == -3 && r[0].v[2] == 5 && r[0].v[3] == 40 && r[0].v[4] == 2);
  CHECK(std::strcmp(r[0].dt, "2026-12-17 00:00:00") == 0);
  CHECK(clockui::valid_iso_date(r[0].dt));
  // the HA template's float form ("12.0"): accepted, truncated like strtol
  CHECK_EQ(parse_fc("2026-12-17 00:00:00;rainy;12.0;-3.0;5.0;40.0;2.0", r, 3, 7), 1);
  CHECK_EQ(r[0].has, 0x1F);
  CHECK(r[0].v[0] == 12 && r[0].v[1] == -3 && r[0].v[2] == 5 && r[0].v[3] == 40 && r[0].v[4] == 2);
  CHECK_EQ(parse_fc("x;;-2.7;1.;23.5", r, 3, 5), 1);
  CHECK_EQ(r[0].has, 0x07);
  CHECK(r[0].v[0] == -2 && r[0].v[1] == 1 && r[0].v[2] == 23);
  // windy-variant / exceptional mapping
  CHECK_EQ(parse_fc("a;windy-variant;1|b;exceptional;2", r, 3, 3), 2);
  CHECK_EQ(r[0].cond, (int)sky::COND_WINDY);
  CHECK_EQ(r[1].cond, (int)sky::COND_EXCEPTIONAL);
}

static void test_parse_no_stale_values() {
  FcRow r[3];
  CHECK_EQ(parse_fc("2026-12-17 00:00:00;sunny;12;-3;5;40;2", r, 3, 7), 1);
  // the same rows re-parsed with every number missing
  CHECK_EQ(parse_fc("2026-12-18 00:00:00;rainy;;;;;", r, 3, 7), 1);
  CHECK_EQ(r[0].has, 0);
  for (int k = 0; k < 5; k++) CHECK_EQ(r[0].v[k], 0);
  CHECK_EQ(r[0].cond, (int)sky::COND_RAINY);
  // a truncated row
  CHECK_EQ(parse_fc("2026-12-17 00:00:00;sunny;12;-3;5;40;2", r, 3, 7), 1);
  CHECK_EQ(parse_fc("2026-12-18 00:00:00;rainy", r, 3, 7), 1);
  CHECK_EQ(r[0].has, 0);
  for (int k = 0; k < 5; k++) CHECK_EQ(r[0].v[k], 0);
  // a daily parse, then an hourly (3-field) parse into the same rows
  CHECK_EQ(parse_fc("a;sunny;1;2;3;4;5", r, 3, 7), 1);
  CHECK_EQ(parse_fc("a;sunny;9", r, 3, 3), 1);
  CHECK(r[0].has == 0x01 && r[0].v[0] == 9 && r[0].v[1] == 0 && r[0].v[4] == 0);
  // empty datetime / condition fields
  CHECK_EQ(parse_fc("2026-12-17 00:00:00;sunny;1", r, 3, 3), 1);
  CHECK_EQ(parse_fc(";;", r, 3, 3), 1);
  CHECK(row_empty(r[0]));
}

static void test_parse_non_numeric() {
  FcRow r[2];
  CHECK_EQ(parse_fc("x;cloudy;nan;unknown;12abc;0x10; 7", r, 2, 7), 1);
  CHECK_EQ(r[0].cond, (int)sky::COND_CLOUDY);
  CHECK_EQ(r[0].has, 0x10);  // only " 7" (strtol skips leading blanks)
  CHECK_EQ(r[0].v[4], 7);
  for (int k = 0; k < 4; k++) CHECK_EQ(r[0].v[k], 0);
  CHECK_EQ(parse_fc("x;;-;+;.5;23.5x;5 ", r, 2, 7), 1);
  CHECK_EQ(r[0].has, 0);
  for (int k = 0; k < 5; k++) CHECK_EQ(r[0].v[k], 0);
  CHECK_EQ(parse_fc("x;bogus-condition;1", r, 2, 3), 1);
  CHECK_EQ(r[0].cond, -1);
  CHECK_EQ(r[0].has, 0x01);
}

static void test_parse_overlong() {
  FcRow r[2];
  const std::string s = std::string(100, '9') + ";" + std::string(60, 'z') +
                        ";99999999999;-99999999999;40000;-40000;32767";
  CHECK_EQ(parse_fc(s.c_str(), r, 2, 7), 1);
  CHECK_EQ(std::strlen(r[0].dt), sizeof(r[0].dt) - 1);
  CHECK_EQ(r[0].cond, -1);
  CHECK_EQ(r[0].has, 0x1F);
  CHECK(r[0].v[0] == 32767 && r[0].v[1] == -32768 && r[0].v[2] == 32767 && r[0].v[3] == -32768 &&
        r[0].v[4] == 32767);
  const std::string longnum = "d;sunny;" + std::string(300, '1') + ";5";
  CHECK_EQ(parse_fc(longnum.c_str(), r, 2, 4), 1);
  CHECK(r[0].has == 0x03 && r[0].v[0] == 32767 && r[0].v[1] == 5);
}

static void test_parse_limits() {
  FcRow r[4];
  fill_garbage(r, 4);
  CHECK_EQ(parse_fc("a;sunny;1|b;rainy;2|c;fog;3|d;hail;4", r, 3, 3), 3);
  CHECK(r[2].v[0] == 3 && r[2].cond == (int)sky::COND_FOG);
  CHECK_EQ(r[3].has, 0x5A);  // past max_rows: untouched
  CHECK_EQ(parse_fc("a;sunny;1;2;3;4;5;6;7", r, 3, 3), 1);
  CHECK(r[0].has == 0x01 && r[0].v[0] == 1 && r[0].v[1] == 0);
  CHECK_EQ(parse_fc("a;sunny;1||b;fog;2|", r, 3, 3), 3);
  CHECK(row_empty(r[1]));
  CHECK_EQ(r[2].v[0], 2);
}

// ---------------------------------------------------------- text_in_strip

static bool clockui_strip(esphome::font::Font *f, int y, int y0) { return clockui::text_in_strip(f, y, y0); }

static void test_text_in_strip_cases() {
  using esphome::font::Font;
  using esphome::font::Glyph;
  static const uint8_t px[1] = {0};
  static const Glyph ga[2] = {Glyph('A', px, 10, 0, -4, 8, 10), Glyph('g', px, 10, 0, 10, 8, 16)};
  static const Glyph gb[1] = {Glyph('b', px, 6, 0, 2, 5, 6)};
  static Font fa(ga, 2, 16, 20, 4, 10, 14, 4), fb(gb, 1, 8, 10, 2, 5, 7, 4);
  // A at y=100: ys = 90, rows [86, 116); B at y=100: ys = 95, rows [95, 105)
  for (int rep = 0; rep < 2; rep++) {  // the second pass reads the cache
    CHECK(clockui_strip(&fa, 100, 60));    // strip [60, 120)
    CHECK(clockui_strip(&fa, 100, 115));   // row 115 is the last ink row
    CHECK(!clockui_strip(&fa, 100, 116));
    CHECK(clockui_strip(&fa, 100, 27));    // strip [27, 87) holds row 86
    CHECK(!clockui_strip(&fa, 100, 26));
    CHECK(clockui_strip(&fb, 100, 45));    // strip [45, 105) holds row 95
    CHECK(!clockui_strip(&fb, 100, 35));   // [35, 95)
    CHECK(clockui_strip(&fb, 100, 104));
    CHECK(!clockui_strip(&fb, 100, 105));
  }
}

// ------------------------------------------------------------- icon blend

static void test_icon_blend() {
  // a = 15 gives exactly the tint; every result lies between background and tint
  bool in_range = true, exact = true;
  for (int c = 0; c < 64; c++)
    for (int t = 0; t < 64; t++)
      for (int a = 1; a < 16; a++) {
        const int a256 = (a * 273 + 8) >> 4;
        const int v = c + (((t - c) * a256 + 128) >> 8);
        if (!((c <= t) ? (v >= c && v <= t) : (v <= c && v >= t))) in_range = false;
        if (a == 15 && v != t) exact = false;
      }
  CHECK(in_range);
  CHECK(exact);
  // through blend_row: a solid icon pixel (nibble 15) is exactly the condition colour
  const icons::IconSlice &ic = icons::kIcon[0][0];
  int sx = -1, sy = -1;
  const int stride = (ic.size + 1) / 2;
  for (int y = 0; y < ic.size && sx < 0; y++)
    for (int x = 0; x < ic.size; x++)
      if (((ic.data[y * stride + (x >> 1)] >> ((x & 1) ? 0 : 4)) & 15) == 15) {
        sx = x;
        sy = y;
        break;
      }
  CHECK(sx >= 0);
  if (sx >= 0) {
    uint16_t row[240];
    std::memset(row, 0, sizeof(row));  // black background
    icons::blend_row(row, 50 + sy, 10, 50, 0, 0, false);
    const uint16_t got = (uint16_t)((row[10 + sx] >> 8) | (row[10 + sx] << 8));
    CHECK_EQ(got, icons::kColor[0]);
    std::memset(row, 0, sizeof(row));
    icons::blend_row(row, 50 + sy, 10, 50, 0, 0, true);  // white mode
    CHECK_EQ(row[10 + sx], 0xFFFF);
  }
}

// ------------------------------------------------------- hand-list capacity

static void test_hand_capacity() {
  // HandList is PrimList<20, 48, 1>; worst case 18 primitives / 43 edges (3-6)
  int maxp = 0, maxe = 0;
  for (int d = 0; d < analog::DESIGN_COUNT; d++)
    for (int h = 0; h < 24; h++)
      for (int m = 0; m < 60; m++)
        for (int mon = 0; mon < (d == analog::D_CHRONO ? 12 : 1); mon++)
          for (int dow = 0; dow < (d == analog::D_CHRONO ? 7 : 1); dow++) {
            analog::Ctx c;
            c.hour = h;
            c.minute = m;
            c.mon = mon;
            c.dow = dow;
            analog::impl::HandList b;
            analog::impl::build_hands(b, d, c);
            if (b.np > maxp) maxp = b.np;
            if (b.ne > maxe) maxe = b.ne;
          }
  CHECK_EQ(maxp, 18);
  CHECK_EQ(maxe, 43);
}

int main() {
  test_parse_degenerate();
  test_parse_full_rows();
  test_parse_no_stale_values();
  test_parse_non_numeric();
  test_parse_overlong();
  test_parse_limits();
  test_text_in_strip_cases();
  test_icon_blend();
  test_hand_capacity();

  if (g_fail != 0) {
    std::printf("%d of %d checks FAILED\n", g_fail, g_checks);
    return 1;
  }
  std::printf("%d checks passed\n", g_checks);
  return 0;
}
