// Analog face renderer for the SD Pro clock — the six approved designs from
// previews/analog.html (port of previews/src/analog/faces.js).
//
// Integer pipeline for the ESP32-C2 (RV32IMC, no FPU): no float per pixel or
// per row. Everything that only depends on the design is built at compile time
// (constexpr, flash), everything that depends on the minute / date / settings
// is built once by prepare(), and render_rows() composites rows with integer
// arithmetic only:
//  - backgrounds: per-pixel colour from the distance to the dial centre (one
//    flash table, DIST) in fixed point, Bayer 4x4 ordered dither into RGB565
//    (colours are kept in RGB565 level units x256, so the dither is add+shift);
//  - polygons: per-row coverage from edge lists (x crossing at the row centre,
//    exact horizontal span overlap, as before), edges precomputed in Q16;
//  - discs: coverage from DIST;
//  - hairlines: Xiaolin Wu, plotted pixels precomputed at compile time;
//  - text: ESPHome 4 bpp glyph bitmaps, rasterised once by prepare() into
//    cached 4 bpp ink boxes and blitted against ONE fixed background colour
//    (a 16-entry palette), exactly like ESPHome's font print — positioned by
//    the ink box, so text sits under the hands like the preview. On the 3-5
//    sky dial (animated sky under the text) the glyph alpha is blended over
//    the actual pixel instead.
//
// API:
//   bool prepare(design, ctx, fonts)   per minute / date / settings change;
//                                      cheap no-op (returns false) when nothing
//                                      changed, true when the face changed.
//   void render_rows(out, y_begin, y_end, sky_row)
//                                      renders rows [y_begin, y_end) of the
//                                      prepared face into out (240 px per row,
//                                      display byte order), any row range,
//                                      independently. sky_row(buf, y, x0, x1) is called
//                                      once per row, in order, when the design
//                                      shows the weather sky (uses_sky()), and
//                                      may skip the columns the face covers.
//   void render(it, y0, design, ctx, fonts)
//                                      the page lambda's entry: prepare() +
//                                      render_rows() for one 60-row strip,
//                                      pushed with draw_pixels_at.
//
// Memory: RAM (.bss) = impl::g_st 3,344 B (hand primitives + edges 908,
// 40 text boxes 400, 6 palettes 216, ink pool 1,792, flags) + render()'s row
// buffer 480 + the 3-3 noise table 720. Flash: DIST 28,800 B + the 3-6
// sunray table SUNF 20,808 B + per-design marks tables 26.7 KB (MARKS<0..5>).
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "esphome/components/display/display.h"
#include "esphome/components/font/font.h"
#include "icons.h"
#include "sky.h"

namespace analog {

enum Design {
  D_BAUHAUS = 0,  // 3-1 Bauhaus minimal
  D_STATION,      // 3-2 Station
  D_DRESS,        // 3-3 Dress
  D_FIELD,        // 3-4 Field
  D_SKYDIAL,      // 3-5 Sky dial
  D_CHRONO,       // 3-6 Chronograph-inspired
  DESIGN_COUNT
};

struct Ctx {
  int hour{0}, minute{0};
  int dow{0};   // 0 = Sunday
  int date{1};  // 1..31
  int mon{0};   // 0..11
  bool has_weather{false};
  float temp{0};          // temperature in the display unit
  int cond{sky::COND_SUNNY};
  int around{0};          // round dials: 0 = weather sky, 1 = black
  bool icon_white{false}; // icon colour setting
};

// True when the design shows the weather sky: always on 3-5 (a static night
// sky without weather data), on the round dials (3-2, 3-6) with "Weather sky"
// around the dial and weather data.
inline bool design_uses_sky(int design, int around, bool has_weather) {
  return design == D_SKYDIAL || ((design == D_STATION || design == D_CHRONO) && around == 0 && has_weather);
}

// Font instances used by the faces (ids match the YAML; 4 bpp).
struct Fonts {
  esphome::font::Font *f7_600;   // 3-6 24-hour numerals
  esphome::font::Font *f7_700;   // 3-6 month initials
  esphome::font::Font *f8_500;   // 3-6 AUTOMATIC
  esphome::font::Font *f8_600;   // 3-6 tachymeter numerals
  esphome::font::Font *f8_700;   // 3-6 weekday initials
  esphome::font::Font *f11_500;  // 3-1 date
  esphome::font::Font *f13_500;  // 3-3 date window
  esphome::font::Font *f18_500;  // 3-5 temperature + date
  esphome::font::Font *f18_700;  // 3-6 "12"
  esphome::font::Font *f23_600;  // 3-4 numerals
};

// Fills buf (240 px, display byte order) with sky row y; columns [skip0, skip1)
// may be left unrendered — the face covers them (sky::render_row_except).
using SkyRowFn = void (*)(uint16_t *buf, int y, int skip0, int skip1);

namespace impl {

constexpr int W = 240, H = 240;
// Per-pixel helpers must inline: at -Os GCC otherwise calls them and copies
// the returned colour structs with memcpy.
#define ANALOG_HOT inline __attribute__((always_inline))
constexpr double PI_D = 3.14159265358979323846;
constexpr double TAU_D = 2 * PI_D;

/* ---------- constexpr math (compile-time tables; also used by prepare) ---------- */

constexpr double floor_d(double v) {
  const double i = (double)(long long)v;
  return i > v ? i - 1 : i;
}
constexpr double ceil_d(double v) {
  const double i = (double)(long long)v;
  return i < v ? i + 1 : i;
}
constexpr double round_d(double v) { return v >= 0 ? floor_d(v + 0.5) : -floor_d(-v + 0.5); }  // roundf()
constexpr double fabs_d(double v) { return v < 0 ? -v : v; }
constexpr double fpart_d(double v) { return v - floor_d(v); }
// sin/cos by quadrant + Taylor on [-pi/4, pi/4]: exact at multiples of pi/2
// (cos(pi) = -1), like sinf/cosf at the float renderer's angles.
constexpr double sincos_d(double x, bool want_cos) {
  const double q = round_d(x / (PI_D / 2));
  const double r = x - q * (PI_D / 2);
  long long qi = (long long)q % 4;
  if (qi < 0) qi += 4;
  if (want_cos) qi = (qi + 1) % 4;  // cos(x) = sin(x + pi/2)
  const double r2 = r * r;
  double s = r, ts = r, c = 1, tc = 1;
  for (int n = 1; n < 12; n++) {
    ts *= -r2 / ((2 * n) * (2 * n + 1));
    s += ts;
    tc *= -r2 / ((2 * n - 1) * (2 * n));
    c += tc;
  }
  return qi == 0 ? s : qi == 1 ? c : qi == 2 ? -s : -c;
}
constexpr double sin_d(double x) { return sincos_d(x, false); }
constexpr double cos_d(double x) { return sincos_d(x, true); }
constexpr int imin(int a, int b) { return a < b ? a : b; }
constexpr int imax(int a, int b) { return a > b ? a : b; }
ANALOG_HOT int clampi(int v, int a, int b) { return v < a ? a : v > b ? b : v; }

/* ---------- distance table (flash) ---------- */

// DIST[j * 120 + i] = distance from a pixel centre to an integer dial centre
// (all dial and sub-dial centres are integers) for |dx| = i + 0.5,
// |dy| = j + 0.5, in Q6 (1/64 px). 28.8 KB flash.
constexpr int DQ = 64;  // Q6
struct DistTab {
  uint16_t v[120 * 120];
};
constexpr uint32_t isqrt_round(uint32_t n) {
  uint32_t res = 0, bit = 1u << 30, m = n;
  while (bit > m) bit >>= 2;
  while (bit) {
    if (m >= res + bit) {
      m -= res + bit;
      res = (res >> 1) + bit;
    } else {
      res >>= 1;
    }
    bit >>= 2;
  }
  return n - res * res > res ? res + 1 : res;
}
constexpr DistTab make_dist() {
  DistTab t{};
  for (int j = 0; j < 120; j++)
    for (int i = 0; i < 120; i++) {
      const uint32_t a = (uint32_t)((2 * i + 1) * (2 * i + 1) + (2 * j + 1) * (2 * j + 1));
      t.v[j * 120 + i] = (uint16_t)isqrt_round(a * 1024u);  // 64 * sqrt(a) / 2
    }
  return t;
}
inline constexpr DistTab DIST = make_dist();
// Table index of a pixel offset v = x - cx (integer centre): |v + 0.5| - 0.5.
ANALOG_HOT int didx(int v) { return v ^ (v >> 31); }
// Number of leading entries of a DIST row below t: DIST rows are non-decreasing
// in |dx|, so the pixels with d < t around an integer centre cx are exactly
// x in [cx - n, cx + n - 1].
inline int dist_count(const uint16_t *drow, int t) {
  int lo = 0, hi = 120;
  while (lo < hi) {
    const int m = (lo + hi) >> 1;
    if (drow[m] < t)
      lo = m + 1;
    else
      hi = m;
  }
  return lo;
}
constexpr int Q6(double r) { return (int)(r * DQ + (r >= 0 ? 0.5 : -0.5)); }

/* ---------- colours ---------- */

ANALOG_HOT uint16_t swap565(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }

// Colour in RGB565 level units x256 (r, b: 0..31*256, g: 0..63*256): the
// dither is then floor(level + bayer) = (L + bias) >> 8.
struct LC {
  int32_t r, g, b;
};
constexpr LC lc(double r, double g, double b) {
  return {(int32_t)round_d(r * (31.0 * 256 / 255)), (int32_t)round_d(g * (63.0 * 256 / 255)),
          (int32_t)round_d(b * (31.0 * 256 / 255))};
}
// a + (b - a) * t / 2^sh
ANALOG_HOT LC mixt(const LC &a, const LC &b, int32_t t, int sh) {
  return {a.r + (((b.r - a.r) * t) >> sh), a.g + (((b.g - a.g) * t) >> sh), a.b + (((b.b - a.b) * t) >> sh)};
}
ANALOG_HOT uint16_t dith(const LC &c, int bias) {
  const uint32_t r5 = (uint32_t)(c.r + bias) >> 8, g6 = (uint32_t)(c.g + bias) >> 8, b5 = (uint32_t)(c.b + bias) >> 8;
  return swap565((uint16_t)((r5 << 11) | (g6 << 5) | b5));
}
ANALOG_HOT LC dec_lc(uint16_t stored) {
  const uint16_t v = swap565(stored);
  return {(int32_t)(v >> 11) << 8, (int32_t)((v >> 5) & 63) << 8, (int32_t)(v & 31) << 8};
}
inline constexpr uint8_t BAYER[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};

// Target colour of an anti-aliased primitive: RGB565 levels truncated like the
// float renderer did ((int)(c * (31.0f / 255.0f))), packed (not byte-swapped).
constexpr uint16_t tcol(double r, double g, double b) {
  const int tr = (int)((float)r * (31.0f / 255.0f)), tg = (int)((float)g * (63.0f / 255.0f)),
            tb = (int)((float)b * (31.0f / 255.0f));
  return (uint16_t)((tr << 11) | (tg << 5) | tb);
}

// Float colour, only for prepare-time maths (text palettes, lit facets).
struct Col {
  double r, g, b;
};
constexpr Col C8(double r, double g, double b) { return {r, g, b}; }
constexpr Col mixc(Col a, Col b, double t) { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t}; }
constexpr double clamp01d(double v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
constexpr uint16_t tcol(Col c) { return tcol(c.r, c.g, c.b); }

/* ---------- primitives ---------- */

enum : uint8_t { K_POLY = 0, K_PIX, K_DISC };

struct Prim {
  int16_t ymin, ymax;  // rows touched (clipped to the screen)
  uint8_t kind, pad;
  uint16_t col;    // tcol()
  uint16_t alpha;  // 0..256
  uint16_t a0, a1, a2;  // POLY: first edge, edge count; PIX: first pixel, count; DISC: cx, cy, r (Q6)
};
// Polygon edge, prepared for row scanning: active on rows y0..y1 (crossing at
// the row centre y + 0.5), x crossing = x + (y - y0) * dx (Q16).
struct Edge {
  int32_t x, dx;
  int16_t y0;
  int16_t y1d;  // y1 * 2 + (direction > 0)
};
// Precomputed hairline pixel (coverage * alpha, 0..255; 255 blends like 256).
struct Pix {
  uint8_t x, y, a;
};

// Not constexpr: reaching it while building a table at compile time is a
// compile error; at run time (prepare) the primitive is dropped.
inline void prim_list_overflow() {}

template<int NP, int NE, int NX> struct PrimList {
  Prim p[NP]{};
  Edge e[NE]{};
  Pix x[NX]{};
  uint16_t np{0}, ne{0}, nx{0};

  constexpr void clear() { np = ne = nx = 0; }

  // Polygon (screen coordinates, n <= 12 vertices), coverage as the float
  // poly_row: crossings at row centres, winding rule, span overlap per pixel.
  constexpr void poly(const double *pts, int n, uint16_t col, int alpha) {
    if (np >= NP) {
      prim_list_overflow();
      return;
    }
    const int first = ne;
    int ymin = 1 << 14, ymax = -(1 << 14);
    for (int i = 0; i < n; i++) {
      const int j = (i + 1) % n;
      const double x0 = pts[2 * i], y0 = pts[2 * i + 1], x1 = pts[2 * j], y1 = pts[2 * j + 1];
      if (y0 == y1) continue;
      const bool up = y0 < y1;
      const double ya = up ? y0 : y1, yb = up ? y1 : y0, xa = up ? x0 : x1, xb = up ? x1 : x0;
      int yf = (int)ceil_d(ya - 0.5), yl = (int)ceil_d(yb - 0.5) - 1;
      if (yf < 0) yf = 0;
      if (yl > H - 1) yl = H - 1;
      if (yl < yf) continue;
      const double slope = (xb - xa) / (yb - ya);
      const double xs = xa + (yf + 0.5 - ya) * slope;
      if (ne >= NE) {
        prim_list_overflow();
        return;
      }
      Edge &E = e[ne++];
      E.x = (int32_t)round_d(xs * 65536);
      E.dx = yf == yl ? 0 : (int32_t)round_d(slope * 65536);
      E.y0 = (int16_t)yf;
      E.y1d = (int16_t)(yl * 2 + (up ? 1 : 0));
      ymin = imin(ymin, yf);
      ymax = imax(ymax, yl);
    }
    if (ne - first < 2) {
      ne = (uint16_t)first;
      return;
    }
    Prim &q = p[np++];
    q.ymin = (int16_t)ymin;
    q.ymax = (int16_t)ymax;
    q.kind = K_POLY;
    q.col = col;
    q.alpha = (uint16_t)alpha;
    q.a0 = (uint16_t)first;
    q.a1 = (uint16_t)(ne - first);
  }

  // Xiaolin Wu hairline (the float wu_row), plotted pixels precomputed.
  constexpr void wu(double fx0, double fy0, double fx1, double fy1, uint16_t col, int alpha) {
    if (np >= NP) {
      prim_list_overflow();
      return;
    }
    const int first = nx;
    int ymin = 1 << 14, ymax = -(1 << 14);
    double x0 = fx0 - 0.5, y0 = fy0 - 0.5, x1 = fx1 - 0.5, y1 = fy1 - 0.5;
    const bool steep = fabs_d(y1 - y0) > fabs_d(x1 - x0);
    if (steep) {
      double t = x0; x0 = y0; y0 = t;
      t = x1; x1 = y1; y1 = t;
    }
    if (x0 > x1) {
      double t = x0; x0 = x1; x1 = t;
      t = y0; y0 = y1; y1 = t;
    }
    const double dx = x1 - x0, dy = y1 - y0;
    const double g = dx == 0 ? 1 : dy / dx;
    const double af = alpha / 256.0;
    auto plot = [&](int xx, int yy, double c) {
      const int px = steep ? yy : xx, py = steep ? xx : yy;
      if (px < 0 || px >= W || py < 0 || py >= H || c <= 0.002) return;
      double cov = c * af;
      if (cov <= 0.002) return;
      if (cov > 1) cov = 1;
      int a = (int)(cov * 256);
      if (a > 255) a = 255;
      if (a <= 0) return;
      if (nx >= NX) {
        prim_list_overflow();
        return;
      }
      x[nx++] = Pix{(uint8_t)px, (uint8_t)py, (uint8_t)a};
      ymin = imin(ymin, py);
      ymax = imax(ymax, py);
    };
    double xend = round_d(x0);
    double yend = y0 + g * (xend - x0);
    const double xgap = 1 - fpart_d(x0 + 0.5);
    const int xp1 = (int)xend, yp1 = (int)floor_d(yend);
    plot(xp1, yp1, (1 - fpart_d(yend)) * xgap);
    plot(xp1, yp1 + 1, fpart_d(yend) * xgap);
    double inter = yend + g;
    xend = round_d(x1);
    yend = y1 + g * (xend - x1);
    const double xgap2 = fpart_d(x1 + 0.5);
    const int xp2 = (int)xend;
    plot(xp2, (int)floor_d(yend), (1 - fpart_d(yend)) * xgap2);
    plot(xp2, (int)floor_d(yend) + 1, fpart_d(yend) * xgap2);
    for (int xx = xp1 + 1; xx < xp2; xx++) {
      const int iy = (int)floor_d(inter);
      plot(xx, iy, 1 - fpart_d(inter));
      plot(xx, iy + 1, fpart_d(inter));
      inter += g;
    }
    if (nx == first) return;
    Prim &q = p[np++];
    q.ymin = (int16_t)ymin;
    q.ymax = (int16_t)ymax;
    q.kind = K_PIX;
    q.col = col;
    q.alpha = (uint16_t)alpha;
    q.a0 = (uint16_t)first;
    q.a1 = (uint16_t)(nx - first);
  }

  // Disc of radius r around an integer centre (the float ring_row, r0 = 0).
  constexpr void disc(int cx, int cy, double r, uint16_t col, int alpha) {
    if (np >= NP) {
      prim_list_overflow();
      return;
    }
    const int R = (int)ceil_d(r + 1);
    const int y0 = imax(0, cy - R), y1 = imin(H - 1, cy + R);
    if (y1 < y0) return;
    Prim &q = p[np++];
    q.ymin = (int16_t)y0;
    q.ymax = (int16_t)y1;
    q.kind = K_DISC;
    q.col = col;
    q.alpha = (uint16_t)alpha;
    q.a0 = (uint16_t)cx;
    q.a1 = (uint16_t)cy;
    q.a2 = (uint16_t)Q6(r);
  }
};

/* ---------- geometry helpers (angle: radians clockwise from 12) ---------- */

// hand()/shape() from the reference: pts are (along, across) px around a
// centre, rotated by ang.
template<class L>
constexpr void hand(L &b, double ang, const double *pts, int n, uint16_t col, int alpha, double cx = 120,
                    double cy = 120, double dx = 0, double dy = 0) {
  const double s = sin_d(ang), c = cos_d(ang);
  double out[24]{};
  const double ccx = cx + dx, ccy = cy + dy;
  for (int k = 0; k < n; k++) {
    const double l = pts[2 * k], w = pts[2 * k + 1];
    out[2 * k] = ccx + l * s + w * c;
    out[2 * k + 1] = ccy - l * c + w * s;
  }
  b.poly(out, n, col, alpha);
}
constexpr void bar(double r0, double r1, double w0, double w1, double *out) {
  out[0] = r0; out[1] = -w0 / 2; out[2] = r1; out[3] = -w1 / 2;
  out[4] = r1; out[5] = w1 / 2; out[6] = r0; out[7] = w0 / 2;
}
template<class L>
constexpr void radial(L &b, double ang, double r0, double r1, double w, uint16_t col, int alpha, double cx = 120,
                      double cy = 120) {
  double pts[8]{};
  bar(r0, r1, w, w, pts);
  hand(b, ang, pts, 4, col, alpha, cx, cy);
}
template<class L>
constexpr void onePx(L &b, double ang, double r0, double r1, uint16_t col, int alpha, double cx = 120,
                     double cy = 120) {
  const double s = sin_d(ang), c = cos_d(ang);
  b.wu(cx + r0 * s, cy - r0 * c, cx + r1 * s, cy - r1 * c, col, alpha);
}
// grow() from the reference (halo outlines).
constexpr void grow(const double *pts, int n, double e, double *out) {
  for (int k = 0; k < n; k++) {
    const double l = pts[2 * k], w = pts[2 * k + 1];
    out[2 * k] = l + (l >= 0 ? e : -e) * (fabs_d(w) < 0.01 ? 1.2 : 0.7);
    out[2 * k + 1] = w == 0 ? 0 : w + (w > 0 ? e : -e);
  }
}

// 3-3 / 3-6 light direction (upper left).
constexpr double LX = -0.5, LY = -0.866;
constexpr double litMix(double nx, double ny, double bias) { return clamp01d(0.5 + 0.5 * (nx * LX + ny * LY) + bias); }
constexpr Col litGold(double nx, double ny, double bias) {
  return mixc(C8(118, 86, 34), C8(250, 226, 158), litMix(nx, ny, bias));
}
constexpr Col litSteel(double nx, double ny, double bias) {
  return mixc(C8(96, 100, 108), C8(250, 251, 253), litMix(nx, ny, bias));
}

inline constexpr const char *DAYS[7] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
inline constexpr char MON1[12] = {'J', 'F', 'M', 'A', 'M', 'J', 'J', 'A', 'S', 'O', 'N', 'D'};
inline constexpr char DOW1[7] = {'M', 'T', 'W', 'T', 'F', 'S', 'S'};  // Monday at the top (3-6)
inline constexpr int TACHY[14] = {500, 400, 300, 250, 200, 180, 160, 140, 120, 110, 100, 90, 80, 70};
constexpr double tachyAng(int v) { return (3600.0 / v) / 60.0 * TAU_D; }

/* ---------- marks: everything drawn before the text (compile time, flash) ---------- */

template<class L> constexpr void build_marks(L &b, int design) {
  const uint16_t ink = tcol(26, 26, 28);
  switch (design) {
    case D_BAUHAUS: {
      for (int i = 0; i < 60; i++) {
        const double ang = i / 60.0 * TAU_D;
        if (i % 5)
          radial(b, ang, 104, 109, 1.0, tcol(70, 68, 64), 230);
        else
          radial(b, ang, 92, 109, 2.6, ink, 256);
      }
      break;
    }
    case D_STATION: {
      const uint16_t sink = tcol(14, 14, 14);
      for (int i = 0; i < 60; i++) {
        const double ang = i / 60.0 * TAU_D;
        if (i % 5)
          radial(b, ang, 96, 104, 2.0, sink, 256);
        else
          radial(b, ang, 76, 104, 6.6, sink, 256);
      }
      break;
    }
    case D_DRESS: {
      const uint16_t goldM = tcol(200, 162, 88);
      for (int i = 0; i < 60; i++)
        if (i % 5) radial(b, i / 60.0 * TAU_D, 107, 110.5, 1.0, goldM, 191);
      auto faceted = [&](double ang, double l0, double l1, double w, double cx, double cy) {
        double barpts[8]{};
        bar(l0, l1, w, w, barpts);
        hand(b, ang, barpts, 4, tcol(0, 0, 0), 128, cx, cy, 0.9, 1.4);
        const double s = sin_d(ang), c = cos_d(ang);
        const double f1[8] = {l0, -w / 2, l1, -w / 2, l1, 0, l0, 0};
        hand(b, ang, f1, 4, tcol(litGold(-c, -s, 0.06)), 256, cx, cy);
        const double f2[8] = {l0, 0, l1, 0, l1, w / 2, l0, w / 2};
        hand(b, ang, f2, 4, tcol(litGold(c, s, -0.06)), 256, cx, cy);
      };
      for (int i = 0; i < 12; i++) {
        const double ang = i / 12.0 * TAU_D;
        if (i == 3) continue;  // date window
        if (i == 0) {
          faceted(ang, 82, 106, 4.4, 116.4, 120);
          faceted(ang, 82, 106, 4.4, 123.6, 120);
        } else {
          faceted(ang, 84, 106, 5.6, 120, 120);
        }
      }
      // date window at 3 (frame, cream, inner shade); the date text comes after
      const double FRAME[8] = {195.4, 109.4, 224.6, 109.4, 224.6, 130.6, 195.4, 130.6};
      b.poly(FRAME, 4, goldM, 256);
      const double CREAM[8] = {197, 111, 223, 111, 223, 129, 197, 129};
      b.poly(CREAM, 4, tcol(244, 240, 228), 256);
      const double SHADE[8] = {197, 111, 223, 111, 223, 112.4, 197, 112.4};
      b.poly(SHADE, 4, tcol(0, 0, 0), 56);
      break;
    }
    case D_FIELD: {
      const uint16_t cream = tcol(236, 226, 196);
      for (int i = 1; i < 60; i++) {
        const double ang = i / 60.0 * TAU_D;
        if (i % 5)
          radial(b, ang, 105.5, 113.5, 1.2, cream, 217);
        else
          radial(b, ang, 103, 113.5, 2.8, cream, 256);
      }
      const double TRI[6] = {115, -6.5, 115, 6.5, 101, 0};
      double pts[6]{};  // shape(0, ...): (l, w) -> (120 + w, 120 - l)
      for (int k = 0; k < 3; k++) {
        pts[2 * k] = 120 + TRI[2 * k + 1];
        pts[2 * k + 1] = 120 - TRI[2 * k];
      }
      b.poly(pts, 3, cream, 256);
      break;
    }
    case D_SKYDIAL: {
      const uint16_t white = tcol(255, 255, 255), edge = tcol(8, 26, 56);
      for (int i = 0; i < 12; i++) {
        const double ang = i / 12.0 * TAU_D;
        const bool card = i % 3 == 0;
        double pts[8]{}, grown[8]{};
        bar(card ? 97 : 102, 113, card ? 3.4 : 2.2, card ? 3.4 : 2.2, pts);
        grow(pts, 4, 1.0, grown);
        hand(b, ang, grown, 4, edge, 66);
        hand(b, ang, pts, 4, white, 256);
      }
      // (the weather icon at 9 is blended at run time, after these)
      break;
    }
    case D_CHRONO: {
      const uint16_t white = tcol(244, 245, 246), black = tcol(22, 24, 28), trackC = tcol(46, 50, 56);
      for (int k = 0; k < 14; k++) onePx(b, tachyAng(TACHY[k]), 101.6, 104.2, white, 256);
      // minor hashes between the major tachy values
      int tminor[64]{};
      int tn = 0;
      auto inTachy = [](int v) {
        for (int t : TACHY)
          if (t == v) return true;
        return false;
      };
      for (int v = 65; v < 200; v += 5)
        if (!inTachy(v)) tminor[tn++] = v;
      for (int v = 210; v < 300; v += 10)
        if (!inTachy(v)) tminor[tn++] = v;
      for (int v = 325; v < 500; v += 25)
        if (!inTachy(v)) tminor[tn++] = v;
      for (int k = 0; k < tn; k++) onePx(b, tachyAng(tminor[k]), 101.6, 103.2, tcol(150, 154, 160), 256);
      const double TRI[6] = {101.6, -3, 101.6, 3, 106.5, 0};
      double pts[6]{};
      for (int k = 0; k < 3; k++) {
        pts[2 * k] = 120 + TRI[2 * k + 1];
        pts[2 * k + 1] = 120 - TRI[2 * k];
      }
      b.poly(pts, 3, white, 256);
      for (int i = 0; i < 120; i++) {
        const double ang = i / 120.0 * TAU_D;
        if (i % 10 == 0)
          radial(b, ang, 94.5, 101.2, 1.6, black, 256);
        else if (i % 2 == 0)
          onePx(b, ang, 96.3, 101.2, trackC, 256);
        else
          onePx(b, ang, 98.6, 101.2, trackC, 191);
      }
      // applied faceted batons with a black lacquer insert
      for (int i = 1; i < 12; i++) {
        const double ang = i / 12.0 * TAU_D;
        const double s = sin_d(ang), c = cos_d(ang), w = 5.2;
        double barpts[8]{}, insert[8]{};
        bar(79, 92.5, w, w, barpts);
        hand(b, ang, barpts, 4, tcol(0, 0, 0), 77, 120, 120, 0.8, 1.3);
        const double f1[8] = {79, -w / 2, 92.5, -w / 2, 92.5, 0, 79, 0};
        hand(b, ang, f1, 4, tcol(litSteel(-c, -s, 0.05)), 256);
        const double f2[8] = {79, 0, 92.5, 0, 92.5, w / 2, 79, w / 2};
        hand(b, ang, f2, 4, tcol(litSteel(c, s, -0.05)), 256);
        bar(80.4, 91.1, 2.0, 2.0, insert);
        hand(b, ang, insert, 4, black, 256);
      }
      // sub-dial ticks (month 12, weekday 7, 24-hour 24)
      auto subTicks = [&](double sx, double sy, int n, double r0, double r1, int every) {
        for (int i = 0; i < n; i++) {
          const double ang = i / double(n) * TAU_D;
          if (every && i % every == 0)
            radial(b, ang, r0 - 1.5, r1, 1.5, white, 256, sx, sy);
          else
            onePx(b, ang, r0, r1, white, 217, sx, sy);
        }
      };
      subTicks(70, 120, 12, 19.8, 22.2, 0);
      for (int i = 0; i < 7; i++) onePx(b, i / 7.0 * TAU_D, 19.8, 22.2, white, 230, 170, 120);
      subTicks(120, 170, 24, 19.5, 22.2, 6);
      break;
    }
  }
}

// Per-design marks tables: built with generous capacities, then trimmed to
// their exact size (only the trimmed tables are stored).
using BigList = PrimList<320, 768, 4096>;
constexpr BigList marks_big(int design) {
  BigList b{};
  build_marks(b, design);
  return b;
}
template<int NP, int NE, int NX> constexpr PrimList<NP, NE, NX> trim(const BigList &b) {
  PrimList<NP, NE, NX> t{};
  for (int i = 0; i < NP; i++) t.p[i] = b.p[i];
  for (int i = 0; i < NE; i++) t.e[i] = b.e[i];
  for (int i = 0; i < b.nx; i++) t.x[i] = b.x[i];
  t.np = b.np;
  t.ne = b.ne;
  t.nx = b.nx;
  return t;
}
template<int D>
inline constexpr auto MARKS =
    trim<marks_big(D).np, imax(1, marks_big(D).ne), imax(1, marks_big(D).nx)>(marks_big(D));

/* ---------- per-row drawing of primitives (integer) ---------- */

// Blend target levels (tr, tg, tb) at a/256 into row[x] (as the float blendpx).
ANALOG_HOT void blend(uint16_t *row, int x, int tr, int tg, int tb, int a) {
  const uint16_t cur = swap565(row[x]);
  const int cr = cur >> 11, cg = (cur >> 5) & 63, cb = cur & 31;
  const int r = cr + (((tr - cr) * a + 128) >> 8);
  const int g = cg + (((tg - cg) * a + 128) >> 8);
  const int b = cb + (((tb - cb) * a + 128) >> 8);
  row[x] = swap565((uint16_t)((r << 11) | (g << 5) | b));
}

// Horizontal span [xa, xb) (Q16) with exact per-pixel overlap coverage.
inline void span_row(uint16_t *row, int32_t xa, int32_t xb, uint16_t col, int alpha) {
  if (xb <= xa) return;
  int px0 = xa >> 16, px1 = (xb + 0xFFFF) >> 16;
  if (px0 < 0) px0 = 0;
  if (px1 > W) px1 = W;
  const int tr = col >> 11, tg = (col >> 5) & 63, tb = col & 31;
  const uint16_t solid = swap565(col);
  for (int px = px0; px < px1; px++) {
    const int32_t lo = xa > (px << 16) ? xa : (px << 16);
    const int32_t hi = xb < ((px + 1) << 16) ? xb : ((px + 1) << 16);
    const int a = ((hi - lo) * alpha) >> 16;
    if (a >= 255) {
      row[px] = solid;
    } else if (a > 0) {
      blend(row, px, tr, tg, tb, a);
    }
  }
}

inline void poly_row(uint16_t *row, int y, const Prim &p, const Edge *E) {
  int32_t xs[8];
  int8_t ds[8];
  int cnt = 0;
  const Edge *e = E + p.a0;
  for (int k = 0; k < p.a1; k++, e++) {
    if (y < e->y0 || y > (e->y1d >> 1)) continue;
    if (cnt >= 8) break;
    xs[cnt] = e->x + (y - e->y0) * e->dx;
    ds[cnt] = (e->y1d & 1) ? 1 : -1;
    cnt++;
  }
  if (cnt < 2) return;
  for (int i = 1; i < cnt; i++) {  // insertion sort by x (few crossings)
    const int32_t kx = xs[i];
    const int8_t kd = ds[i];
    int j = i - 1;
    while (j >= 0 && xs[j] > kx) {
      xs[j + 1] = xs[j];
      ds[j + 1] = ds[j];
      j--;
    }
    xs[j + 1] = kx;
    ds[j + 1] = kd;
  }
  int w = 0;
  for (int i = 0; i + 1 < cnt; i++) {
    w += ds[i];
    if (w != 0) span_row(row, xs[i], xs[i + 1], p.col, p.alpha);
  }
}

inline void pix_row(uint16_t *row, int y, const Prim &p, const Pix *X) {
  const int tr = p.col >> 11, tg = (p.col >> 5) & 63, tb = p.col & 31;
  const Pix *q = X + p.a0;
  for (int k = 0; k < p.a1; k++, q++)
    if (q->y == y) blend(row, q->x, tr, tg, tb, q->a);
}

inline void disc_row(uint16_t *row, int y, const Prim &p) {
  const int cx = p.a0, cy = p.a1, r6 = p.a2;
  const uint16_t *drow = &DIST.v[didx(y - cy) * 120];
  const int R = ((r6 + 32 + 63) >> 6) + 1;
  const int x0 = cx - R < 0 ? 0 : cx - R, x1 = cx + R > W ? W : cx + R;
  const int tr = p.col >> 11, tg = (p.col >> 5) & 63, tb = p.col & 31;
  const uint16_t solid = swap565(p.col);
  for (int x = x0; x < x1; x++) {
    int c = r6 + 32 - drow[didx(x - cx)];  // clamp01(r - d + 0.5), Q6
    if (c <= 0) continue;
    if (c > 64) c = 64;
    const int a = (c * p.alpha) >> 6;
    if (a >= 255)
      row[x] = solid;
    else if (a > 0)
      blend(row, x, tr, tg, tb, a);
  }
}

inline void draw_prims(uint16_t *row, int y, const Prim *P, int n, const Edge *E, const Pix *X) {
  for (int k = 0; k < n; k++) {
    const Prim &p = P[k];
    if (y < p.ymin || y > p.ymax) continue;
    if (p.kind == K_POLY)
      poly_row(row, y, p, E);
    else if (p.kind == K_PIX)
      pix_row(row, y, p, X);
    else
      disc_row(row, y, p);
  }
}

/* ---------- 3-3 sunburst noise + angle bins ---------- */

// Per-0.5°-bin hash noise (built once at boot, double precision like the preview).
inline int8_t g_hash720[720];
inline void build_hash720() {
  static bool done = false;
  if (done) return;
  done = true;
  for (int n = 0; n < 720; n++) {
    const double s = std::sin(n * 127.1 + 311.7) * 43758.5453;
    const double h = (s - std::floor(s)) * 2 - 1;
    g_hash720[n] = (int8_t)std::lround(h * 127);
  }
}

// floor((atan2(dy, dx) + pi) / tau * 720) for dx = dx2 / 2, dy = dy2 / 2, with
// the float renderer's polynomial atan2 (max err ~0.0043 rad) in fixed point.
ANALOG_HOT int angle_bin720(int dx2, int dy2) {
  const int ax = dx2 < 0 ? -dx2 : dx2, ay = dy2 < 0 ? -dy2 : dy2;
  const bool swapped = ay > ax;
  const int big = swapped ? ay : ax, sml = swapped ? ax : ay;
  const int32_t r = (sml << 15) / big;  // Q15
  const int32_t r2 = (r * r) >> 15;
  const int32_t poly = 32763 + ((r2 * (-10786 + ((r2 * (5600 + ((r2 * -1980) >> 15))) >> 15))) >> 15);
  int32_t a = (((r * poly) >> 15) * 58671) >> 16;  // radians Q15 -> bins Q8 (720 / tau)
  if (swapped) a = 180 * 256 - a;
  if (dx2 < 0) a = 360 * 256 - a;
  if (dy2 < 0) a = -a;
  return clampi((a + 360 * 256) >> 8, 0, 719);
}

/* ---------- backgrounds: one row, per pixel, dithered (integer) ---------- */

// 3-1 Bauhaus: warm paper, radial (t^2 = d^2 / 170^2, no sqrt needed).
inline void bg_bauhaus(uint16_t *row, int y, const int *bias) {
  constexpr LC A = lc(246, 242, 235), B = lc(228, 222, 211);
  constexpr LC D = {B.r - A.r, B.g - A.g, B.b - A.b};
  const int dy2 = 2 * y - 239;
  const uint32_t yy = (uint32_t)(dy2 * dy2);
  for (int x = 0; x < W; x++) {
    const int dx2 = 2 * x - 239;
    const int32_t t = (int32_t)((((uint32_t)(dx2 * dx2) + yy) * 37154u) >> 16);  // 4d^2 / (4 * 170^2), Q16
    const LC c = {A.r + ((D.r * t) >> 16), A.g + ((D.g * t) >> 16), A.b + ((D.b * t) >> 16)};
    row[x] = dith(c, bias[x & 3]);
  }
}

// 3-2 Station: dark case + white dial on black or the weather sky.
inline void bg_station(uint16_t *row, int y, const int *bias, bool sky) {
  constexpr LC DIAL = lc(250, 250, 248), SHADE = lc(214, 214, 212);
  const int ty = clampi(((y - 2) * 4096) / 236, 0, 4096);  // Q12
  const LC bez = mixt(lc(84, 86, 90), lc(22, 23, 25), ty, 12);
  const LC lipc = mixt(lc(170, 172, 176), lc(70, 72, 76), ty, 12);
  uint16_t dial4[4];
  for (int k = 0; k < 4; k++) dial4[k] = dith(DIAL, bias[k]);
  const uint16_t *drow = &DIST.v[didx(y - 120) * 120];
  for (int x = 0; x < W; x++) {
    const int d = drow[didx(x - 120)];
    if (d >= 120 * DQ) {  // outside the case
      if (!sky) row[x] = 0;
      continue;
    }
    if (d <= 96 * DQ) {  // plain dial
      row[x] = dial4[x & 3];
      continue;
    }
    LC c = bez;
    const int dl = d - 6989;  // lip ring at 109.2, half width 1.2
    if (dl > -77 && dl < 77) c = mixt(c, lipc, imax(0, 4096 - (((dl < 0 ? -dl : dl) * 3413) >> 6)), 12);
    const int cin = clampi(Q6(108.5) - d, 0, 64);
    c = mixt(c, DIAL, cin, 6);
    if (cin) {
      const int t = clampi(((d - 96 * DQ) * 21845) >> 12, 0, 4096);  // smoothstep(96, 108, d)
      const int s = (((t * t) >> 12) * (3 * 4096 - 2 * t)) >> 12;
      c = mixt(c, SHADE, (cin * s) >> 7, 12);  // cIn * s * 0.5
    }
    const int cout = 120 * DQ - d;
    if (cout < 64) c = mixt(sky ? dec_lc(row[x]) : LC{0, 0, 0}, c, cout, 6);
    row[x] = dith(c, bias[x & 3]);
  }
}

// 3-3 Dress: navy sunburst, gold chapter ring.
inline void bg_dress(uint16_t *row, int y, const int *bias) {
  constexpr LC GOLD = lc(200, 162, 88);
  constexpr int32_t KR = (int32_t)(16.0 * 31 * 256 / 255 * 16 + 0.5), KG = (int32_t)(37.0 * 63 * 256 / 255 * 16 + 0.5),
                    KB = (int32_t)(86.0 * 31 * 256 / 255 * 16 + 0.5);
  const int dy2 = 2 * y - 239;
  const int32_t yy = dy2 * dy2;
  const uint16_t *drow = &DIST.v[didx(y - 120) * 120];
  for (int x = 0; x < W; x++) {
    const int dx2 = 2 * x - 239;
    const int32_t xx = dx2 * dx2;
    const int d = drow[didx(x - 120)];
    // l = 0.5 + 0.5 * cos(2θ + π/3) = 0.5 + 0.5 * (0.5 c2 - 0.866 s2)
    const int32_t f = ((xx - yy) * 2048 - dx2 * dy2 * 7094) / (xx + yy);  // Q12
    const int32_t l = 2048 + (f >> 1);
    int32_t b = 2703 + ((2540 * ((l * l) >> 12)) >> 12);  // 0.66 + 0.62 l^2, Q12
    const int m = d < 50 * DQ ? d : 50 * DQ;
    b += (g_hash720[angle_bin720(dx2, dy2)] * m * 740) >> 20;  // 0.07 * h/127 * min(1, d/50)
    const int q = clampi(((d - 70 * DQ) * 41943) >> 16, 0, 4096);  // clamp01((d - 70) / 100)
    b = (b * (4096 - ((1147 * ((q * q) >> 12)) >> 12))) >> 12;     // * (1 - 0.28 q^2)
    LC c = {(b * KR) >> 16, (b * KG) >> 16, (b * KB) >> 16};
    const int dr = d - Q6(113.5);  // gold ring, half width 0.9
    if (dr > -58 && dr < 58) {
      const int rc = 4096 - (((dr < 0 ? -dr : dr) * 4551) >> 6);
      if (rc > 0) c = mixt(c, GOLD, (rc * 3482) >> 12, 12);  // * 0.85 (rc <= 0 at the band ends)
    }
    row[x] = dith(c, bias[x & 3]);
  }
}

// 3-4 Field: matte black, railroad minute track.
inline void bg_field(uint16_t *row, int y, const int *bias) {
  constexpr LC A = lc(25, 25, 24), B = lc(12, 12, 12), CREAM = lc(236, 226, 196);
  const uint16_t *drow = &DIST.v[didx(y - 120) * 120];
  for (int x = 0; x < W; x++) {
    const int d = drow[didx(x - 120)];
    LC c = mixt(A, B, imin(4096, (d * 26214) >> 16), 12);  // clamp01(d / 160)
    const int d1 = d - Q6(105.5), d2 = d - Q6(113.5);
    const int a1 = d1 < 0 ? -d1 : d1, a2 = d2 < 0 ? -d2 : d2;
    const int am = a1 < a2 ? a1 : a2;
    if (am < 48) c = mixt(c, CREAM, ((4096 - ((am * 4096) / 48)) * 3277) >> 12, 12);  // ring * 0.8
    row[x] = dith(c, bias[x & 3]);
  }
}

// 3-6 sunray factor f = 4096 * (0.5 cos 2θ - 0.866 sin 2θ) (Q12, truncated), as
// ((xx - yy) * 2048 - dx2 * dy2 * 7094) / (xx + yy) for dx2 = 2 * dx, dy2 = 2 * dy
// (both odd). f depends only on |dx|, |dy| and sign(dx * dy), and swapping dx and
// dy negates it with the opposite sign, so one table serves both signs:
// SUNF[j * 102 + i] is f for |dx2| = 2i + 1, |dy2| = 2j + 1, dx * dy > 0, and f
// for dx * dy < 0 is -SUNF[i * 102 + j]. 102 x 102 covers d < 102 px, the only
// place the sunray is drawn. 20.8 KB flash; replaces a per-pixel divide.
constexpr int SUN_N = 102;
struct SunTab {
  int16_t v[SUN_N * SUN_N];
};
constexpr SunTab make_sunf() {
  SunTab t{};
  for (int j = 0; j < SUN_N; j++)
    for (int i = 0; i < SUN_N; i++) {
      const int32_t a = 2 * i + 1, b = 2 * j + 1;
      t.v[j * SUN_N + i] = (int16_t)(((a * a - b * b) * 2048 - a * b * 7094) / (a * a + b * b));
    }
  return t;
}
inline constexpr SunTab SUNF = make_sunf();

// 3-6 Chronograph: polished case, tachy ring, silver sunray dial, three sub-dials.
//
// The row is split into zones by distance from the centre (DIST rows are
// non-decreasing in |x - 120|, so each zone is an exact pair of x intervals
// found by a binary search) and only the maths that can change a zone's pixels
// runs there (d in Q6):
//   d < 6011           plain dial: the sunray alone — the ring, edge and track
//                      terms are exact no-ops there (dial blend weight 64 = the
//                      sunray colour itself, both track hairlines >= 38 away) —
//                      plus the sub-dials, which lie inside it (d <= 76.2 px)
//                      and never overlap each other; inside a sub-dial face
//                      (ds <= 1440) the face replaces the sunray, so the sunray
//                      is not computed there;
//   6086 <= d < 6440   between the track hairlines: the sunray alone (as above);
//   6528 <= d < 7201   the black ring alone (no dial blend, track or edge term);
//   d >= 7680          outside the case: the sky, or black;
//   the rest           every term (track hairlines, ring edge, case, edge blend).
// Output is identical to the single per-pixel loop it replaced.
struct SubRow {
  int sx, x0, x1;      // pixel range [x0, x1] that can be inside
  const uint16_t *drow;
  LC bv;               // bevel colour for this row
};
inline void bg_chrono(uint16_t *row, int y, const int *bias, bool sky) {
  constexpr LC CH0 = lc(74, 78, 86), CH1 = lc(246, 247, 250), ST0 = lc(72, 76, 84), ST1 = lc(214, 217, 222);
  constexpr LC WHITE = lc(255, 255, 255), RING = lc(28, 31, 36), RINGEDGE = lc(10, 11, 13), TRACK = lc(46, 50, 56);
  constexpr LC BV0 = lc(70, 74, 80), BV1 = lc(226, 228, 232), F0 = lc(34 * 0.97, 38 * 0.97, 44 * 0.97),
               F1 = lc(34 * 1.08, 38 * 1.08, 44 * 1.08), FEDGE = lc(16, 18, 21);
  constexpr int D_IN = 6011;  // plain dial: d < D_IN (see above)
  static const int SUBS[3][2] = {{70, 120}, {170, 120}, {120, 170}};
  const int ty = clampi((y * 4096) / 240, 0, 4096);
  const LC sv = mixt(lc(234, 236, 238), lc(194, 198, 204), ty, 12);
  SubRow subs[3];
  int ns = 0;
  for (int k = 0; k < 3; k++) {
    const int sy = SUBS[k][1];
    if (y < sy - 26 || y > sy + 25) continue;
    SubRow &s = subs[ns++];
    s.sx = SUBS[k][0];
    s.x0 = s.sx - 26;
    s.x1 = s.sx + 25;
    s.drow = &DIST.v[didx(y - sy) * 120];
    const int dys2 = 2 * (y - sy) + 1;
    s.bv = mixt(BV0, BV1, clampi(2048 + ((dys2 * 3420) >> 6), 0, 4096), 12);  // 0.5 + 0.6 dy / 23
  }
  const int dy2 = 2 * y - 239;
  const int32_t yy = dy2 * dy2;
  const uint16_t *drow = &DIST.v[didx(y - 120) * 120];
  // silver dial with a faint sunray: sv * (1 + 0.025 cos(2θ + π/3)); only
  // called for d < 102 px (SUNF's range)
  const int sj = imin(didx(y - 120), SUN_N - 1);  // rows past SUNF never draw the sunray
  const int16_t *sun_same = &SUNF.v[sj * SUN_N];  // dx * dy > 0: SUNF[sj * 102 + i]
  const int16_t *sun_opp = &SUNF.v[sj];           // dx * dy < 0: -SUNF[i * 102 + sj]
  const bool top = y < 120;
  auto sunray = [&](int x) __attribute__((always_inline)) -> LC {
    const int i = didx(x - 120);
    const int32_t f = ((x < 120) == top) ? sun_same[i] : -sun_opp[i * SUN_N];
    const int32_t k = (f * 26214) >> 16;  // 0.025 f, Q16
    return {sv.r + ((sv.r * k) >> 16), sv.g + ((sv.g * k) >> 16), sv.b + ((sv.b * k) >> 16)};
  };
  // general pixel (d < 120 px): every term but the sub-dials
  auto full_px = [&](int x) {
    const int d = drow[didx(x - 120)];
    const int dx2 = 2 * x - 239;
    LC c;
    if (d > 113 * DQ) {  // case: chamfer / step, lit from the upper left
      const int32_t cl = ((-dx2 * 2048 - dy2 * 3547) * 32) / d;  // cos(th - TL), Q12
      if (dx2 * dx2 + yy > 54289)  // d > 116.5 (4 d^2 > 4 * 116.5^2), exactly: a hard edge
        c = mixt(CH0, CH1, clampi(2048 + (cl >> 1), 0, 4096), 12);
      else
        c = mixt(ST0, ST1, clampi(2048 - ((cl * 1720) >> 12), 0, 4096), 12);
      const int dh = d - Q6(116.5);  // hairRing(d, 116.5, 0.8) * 0.7
      if (dh > -52 && dh < 52) c = mixt(c, WHITE, (imax(0, 4096 - (dh < 0 ? -dh : dh) * 80) * 2867) >> 12, 12);
      c = mixt(c, RING, clampi(114 * DQ - d, 0, 64), 6);
    } else {
      c = RING;
    }
    const int de = d - 7245;  // hairRing(d, 113.2, 0.7) * 0.6
    if (de > -45 && de < 45)
      c = mixt(c, RINGEDGE, (imax(0, 4096 - (((de < 0 ? -de : de) * 5851) >> 6)) * 2458) >> 12, 12);
    if (d < 102 * DQ) c = mixt(c, sunray(x), clampi(102 * DQ - d, 0, 64), 6);
    {  // track boundary hairlines (101.2, 94.5; half width 0.6) * 0.85
      const int t1 = d - 6477, t2 = d - 6048;
      const int a1 = t1 < 0 ? -t1 : t1, a2 = t2 < 0 ? -t2 : t2;
      const int am = a1 < a2 ? a1 : a2;
      if (am < 38) c = mixt(c, TRACK, ((4096 - ((am * 6827) >> 6)) * 3482) >> 12, 12);
    }
    const int cout = 120 * DQ - d;
    if (cout < 64) c = mixt(sky ? dec_lc(row[x]) : LC{0, 0, 0}, c, cout, 6);
    row[x] = dith(c, bias[x & 3]);
  };
  auto sun_px = [&](int x) __attribute__((always_inline)) { row[x] = dith(sunray(x), bias[x & 3]); };
  // plain dial pixel inside a sub-dial's x range
  auto sub_px = [&](int x) {
    LC c;
    int k = 0, ds = 0;
    for (; k < ns; k++) {  // at most one sub-dial contains the pixel
      const SubRow &s = subs[k];
      if (x < s.x0 || x > s.x1) continue;
      ds = s.drow[didx(x - s.sx)];
      if (ds <= Q6(25.5)) break;
    }
    if (k == ns) {
      c = sunray(x);
    } else {
      LC face = ((ds * 10) >> 10) & 1 ? F1 : F0;  // floor(d / 1.6) & 1
      const int dr = ds - 1453;                    // edge ring at 22.7, half width 0.9
      if (dr > -58 && dr < 58)
        face = mixt(face, FEDGE, (imax(0, 4096 - (((dr < 0 ? -dr : dr) * 4551) >> 6)) * 3277) >> 12, 12);
      const int tf = clampi(Q6(23.5) - ds, 0, 64);
      if (tf == 64) {
        c = face;
      } else {
        const LC cb = mixt(sunray(x), subs[k].bv, clampi(Q6(25.3) - ds, 0, 64), 6);
        c = mixt(cb, face, tf, 6);
      }
    }
    row[x] = dith(c, bias[x & 3]);
  };
  // zone boundaries: n[j] = pixels per side with d < T[j]
  static const int T[6] = {D_IN, 6086, 6440, 6528, 7201, 120 * DQ};
  int n[6];
  for (int j = 0; j < 6; j++) n[j] = dist_count(drow, T[j]);
#define CHRONO_ZONE(na, nb, PX)                                 \
  do {                                                          \
    for (int x = 120 - (nb); x < 120 - (na); x++) PX(x);         \
    for (int x = 120 + (na); x < 120 + (nb); x++) PX(x);         \
  } while (0)
  CHRONO_ZONE(n[0], n[1], full_px);  // inner track hairline
  CHRONO_ZONE(n[1], n[2], sun_px);   // minute track
  CHRONO_ZONE(n[2], n[3], full_px);  // outer track hairline
  {
    uint16_t ring4[4];
    for (int k = 0; k < 4; k++) ring4[k] = dith(RING, bias[k]);
    auto ring_px = [&](int x) __attribute__((always_inline)) { row[x] = ring4[x & 3]; };
    CHRONO_ZONE(n[3], n[4], ring_px);  // black ring
  }
  CHRONO_ZONE(n[4], n[5], full_px);  // ring edge, case, edge blend
  if (!sky) {
    auto black_px = [&](int x) __attribute__((always_inline)) { row[x] = 0; };
    CHRONO_ZONE(n[5], 120, black_px);
  }
#undef CHRONO_ZONE
  // plain dial: sunray runs between the sub-dial x ranges (merged, in x order)
  const int xi0 = 120 - n[0], xi1 = 120 + n[0];
  int rx0[3], rx1[3], nr = 0;
  for (int k = 0; k < ns; k++) {
    const int a = imax(subs[k].x0, xi0), b = imin(subs[k].x1 + 1, xi1);
    if (a >= b) continue;
    int j = nr++;
    while (j > 0 && rx0[j - 1] > a) {
      rx0[j] = rx0[j - 1];
      rx1[j] = rx1[j - 1];
      j--;
    }
    rx0[j] = a;
    rx1[j] = b;
  }
  int x = xi0;
  for (int r = 0; r <= nr; r++) {
    const int run_end = r < nr ? imax(x, rx0[r]) : xi1;
    for (; x < run_end; x++) sun_px(x);
    if (r < nr)
      for (; x < rx1[r]; x++) sub_px(x);
  }
}

/* ---------- text: ESPHome 4 bpp glyphs, cached ink boxes ---------- */

constexpr int MAX_TEXT = 40, INK_POOL = 1792, MAX_PAL = 6;
constexpr int TS_W = 96, TS_H = 32;  // the float renderer's scratch limits (layout semantics kept)

struct TextBox {
  int16_t x, y;   // screen position of the cached box
  uint8_t w, h;   // box size (px)
  uint8_t pal;    // palette index
  uint8_t pad;
  uint16_t off;   // 4 bpp rows in the ink pool, stride (w + 1) / 2, high nibble first
};
struct Pal {
  uint16_t px[16];  // fixed background: stored pixel per glyph level (1..15)
  uint16_t col;     // live: tcol() of the text colour, blended over the pixel
  uint8_t live;
};

inline const esphome::font::Glyph *next_glyph(esphome::font::Font *f, const char *&p) {
  uint32_t cp = (uint8_t)*p++;
  if (cp >= 0xC0 && (*p & 0xC0) == 0x80) {  // 2-byte UTF-8 (°)
    cp = ((cp & 0x1F) << 6) | ((uint8_t)*p++ & 0x3F);
  }
  return f->find_glyph(cp);
}
// String width = sum of advances.
inline int text_width(esphome::font::Font *f, const char *str) {
  int x_at = 0;
  for (const char *p = str; *p;) {
    const esphome::font::Glyph *g = next_glyph(f, p);
    if (g) x_at += g->advance;
  }
  return x_at;
}

/* ---------- prepared state (RAM) ---------- */

// Everything prepare() depends on (no padding: compared with memcmp).
struct Key {
  int8_t design{-1}, hour{0}, minute{0}, dow{0}, date{0}, mon{0}, cond{0}, around{0};
  int16_t temp{0};
  bool has_weather{false}, icon_white{false};
  const void *fonts{nullptr};
  bool operator==(const Key &o) const { return std::memcmp(this, &o, sizeof(Key)) == 0; }
};
static_assert(sizeof(Key) == 8 + 2 + 2 + sizeof(void *), "Key must have no padding");

// Hands + caps: at most 18 primitives / 43 edges (3-6).
using HandList = PrimList<20, 48, 1>;

// The prepared face (one instance, .bss; sizes in the report / header).
struct State {
  Key key{};
  bool valid{false};
  int8_t design{0};
  bool use_sky{false};  // the face shows the weather sky (sky_row is called)
  bool icon_on{false};
  int16_t icon_x{36};
  int8_t cond{0};
  bool icon_white{false};
  uint8_t ntext{0}, npal{0};
  uint16_t ink_used{0};
  HandList hands{};          // hands + caps (rebuilt per minute)
  TextBox text[MAX_TEXT]{};  // 3-6 uses 39
  Pal pal[MAX_PAL]{};        // 3-6 uses 5
  uint8_t ink[INK_POOL]{};   // 3-4 uses 1547 bytes, 3-6 1243
};
inline constinit State g_st{};

inline int find_pal_fixed(Col col, Col bg) {
  uint16_t px[16]{};
  for (int q = 1; q < 16; q++) {  // as ESPHome's print: (int)(c * on + bg * (1 - on))
    const float on = q / 15.0f;
    const int r5 = clampi((int)((float)col.r * on + (float)bg.r * (1 - on)) * 31 / 255, 0, 31);
    const int g6 = clampi((int)((float)col.g * on + (float)bg.g * (1 - on)) * 63 / 255, 0, 63);
    const int b5 = clampi((int)((float)col.b * on + (float)bg.b * (1 - on)) * 31 / 255, 0, 31);
    px[q] = swap565((uint16_t)((r5 << 11) | (g6 << 5) | b5));
  }
  State &S = g_st;
  for (int k = 0; k < S.npal; k++)
    if (!S.pal[k].live && std::memcmp(S.pal[k].px, px, sizeof(px)) == 0) return k;
  if (S.npal >= MAX_PAL) return -1;
  Pal &p = S.pal[S.npal];
  std::memcpy(p.px, px, sizeof(px));
  p.live = 0;
  p.col = 0;
  return S.npal++;
}
inline int find_pal_live(Col col) {
  State &S = g_st;
  const uint16_t c = tcol(col);
  for (int k = 0; k < S.npal; k++)
    if (S.pal[k].live && S.pal[k].col == c) return k;
  if (S.npal >= MAX_PAL) return -1;
  Pal &p = S.pal[S.npal];
  std::memset(p.px, 0, sizeof(p.px));
  p.live = 1;
  p.col = c;
  return S.npal++;
}

// Rasterise str into a cached 4 bpp box and position it by its ink box:
// align 'c' centres the ink box on (x, y), 'l' puts the ink's left edge at x
// (vertically centred on y). Same layout rules as the float renderer's scratch:
// advance layout, ESPHome glyph offsets, glyph pixels clipped to
// [0, width) x [0, font height + 2), later glyphs overwrite earlier ones, ink =
// levels >= 2; every non-zero level is drawn. Returns the ink width (0 when
// nothing was added).
inline int add_text(esphome::font::Font *f, const char *str, float x, float y, char align, int pal) {
  State &S = g_st;
  if (f == nullptr || pal < 0 || S.ntext >= MAX_TEXT) return 0;
  const int sw = clampi(text_width(f, str), 0, TS_W);
  const int sh = clampi(f->get_height() + 2, 0, TS_H);
  const int bpp = f->get_bpp();
  // box = union of the glyph rectangles inside [0, sw) x [0, sh)
  int bx0 = sw, by0 = sh, bx1 = 0, by1 = 0, x_at = 0;
  for (const char *p = str; *p;) {
    const esphome::font::Glyph *g = next_glyph(f, p);
    if (g == nullptr) continue;
    const int gx0 = imax(0, x_at + g->offset_x), gx1 = imin(sw, x_at + g->offset_x + g->width);
    const int gy0 = imax(0, g->offset_y), gy1 = imin(sh, g->offset_y + g->height);
    if (gx0 < gx1 && gy0 < gy1) {
      bx0 = imin(bx0, gx0);
      bx1 = imax(bx1, gx1);
      by0 = imin(by0, gy0);
      by1 = imax(by1, gy1);
    }
    x_at += g->advance;
  }
  if (bx1 <= bx0 || by1 <= by0) return 0;
  const int bw = bx1 - bx0, bh = by1 - by0, stride = (bw + 1) / 2;
  if (S.ink_used + stride * bh > INK_POOL) return 0;
  uint8_t *box = &S.ink[S.ink_used];
  std::memset(box, 0, stride * bh);
  x_at = 0;
  for (const char *p = str; *p;) {
    const esphome::font::Glyph *g = next_glyph(f, p);
    if (g == nullptr) continue;
    for (int j = 0; j < g->height; j++) {
      const int sy = j + g->offset_y;
      if (sy < by0 || sy >= by1) continue;
      for (int i = 0; i < g->width; i++) {
        const int sx = x_at + g->offset_x + i;
        if (sx < bx0 || sx >= bx1) continue;
        const size_t bit = ((size_t)j * g->width + i) * bpp;
        int v = 0;
        for (int k = 0; k < bpp; k++) {
          const size_t bb = bit + k;
          v = (v << 1) | ((g->data[bb >> 3] >> (7 - (bb & 7))) & 1);
        }
        if (bpp < 4) v = v * 15 / ((1 << bpp) - 1);
        uint8_t &cell = box[(sy - by0) * stride + ((sx - bx0) >> 1)];
        cell = ((sx - bx0) & 1) ? (uint8_t)((cell & 0xF0) | v) : (uint8_t)((cell & 0x0F) | (v << 4));
      }
    }
    x_at += g->advance;
  }
  int L = TS_W, T = TS_H, R = -1, B = -1;
  for (int j = 0; j < bh; j++)
    for (int i = 0; i < bw; i++) {
      const int q = (box[j * stride + (i >> 1)] >> ((i & 1) ? 0 : 4)) & 15;
      if (q >= 2) {
        L = imin(L, i + bx0);
        R = imax(R, i + bx0);
        T = imin(T, j + by0);
        B = imax(B, j + by0);
      }
    }
  if (R < 0) return 0;
  const int inkW = R - L + 1;
  const int sx = (int)std::lround(align == 'l' ? x - L : x - (L + inkW / 2.0f));
  const int sy = (int)std::lround(y - (T + (B - T + 1) / 2.0f));
  TextBox &t = S.text[S.ntext++];
  t.x = (int16_t)(sx + bx0);
  t.y = (int16_t)(sy + by0);
  t.w = (uint8_t)bw;
  t.h = (uint8_t)bh;
  t.pal = (uint8_t)pal;
  t.off = S.ink_used;
  S.ink_used += stride * bh;
  return inkW;
}

inline void text_row(uint16_t *row, int y) {
  const State &S = g_st;
  for (int e = 0; e < S.ntext; e++) {
    const TextBox &t = S.text[e];
    const int dy = y - t.y;
    if (dy < 0 || dy >= t.h) continue;
    const Pal &p = S.pal[t.pal];
    const uint8_t *src = &S.ink[t.off + dy * ((t.w + 1) / 2)];
    const int tr = p.col >> 11, tg = (p.col >> 5) & 63, tb = p.col & 31;
    for (int i = 0; i < t.w; i++) {
      const int q = (src[i >> 1] >> ((i & 1) ? 0 : 4)) & 15;
      if (!q) continue;
      const int x = t.x + i;
      if (x < 0 || x >= W) continue;
      if (p.live)
        blend(row, x, tr, tg, tb, (q * 273 + 8) >> 4);  // q / 15
      else
        row[x] = p.px[q];
    }
  }
}

/* ---------- per-minute preparation ---------- */

inline Col bauhaus_paper(double x, double y) {
  const double dx = x - 120, dy = y - 120;
  double t = std::sqrt(dx * dx + dy * dy) / 170.0;
  if (t > 1) t = 1;
  return mixc(C8(246, 242, 235), C8(228, 222, 211), t * t);
}
inline Col field_dialAt(double d) { return mixc(C8(25, 25, 24), C8(12, 12, 12), clamp01d(d / 160.0)); }
inline Col silver_at(int y) { return mixc(C8(234, 236, 238), C8(194, 198, 204), clamp01d(y / 240.0)); }

inline void prepare_texts(int design, const Ctx &ctx, const Fonts &F) {
  char buf[20];
  switch (design) {
    case D_BAUHAUS: {
      snprintf(buf, sizeof(buf), "%s %d", DAYS[ctx.dow % 7], ctx.date);
      add_text(F.f11_500, buf, 120, 172, 'c', find_pal_fixed(C8(112, 106, 98), bauhaus_paper(120.5, 172.5)));
      break;
    }
    case D_DRESS: {
      snprintf(buf, sizeof(buf), "%d", ctx.date);
      add_text(F.f13_500, buf, 210, 120.5f, 'c', find_pal_fixed(C8(18, 30, 62), C8(244, 240, 228)));
      break;
    }
    case D_FIELD: {
      for (int i = 1; i <= 12; i++) {
        const double ang = i / 12.0 * TAU_D;
        const double r = (i == 12 ? 82 : 84);
        double x = 120 + r * sin_d(ang);
        const double yy = 120 - r * cos_d(ang);
        if (i == 10) x += 2;
        snprintf(buf, sizeof(buf), "%d", i);
        add_text(F.f23_600, buf, (float)x, (float)yy, 'c', find_pal_fixed(C8(236, 226, 196), field_dialAt(r)));
      }
      break;
    }
    case D_SKYDIAL: {
      if (!ctx.has_weather) break;  // no complications without weather data
      // the sky animates under the text: glyph alpha over the actual pixel
      const int white = find_pal_live(C8(255, 255, 255));
      snprintf(buf, sizeof(buf), "%d°", (int)std::lround(ctx.temp));
      // centre the icon + temperature group at x=64 by the temperature's ink
      // width (faces.js: 22 + 4 + ink width): rasterise at x=0, then move it
      const int tw = add_text(F.f18_500, buf, 0, 120, 'l', white);
      g_st.icon_x = (int16_t)(64 - (22 + 4 + tw) / 2);
      if (tw) g_st.text[g_st.ntext - 1].x += g_st.icon_x + 26;
      snprintf(buf, sizeof(buf), "%s %d", DAYS[ctx.dow % 7], ctx.date);
      add_text(F.f18_500, buf, 176, 120, 'c', white);
      break;
    }
    case D_CHRONO: {
      const Col accent = C8(226, 78, 36), label = C8(168, 174, 182), subBg = C8(34, 38, 44);
      const int tachy = find_pal_fixed(C8(226, 228, 232), C8(28, 31, 36));
      for (int k = 0; k < 14; k++) {
        const double g = tachyAng(TACHY[k]);
        snprintf(buf, sizeof(buf), "%d", TACHY[k]);
        add_text(F.f8_600, buf, (float)(120 + 108.2 * sin_d(g)), (float)(120 - 108.2 * cos_d(g)), 'c', tachy);
      }
      add_text(F.f18_700, "12", 120, 35, 'c', find_pal_fixed(C8(22, 24, 28), silver_at(35)));
      add_text(F.f8_500, "AUTOMATIC", 120, 66, 'c', find_pal_fixed(C8(84, 88, 96), silver_at(66)));
      const int pa = find_pal_fixed(accent, subBg), pl = find_pal_fixed(label, subBg);
      for (int i = 0; i < 12; i++) {  // month at 9
        const double ang = i / 12.0 * TAU_D;
        buf[0] = MON1[i];
        buf[1] = 0;
        add_text(F.f7_700, buf, (float)(70 + 14.6 * sin_d(ang)), (float)(120 - 14.6 * cos_d(ang)), 'c',
                 i == ctx.mon ? pa : pl);
      }
      const int today = (ctx.dow + 6) % 7;
      for (int i = 0; i < 7; i++) {  // weekday at 3 (Monday at the top)
        const double ang = i / 7.0 * TAU_D;
        buf[0] = DOW1[i];
        buf[1] = 0;
        add_text(F.f8_700, buf, (float)(170 + 14.5 * sin_d(ang)), (float)(120 - 14.5 * cos_d(ang)), 'c',
                 i == today ? pa : pl);
      }
      static const char *const H24[4] = {"24", "6", "12", "18"};
      for (int k = 0; k < 4; k++) {  // 24-hour at 6
        const double g = (k * 6) / 24.0 * TAU_D;
        add_text(F.f7_600, H24[k], (float)(120 + 12.5 * sin_d(g)), (float)(170 - 12.5 * cos_d(g)), 'c', pl);
      }
      break;
    }
  }
}

// hands: everything drawn after the text (sub-dial hands, main hands, caps).
inline void build_hands(HandList &b, int design, const Ctx &ctx) {
  const double ah = ((ctx.hour % 12) + ctx.minute / 60.0) / 12.0 * TAU_D, am = ctx.minute / 60.0 * TAU_D;
  b.clear();
  switch (design) {
    case D_BAUHAUS: {
      const uint16_t ink = tcol(26, 26, 28);
      const double HP[8] = {-12, -2.5, 58, -1.9, 58, 1.9, -12, 2.5};
      const double MP[8] = {-14, -2.0, 97, -1.35, 97, 1.35, -14, 2.0};
      hand(b, ah, HP, 4, ink, 256);
      hand(b, am, MP, 4, ink, 256);
      b.disc(120, 120, 4.2, ink, 256);
      b.disc(120, 120, 2.4, tcol(236, 96, 28), 256);
      break;
    }
    case D_STATION: {
      const uint16_t ink = tcol(14, 14, 14);
      const double HP[8] = {-16, -4.7, 60, -4.1, 60, 4.1, -16, 4.7};
      const double MP[8] = {-19, -3.7, 98, -3.0, 98, 3.0, -19, 3.7};
      hand(b, ah, HP, 4, tcol(0, 0, 0), 46, 120, 120, 1.5, 2.5);
      hand(b, am, MP, 4, tcol(0, 0, 0), 46, 120, 120, 1.5, 2.5);
      hand(b, ah, HP, 4, ink, 256);
      hand(b, am, MP, 4, ink, 256);
      b.disc(120, 120, 5.5, ink, 256);
      b.disc(120, 120, 1.6, tcol(120, 120, 120), 256);
      break;
    }
    case D_DRESS: {
      auto dauphine = [&](double ang, double L, double w, double tail) {
        const double s = sin_d(ang), c = cos_d(ang);
        const double shd = 0.12 * L;
        const double t1[6] = {L, 0, shd, w, -tail, 0};
        hand(b, ang, t1, 3, tcol(0, 0, 0), 115, 120, 120, 1.6, 2.4);
        hand(b, ang, t1, 3, tcol(litGold(c, s, -0.04)), 256);
        const double t2[6] = {L, 0, -tail, 0, shd, -w};
        hand(b, ang, t2, 3, tcol(litGold(-c, -s, 0.04)), 256);
      };
      dauphine(ah, 60, 5.2, 11);
      dauphine(am, 99, 4.4, 13);
      b.disc(120, 120, 4.2, tcol(200, 162, 88), 256);
      b.disc(120, 120, 1.6, tcol(60, 44, 18), 256);
      break;
    }
    case D_FIELD: {
      const uint16_t lume = tcol(226, 218, 180), steel = tcol(176, 176, 170), orange = tcol(244, 112, 32);
      const double HOUT[14] = {-15, -2.4, 4, -4.9, 44, -4.2, 58, 0, 44, 4.2, 4, 4.9, -15, 2.4};
      const double HLUM[10] = {8, -3.5, 43, -3.0, 53, 0, 43, 3.0, 8, 3.5};
      const double MOUT[14] = {-19, -2.1, 4, -4.0, 80, -3.3, 97, 0, 80, 3.3, 4, 4.0, -19, 2.1};
      const double MLUM[10] = {9, -2.7, 79, -2.1, 91, 0, 79, 2.1, 9, 2.7};
      const double MTIP[6] = {79.5, -2.08, 91, 0, 79.5, 2.08};
      hand(b, ah, HOUT, 7, steel, 256);
      hand(b, ah, HLUM, 5, lume, 256);
      hand(b, am, MOUT, 7, steel, 256);
      hand(b, am, MLUM, 5, lume, 256);
      hand(b, am, MTIP, 3, orange, 256);
      b.disc(120, 120, 4.6, steel, 256);
      b.disc(120, 120, 2.2, orange, 256);
      break;
    }
    case D_SKYDIAL: {
      const uint16_t white = tcol(255, 255, 255), edge = tcol(8, 26, 56);
      auto haloHand = [&](double ang, const double *pts, int n) {
        double g1[10]{}, g2[10]{};
        grow(pts, n, 2.0, g1);
        hand(b, ang, g1, n, edge, 51);
        grow(pts, n, 0.9, g2);
        hand(b, ang, g2, n, edge, 102);
        hand(b, ang, pts, n, white, 256);
      };
      const double HP[10] = {-12, -2.9, 55, -2.3, 59, 0, 55, 2.3, -12, 2.9};
      const double MP[10] = {-15, -2.3, 90, -1.75, 94, 0, 90, 1.75, -15, 2.3};
      haloHand(ah, HP, 5);
      haloHand(am, MP, 5);
      b.disc(120, 120, 5.6, edge, 77);
      b.disc(120, 120, 4.2, white, 256);
      b.disc(120, 120, 1.4, tcol(90, 140, 210), 256);
      break;
    }
    case D_CHRONO: {
      const uint16_t black = tcol(22, 24, 28), white = tcol(244, 245, 246), accent = tcol(226, 78, 36);
      auto subHand = [&](int sx, int sy, double ang, double L) {
        const double pts[10] = {-5, -1.0, L - 3, -0.75, L, 0, L - 3, 0.75, -5, 1.0};
        hand(b, ang, pts, 5, accent, 256, sx, sy);
        b.disc(sx, sy, 2.5, accent, 256);
        b.disc(sx, sy, 1.0, tcol(60, 20, 10), 256);
      };
      subHand(70, 120, ctx.mon / 12.0 * TAU_D, 10);                          // month at 9
      subHand(170, 120, ((ctx.dow + 6) % 7) / 7.0 * TAU_D, 10);              // weekday at 3
      subHand(120, 170, (ctx.hour + ctx.minute / 60.0) / 24.0 * TAU_D, 18);  // 24-hour at 6
      const double HP[10] = {-14, -3.8, 70, -3.1, 76, 0, 70, 3.1, -14, 3.8};
      const double MP[10] = {-16, -3.0, 92, -2.3, 99, 0, 92, 2.3, -16, 3.0};
      const double HL[8] = {14, -1.6, 68, -1.3, 68, 1.3, 14, 1.6};
      const double ML[8] = {16, -1.25, 90, -1.0, 90, 1.0, 16, 1.25};
      hand(b, ah, HP, 5, tcol(0, 0, 0), 77, 120, 120, 1.3, 2.1);
      hand(b, am, MP, 5, tcol(0, 0, 0), 77, 120, 120, 1.3, 2.1);
      hand(b, ah, HP, 5, black, 256);
      hand(b, ah, HL, 4, white, 256);
      hand(b, am, MP, 5, black, 256);
      hand(b, am, ML, 4, white, 256);
      b.disc(120, 120, 5.2, black, 256);
      b.disc(120, 120, 3.0, tcol(200, 204, 210), 256);
      b.disc(120, 120, 1.5, accent, 256);
      break;
    }
  }
}

inline bool prepare(int design, const Ctx &ctx, const Fonts &F) {
  if (design < 0 || design >= DESIGN_COUNT) design = D_BAUHAUS;
  Key k{};
  k.design = (int8_t)design;
  k.hour = (int8_t)ctx.hour;
  k.minute = (int8_t)ctx.minute;
  k.dow = (int8_t)ctx.dow;
  k.date = (int8_t)ctx.date;
  k.mon = (int8_t)ctx.mon;
  k.around = (int8_t)ctx.around;
  // weather inputs only where the face shows them: temperature and condition
  // on 3-5, weather data on the sky faces (3-5 complications, 3-2/3-6 sky)
  if (design == D_SKYDIAL) {
    k.cond = (int8_t)ctx.cond;
    k.temp = (int16_t)std::lround(ctx.temp);
  }
  if (design_uses_sky(design, ctx.around, true)) k.has_weather = ctx.has_weather;
  k.icon_white = ctx.icon_white;
  k.fonts = F.f18_500;
  State &S = g_st;
  if (S.valid && S.key == k) return false;
  build_hash720();
  S.key = k;
  S.valid = true;
  S.design = (int8_t)design;
  S.use_sky = design_uses_sky(design, ctx.around, ctx.has_weather);
  S.icon_on = design == D_SKYDIAL && ctx.has_weather;
  S.cond = (int8_t)ctx.cond;
  S.icon_white = ctx.icon_white;
  S.icon_x = 36;  // 3-5: set by prepare_texts (complication geometry)
  S.ntext = 0;
  S.npal = 0;
  S.ink_used = 0;
  prepare_texts(design, ctx, F);
  build_hands(S.hands, design, ctx);
  return true;
}

inline void render_rows(uint16_t *out, int y_begin, int y_end, SkyRowFn sky_row) {
  const State &S = g_st;
  if (y_begin < 0) y_begin = 0;
  if (y_end > H) y_end = H;
  const Prim *mp = nullptr;
  const Edge *me = nullptr;
  const Pix *mx = nullptr;
  int mn = 0;
  switch (S.design) {
#define ANALOG_MARKS(D) \
  case D: mp = MARKS<D>.p; me = MARKS<D>.e; mx = MARKS<D>.x; mn = MARKS<D>.np; break;
    ANALOG_MARKS(D_BAUHAUS)
    ANALOG_MARKS(D_STATION)
    ANALOG_MARKS(D_DRESS)
    ANALOG_MARKS(D_FIELD)
    ANALOG_MARKS(D_SKYDIAL)
    ANALOG_MARKS(D_CHRONO)
#undef ANALOG_MARKS
  }
  const bool sky = S.use_sky && sky_row != nullptr;
  for (int y = y_begin; y < y_end; y++, out += W) {
    if (!S.valid) {
      std::memset(out, 0, W * sizeof(uint16_t));
      continue;
    }
    if (sky) {
      // the round dials (3-2, 3-6) cover every pixel with d < 120 px and read
      // the sky only where d >= 119 (edge blend): the sky may skip d < 119
      int n = 0;
      if (S.design != D_SKYDIAL) n = dist_count(&DIST.v[didx(y - 120) * 120], 119 * DQ);
      sky_row(out, y, 120 - n, 120 + n);
    } else if (S.design == D_SKYDIAL)
      std::memset(out, 0, W * sizeof(uint16_t));
    int bias[4];
    for (int k = 0; k < 4; k++) bias[k] = BAYER[((y & 3) << 2) | k] * 16 + 8;
    switch (S.design) {
      case D_BAUHAUS: bg_bauhaus(out, y, bias); break;
      case D_STATION: bg_station(out, y, bias, sky); break;
      case D_DRESS: bg_dress(out, y, bias); break;
      case D_FIELD: bg_field(out, y, bias); break;
      case D_CHRONO: bg_chrono(out, y, bias, sky); break;
      default: break;  // 3-5: the sky is the dial
    }
    draw_prims(out, y, mp, mn, me, mx);
    if (S.icon_on) icons::blend_row(out, y, S.icon_x + 9 - 14, 121 - 14, S.cond, 0, S.icon_white);  // centre (icon_x + 9, 121)
    text_row(out, y);
    draw_prims(out, y, S.hands.p, S.hands.np, S.hands.e, S.hands.x);
  }
}

// Render one strip (rows y0..y0+59) of a design and push it to the display.
// sky::begin() must have been called for this frame when the design uses the
// weather sky (3-5 always; 3-2/3-6 when around == 0 and there is weather data).
inline void render(esphome::display::Display &it, int y0, int design, Ctx &ctx, const Fonts &F) {
  static uint16_t row[W];
  prepare(design, ctx, F);
  for (int y = y0; y < y0 + 60 && y < H; y++) {
    render_rows(row, y, y + 1, sky::render_row_except);
    it.draw_pixels_at(0, y, W, 1, (const uint8_t *)row, esphome::display::COLOR_BITNESS_565, true);
  }
}

}  // namespace impl

// Public entry points (see the header comment and impl:: for the contracts).
inline bool prepare(int design, const Ctx &ctx, const Fonts &F) { return impl::prepare(design, ctx, F); }
inline void render_rows(uint16_t *out, int y_begin, int y_end, SkyRowFn sky_row) {
  impl::render_rows(out, y_begin, y_end, sky_row);
}
// True when the prepared face shows the weather sky (render_rows calls sky_row).
inline bool uses_sky() { return impl::g_st.use_sky; }
inline void render(esphome::display::Display &it, int y0, int design, Ctx &ctx, const Fonts &F) {
  impl::render(it, y0, design, ctx, F);
}

}  // namespace analog

#undef ANALOG_HOT
