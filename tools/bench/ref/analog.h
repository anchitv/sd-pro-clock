// Analog face renderer for the SD Pro clock — the six approved designs from
// previews/analog.html (port of previews/src/analog/faces.js).
//
// Device pipeline (mirrors the preview's "mimics the device pipeline" notes):
//  - one strip (60 rows) at a time; every pixel of a row is composited into a
//    240-px row buffer and pushed with draw_pixels_at (native RGB565 memcpy);
//  - backgrounds are computed per pixel and dithered into RGB565 (Bayer 4x4);
//  - polygons use exact coverage (scanline span overlap == the preview's
//    signed-area accumulation for the simple polygons used here);
//  - discs/rings: coverage from distance to the pixel centre;
//  - hairlines: Xiaolin Wu;
//  - text: ESPHome 4 bpp glyph bitmaps blitted against ONE fixed background
//    colour, exactly like ESPHome's font print (and like the preview's hook),
//    positioned by the ink box — so text sits under the hands like the preview.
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
  int icon_x{36};         // 3-5 complication group: icon left area (set by prepare_texts)
};

// True when the design shows the weather sky (as the project's analog.h; used
// by clockface.h): always on 3-5, on the round dials (3-2, 3-6) with "Weather
// sky" around the dial and weather data.
inline bool design_uses_sky(int design, int around, bool has_weather) {
  return design == D_SKYDIAL || ((design == D_STATION || design == D_CHRONO) && around == 0 && has_weather);
}

// Font instances used by the faces (ids match the YAML).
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

namespace impl {

constexpr int W = 240, H = 240;
constexpr float TAU = 6.28318530718f;
constexpr float PI = 3.14159265359f;

static const uint8_t BAYER[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};

struct Col {
  float r, g, b;
};
inline Col C8(uint8_t r, uint8_t g, uint8_t b) { return {float(r), float(g), float(b)}; }
inline Col mix(Col a, Col b, float t) { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t}; }
inline Col scl(Col a, float f) { return {a.r * f, a.g * f, a.b * f}; }
inline float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
inline int clampi(int v, int a, int b) { return v < a ? a : v > b ? b : v; }
inline float smoothf(float e0, float e1, float x) {
  float t = clamp01((x - e0) / (e1 - e0));
  return t * t * (3 - 2 * t);
}

inline uint16_t swap565(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }
inline void dec565(uint16_t stored, int &r, int &g, int &b) {
  const uint16_t v = swap565(stored);
  const int r5 = (v >> 11) & 31, g6 = (v >> 5) & 63, b5 = v & 31;
  r = (r5 << 3) | (r5 >> 2);
  g = (g6 << 2) | (g6 >> 4);
  b = (b5 << 3) | (b5 >> 2);
}
inline Col sky_col(const uint16_t *row, int x) {
  int r, g, b;
  dec565(row[x], r, g, b);
  return {float(r), float(g), float(b)};
}

// Dithered quantisation of a colour into the row buffer (as fillBackground()).
inline uint16_t dither565(Col c, int x, int y) {
  const float d = (BAYER[((y & 3) << 2) | (x & 3)] + 0.5f) / 16.0f;
  int r5 = (int)floorf(c.r * 31.0f / 255.0f + d);
  int g6 = (int)floorf(c.g * 63.0f / 255.0f + d);
  int b5 = (int)floorf(c.b * 31.0f / 255.0f + d);
  r5 = clampi(r5, 0, 31);
  g6 = clampi(g6, 0, 63);
  b5 = clampi(b5, 0, 31);
  return swap565((uint16_t)((r5 << 11) | (g6 << 5) | b5));
}

// Blend col at coverage cov (0..1, alpha already applied) into row[x].
inline void blendpx(uint16_t *row, int x, Col col, float cov) {
  if (cov <= 0.002f) return;
  if (x < 0 || x >= W) return;
  if (cov > 1) cov = 1;
  const uint16_t cur = swap565(row[x]);
  const int cr = (cur >> 11) & 31, cg = (cur >> 5) & 63, cb = cur & 31;
  const int a = (int)(cov * 256);
  const int tr = (int)(col.r * (31.0f / 255.0f));
  const int tg = (int)(col.g * (63.0f / 255.0f));
  const int tb = (int)(col.b * (31.0f / 255.0f));
  int r = cr + (((tr - cr) * a + 128) >> 8);
  int g = cg + (((tg - cg) * a + 128) >> 8);
  int b = cb + (((tb - cb) * a + 128) >> 8);
  r = clampi(r, 0, 31);
  g = clampi(g, 0, 63);
  b = clampi(b, 0, 31);
  row[x] = swap565((uint16_t)((r << 11) | (g << 5) | b));
}

/* ---------- polygons: exact coverage, one row ---------- */

inline void poly_row(uint16_t *row, int y, const float *pts, int n, Col col, int alpha) {
  const float yc = y + 0.5f;
  float miny = 1e9f, maxy = -1e9f;
  for (int i = 0; i < n; i++) {
    const float py = pts[2 * i + 1];
    if (py < miny) miny = py;
    if (py > maxy) maxy = py;
  }
  if (yc < miny || yc >= maxy) return;
  float xs[24];
  int dir[24];
  int cnt = 0;
  for (int i = 0; i < n; i++) {
    const int j = (i + 1) % n;
    const float x0 = pts[2 * i], y0 = pts[2 * i + 1];
    const float x1 = pts[2 * j], y1 = pts[2 * j + 1];
    if (y0 == y1) continue;
    if ((y0 <= yc && yc < y1) || (y1 <= yc && yc < y0)) {
      if (cnt >= 24) break;
      const float t = (yc - y0) / (y1 - y0);
      xs[cnt] = x0 + t * (x1 - x0);
      dir[cnt] = y0 < y1 ? 1 : -1;
      cnt++;
    }
  }
  if (cnt < 2) return;
  for (int i = 1; i < cnt; i++) {  // insertion sort by x (few crossings)
    const float kx = xs[i];
    const int kd = dir[i];
    int j = i - 1;
    while (j >= 0 && xs[j] > kx) {
      xs[j + 1] = xs[j];
      dir[j + 1] = dir[j];
      j--;
    }
    xs[j + 1] = kx;
    dir[j + 1] = kd;
  }
  const float af = alpha / 256.0f;
  int w = 0;
  for (int i = 0; i + 1 < cnt; i++) {
    w += dir[i];
    if (w == 0) continue;
    const float xa = xs[i], xb = xs[i + 1];
    const int px0 = (int)floorf(xa), px1 = (int)ceilf(xb);
    for (int px = px0; px < px1; px++) {
      const float lo = xa > (float)px ? xa : (float)px;
      const float hi = xb < (float)(px + 1) ? xb : (float)(px + 1);
      const float cov = hi - lo;
      if (cov > 0) blendpx(row, px, col, cov * af);
    }
  }
}
inline void poly_row(uint16_t *row, int y, const float *pts, int n, Col col) { poly_row(row, y, pts, n, col, 256); }

// hand()/shape() from the reference: pts are (along, across) px around a centre,
// rotated by ang (clockwise from 12).
inline void hand_row(uint16_t *row, int y, float ang, const float *pts, int n, Col col, int alpha, float cx,
                     float cy, float dx, float dy) {
  const float s = sinf(ang), c = cosf(ang);
  float out[24];
  const float ccx = cx + dx, ccy = cy + dy;
  for (int k = 0; k < n; k++) {
    const float l = pts[2 * k], w = pts[2 * k + 1];
    out[2 * k] = ccx + l * s + w * c;
    out[2 * k + 1] = ccy - l * c + w * s;
  }
  poly_row(row, y, out, n, col, alpha);
}
inline void hand_row(uint16_t *row, int y, float ang, const float *pts, int n, Col col, int alpha) {
  hand_row(row, y, ang, pts, n, col, alpha, 120, 120, 0, 0);
}

inline void bar(float r0, float r1, float w0, float w1, float *out) {
  out[0] = r0; out[1] = -w0 / 2; out[2] = r1; out[3] = -w1 / 2; out[4] = r1; out[5] = w1 / 2; out[6] = r0;
  out[7] = w0 / 2;
}
inline void radial_row(uint16_t *row, int y, float ang, float r0, float r1, float w, Col col, int alpha,
                       float cx = 120, float cy = 120) {
  float pts[8];
  bar(r0, r1, w, w, pts);
  hand_row(row, y, ang, pts, 4, col, alpha, cx, cy, 0, 0);
}

// grow() from the reference (halo outlines).
inline void grow(const float *pts, int n, float e, float *out) {
  for (int k = 0; k < n; k++) {
    const float l = pts[2 * k], w = pts[2 * k + 1];
    out[2 * k] = l + (l >= 0 ? e : -e) * (fabsf(w) < 0.01f ? 1.2f : 0.7f);
    out[2 * k + 1] = w == 0 ? 0 : w + (w > 0 ? e : -e);
  }
}

/* ---------- discs and rings ---------- */

inline void ring_row(uint16_t *row, int y, float cx, float cy, float r0, float r1, Col col, int alpha) {
  if (y < cy - r1 - 1 || y > cy + r1 + 1) return;
  const float dy = y + 0.5f - cy;
  const float af = alpha / 256.0f;
  const float dxmax = sqrtf(std::max(0.0f, (r1 + 0.5f) * (r1 + 0.5f) - dy * dy));
  int x0 = (int)floorf(cx - dxmax), x1 = (int)ceilf(cx + dxmax);
  if (x0 < 0) x0 = 0;
  if (x1 > W - 1) x1 = W - 1;
  for (int x = x0; x <= x1; x++) {
    const float dx = x + 0.5f - cx;
    const float d = sqrtf(dx * dx + dy * dy);
    float c = clamp01(r1 - d + 0.5f);
    if (r0 > 0) c = std::min(c, clamp01(d - r0 + 0.5f));
    if (c > 0.002f) blendpx(row, x, col, c * af);
  }
}
inline void disc_row(uint16_t *row, int y, float cx, float cy, float r, Col col) {
  ring_row(row, y, cx, cy, 0, r, col, 256);
}
inline void disc_row(uint16_t *row, int y, float cx, float cy, float r, Col col, int alpha) {
  ring_row(row, y, cx, cy, 0, r, col, alpha);
}

/* ---------- Xiaolin Wu hairlines ---------- */

inline void wu_row(uint16_t *row, int y, float fx0, float fy0, float fx1, float fy1, Col col, int alpha) {
  float x0 = fx0 - 0.5f, y0 = fy0 - 0.5f, x1 = fx1 - 0.5f, y1 = fy1 - 0.5f;
  bool steep = fabsf(y1 - y0) > fabsf(x1 - x0);
  if (steep) {
    float t = x0; x0 = y0; y0 = t;
    t = x1; x1 = y1; y1 = t;
  }
  if (x0 > x1) {
    float t = x0; x0 = x1; x1 = t;
    t = y0; y0 = y1; y1 = t;
  }
  const float dx = x1 - x0, dy = y1 - y0;
  const float g = dx == 0 ? 1 : dy / dx;
  const float af = alpha / 256.0f;
  auto fpart = [](float v) { return v - floorf(v); };
  auto plot = [&](int x, int py, float c) {
    const int px = steep ? py : x;
    const int sy = steep ? x : py;
    if (px < 0 || px >= W || sy != y || c <= 0.002f) return;
    blendpx(row, px, col, c * af);
  };
  float xend = roundf(x0);
  float yend = y0 + g * (xend - x0);
  const float xgap = 1 - fpart(x0 + 0.5f);
  const int xp1 = (int)xend, yp1 = (int)floorf(yend);
  plot(xp1, yp1, (1 - fpart(yend)) * xgap);
  plot(xp1, yp1 + 1, fpart(yend) * xgap);
  float inter = yend + g;
  xend = roundf(x1);
  yend = y1 + g * (xend - x1);
  const float xgap2 = fpart(x1 + 0.5f);
  const int xp2 = (int)xend;
  plot(xp2, (int)floorf(yend), (1 - fpart(yend)) * xgap2);
  plot(xp2, (int)floorf(yend) + 1, fpart(yend) * xgap2);
  for (int x = xp1 + 1; x < xp2; x++) {
    const int iy = (int)floorf(inter);
    plot(x, iy, 1 - fpart(inter));
    plot(x, iy + 1, fpart(inter));
    inter += g;
  }
}
inline void onePx_row(uint16_t *row, int y, float ang, float r0, float r1, Col col, int alpha, float cx = 120,
                      float cy = 120) {
  const float s = sinf(ang), c = cosf(ang);
  wu_row(row, y, cx + r0 * s, cy - r0 * c, cx + r1 * s, cy - r1 * c, col, alpha);
}

/* ---------- fast atan2 (polynomial; max err ~0.0043 rad) ---------- */

inline float atan2_fast(float y, float x) {
  const float ax = fabsf(x), ay = fabsf(y);
  const bool swapped = ay > ax;
  const float big = swapped ? ay : ax, sml = swapped ? ax : ay;
  const float r = sml / (big + 1e-20f);
  const float r2 = r * r;
  float a = r * (0.999852f + r2 * (-0.329155f + r2 * (0.170889f + r2 * -0.060438f)));
  if (swapped) a = (float)(PI / 2) - a;
  if (x < 0) a = (float)PI - a;
  if (y < 0) a = -a;
  return a;
}

/* ---------- text: ESPHome 4 bpp glyphs, ink-box aligned ---------- */

// One shared scratch the string is rasterised into (positioning and ink boxes
// are cached per frame; the scratch is re-rasterised per row when blitting).
constexpr int TS_W = 96, TS_H = 32;
inline uint8_t g_scratch[TS_W * TS_H];

struct TextEl {
  char str[20];
  esphome::font::Font *font;
  float x, y;  // anchor (screen px)
  char align;  // 'c' centre ink box on (x,y), 'l' ink left edge at x, centred on y
  Col col;     // text colour
  Col bg;      // fixed background colour to blend against
  int sx, sy;  // screen position of the scratch top-left
  int sw, sh;  // scratch box used
  int inkW;
  bool valid{false};
};
inline TextEl g_tel[48];
inline int g_tel_n{0};

// Rasterise t.str into the scratch: advance layout, ESPHome glyph offsets,
// continuous MSB-first 4 bpp bit stream (exactly how Font::print reads it).
inline void rasterise_text(const TextEl &t) {
  esphome::font::Font *f = t.font;
  const int bpp = f->get_bpp();
  int x_at = 0;
  for (const char *p = t.str; *p;) {
    uint32_t cp = (uint8_t)*p++;
    const esphome::font::Glyph *g = f->find_glyph(cp);
    if (g == nullptr) continue;
    for (int j = 0; j < g->height; j++) {
      const int sy = j + g->offset_y;
      if (sy < 0 || sy >= TS_H) continue;
      for (int i = 0; i < g->width; i++) {
        const int sx = x_at + g->offset_x + i;
        if (sx < 0 || sx >= TS_W) continue;
        size_t bit = ((size_t)j * g->width + i) * bpp;
        int v = 0;
        for (int k = 0; k < bpp; k++) {
          const size_t b = bit + k;
          v = (v << 1) | ((g->data[b >> 3] >> (7 - (b & 7))) & 1);
        }
        g_scratch[sy * TS_W + sx] = (uint8_t)v;
      }
    }
    x_at += g->advance;
  }
}
// String width = sum of advances.
inline int text_width(esphome::font::Font *f, const char *str) {
  int x_at = 0;
  for (const char *p = str; *p;) {
    const esphome::font::Glyph *g = f->find_glyph((uint8_t)*p++);
    if (g) x_at += g->advance;
  }
  return x_at;
}
// Clear the scratch region a string of width `sw` can touch (+8 for bearings).
// The scratch is shared and re-rasterised per row; clearing all of it per call
// would dominate.
inline void clear_scratch(int sw) {
  if (sw > TS_W - 8) sw = TS_W - 8;
  for (int j = 0; j < TS_H; j++) std::memset(&g_scratch[j * TS_W], 0, sw + 8);
}

// Compute the ink box + screen position for a text element (fills t).
inline void place_text(TextEl &t) {
  t.sw = clampi(text_width(t.font, t.str), 0, TS_W);
  t.sh = clampi(t.font->get_height() + 2, 0, TS_H);
  clear_scratch(t.sw);
  rasterise_text(t);
  int L = TS_W, T = TS_H, R = -1, B = -1;
  for (int j = 0; j < t.sh; j++)
    for (int i = 0; i < t.sw; i++) {
      if (g_scratch[j * TS_W + i] >= 2) {
        if (i < L) L = i;
        if (i > R) R = i;
        if (j < T) T = j;
        if (j > B) B = j;
      }
    }
  if (R < 0) {
    t.valid = false;
    return;
  }
  const int inkW = R - L + 1;
  t.inkW = inkW;
  t.sx = (int)std::lround(t.align == 'l' ? t.x - L : t.x - (L + inkW / 2.0f));
  t.sy = (int)std::lround(t.y - (T + (B - T + 1) / 2.0f));
  t.valid = true;
}

// Blit all text elements' row y (those that intersect) into the display row.
inline void text_row(uint16_t *row, int y) {
  for (int e = 0; e < g_tel_n; e++) {
    const TextEl &t = g_tel[e];
    if (!t.valid) continue;
    const int dy = y - t.sy;
    if (dy < 0 || dy >= t.sh) continue;
    clear_scratch(t.sw);
    rasterise_text(t);  // scratch is shared; re-rasterise (cheap, few elements per row)
    for (int i = 0; i < t.sw; i++) {
      const int q = g_scratch[dy * TS_W + i];
      if (!q) continue;
      const int x = t.sx + i;
      if (x < 0 || x >= W) continue;
      const float on = q / 15.0f;
      const int r5 = clampi((int)(t.col.r * on + t.bg.r * (1 - on)) * 31 / 255, 0, 31);
      const int g6 = clampi((int)(t.col.g * on + t.bg.g * (1 - on)) * 63 / 255, 0, 63);
      const int b5 = clampi((int)(t.col.b * on + t.bg.b * (1 - on)) * 31 / 255, 0, 31);
      const uint16_t nv = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
      row[x] = swap565(nv);
    }
  }
}

// Register a text element (positioned now, blitted during the row loop).
inline void add_text(esphome::font::Font *font, const char *str, float x, float y, char align, Col col,
                     Col bg) {
  if (g_tel_n >= 48) return;
  TextEl &t = g_tel[g_tel_n];
  t = TextEl{};
  t.font = font;
  snprintf(t.str, sizeof(t.str), "%s", str);
  t.x = x;
  t.y = y;
  t.align = align;
  t.col = col;
  t.bg = bg;
  place_text(t);
  if (t.valid) g_tel_n++;
}

/* ---------- shared tables ---------- */

static const char *DAYS[7] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
static const char MON1[12] = {'J', 'F', 'M', 'A', 'M', 'J', 'J', 'A', 'S', 'O', 'N', 'D'};
static const char DOW1[7] = {'M', 'T', 'W', 'T', 'F', 'S', 'S'};  // Monday at the top (3-6)

// 3-3 / 3-6 light direction (upper left): LX, LY.
constexpr float LX = -0.5f, LY = -0.866f;
inline float litMix(float nx, float ny, float bias) {
  return clamp01(0.5f + 0.5f * (nx * LX + ny * LY) + bias);
}
inline Col litGold(float nx, float ny, float bias) {
  return mix(C8(118, 86, 34), C8(250, 226, 158), litMix(nx, ny, bias));
}
inline Col litSteel(float nx, float ny, float bias) {
  return mix(C8(96, 100, 108), C8(250, 251, 253), litMix(nx, ny, bias));
}

// 3-3 sunburst: per-0.5°-bin hash noise (built once at boot, double precision
// like the preview).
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

/* ---------- angles ---------- */

struct Angles {
  float h, m;
};
inline Angles angles(int hour, int minute) {
  return {((hour % 12) + minute / 60.0f) / 12.0f * TAU, minute / 60.0f * TAU};
}

/* ---------- backgrounds (per pixel, dithered into the row) ---------- */

// 3-1 Bauhaus: warm paper, radial.
inline Col bg_bauhaus(int x, int y) {
  const float dx = x + 0.5f - 120, dy = y + 0.5f - 120;
  float t = sqrtf(dx * dx + dy * dy) / 170.0f;
  if (t > 1) t = 1;
  return mix(C8(246, 242, 235), C8(228, 222, 211), t * t);
}

// 3-2 Station: dark case + white dial on black or the weather sky.
inline Col bg_station(int x, int y, const uint16_t *outer_row) {
  const float dx = x + 0.5f - 120, dy = y + 0.5f - 120;
  const float d = sqrtf(dx * dx + dy * dy);
  const float cOut = clamp01(119.5f - d + 0.5f);
  const Col oc = outer_row ? sky_col(outer_row, x) : C8(0, 0, 0);
  if (cOut <= 0) return oc;
  const float ty = clamp01((y - 2) / 236.0f);
  Col bez = mix(C8(84, 86, 90), C8(22, 23, 25), ty);
  const float lip = clamp01(1 - fabsf(d - 109.2f) / 1.2f);
  bez = mix(bez, mix(C8(170, 172, 176), C8(70, 72, 76), ty), lip);
  const float cIn = clamp01(108 - d + 0.5f);
  Col c = mix(bez, C8(250, 250, 248), cIn);
  c = mix(c, C8(214, 214, 212), cIn * smoothf(96, 108, d) * 0.5f);
  return cOut >= 1 ? c : mix(oc, c, cOut);
}

// 3-3 Dress: navy sunburst, gold chapter ring.
inline Col bg_dress(int x, int y) {
  const float dx = x + 0.5f - 120, dy = y + 0.5f - 120;
  const float d = sqrtf(dx * dx + dy * dy);
  const float d2 = dx * dx + dy * dy + 1e-6f;
  // l = 0.5 + 0.5*cos(2*(th - ta - PI/2)); via cos2θ/sin2θ identities (no atan2)
  const float c2 = (dx * dx - dy * dy) / d2, s2 = 2 * dx * dy / d2;
  const float l = 0.5f + 0.5f * (0.5f * c2 - 0.866025f * s2);  // φ = 2·ta + π = -π/3
  float b = 0.66f + 0.62f * l * l;
  const float th = atan2_fast(dy, dx);
  int bin = (int)floorf((th + PI) / TAU * 720);
  bin = clampi(bin, 0, 719);
  b += 0.07f * (g_hash720[bin] / 127.0f) * std::min(1.0f, d / 50.0f);
  b *= 1 - 0.28f * powf(clamp01((d - 70) / 100), 2);
  Col c = {16.0f * b, 37.0f * b, 86.0f * b};
  const float rc = clamp01(1 - fabsf(d - 113.5f) / 0.9f);
  if (rc > 0) c = mix(c, C8(200, 162, 88), rc * 0.85f);
  return c;
}

// 3-4 Field: matte black, railroad minute track.
inline Col field_dialAt(float d) { return mix(C8(25, 25, 24), C8(12, 12, 12), clamp01(d / 160.0f)); }
inline Col bg_field(int x, int y) {
  const float dx = x + 0.5f - 120, dy = y + 0.5f - 120;
  const float d = sqrtf(dx * dx + dy * dy);
  Col c = field_dialAt(d);
  const float r =
      std::max(clamp01(1 - fabsf(d - 105.5f) / 0.75f), clamp01(1 - fabsf(d - 113.5f) / 0.75f));
  return r > 0 ? mix(c, C8(236, 226, 196), r * 0.8f) : c;
}

inline float hairRing(float d, float r, float w) { return clamp01(1 - fabsf(d - r) / w); }
inline Col subdialBg(Col c, int x, int y, float sx, float sy) {
  const float dx = x + 0.5f - sx, dy = y + 0.5f - sy;
  const float d = sqrtf(dx * dx + dy * dy);
  constexpr float SR = 23;
  if (d > SR + 2.5f) return c;
  const float bev = clamp01(0.5f + 0.6f * dy / SR);
  const Col bv = mix(C8(70, 74, 80), C8(226, 228, 232), bev);
  Col cb = mix(c, bv, clamp01(SR + 1.8f - d + 0.5f));
  const int k = ((int)floorf(d / 1.6f)) & 1;
  const float g = k ? 1.08f : 0.97f;
  Col face = {34.0f * g, 38.0f * g, 44.0f * g};
  face = mix(face, C8(16, 18, 21), clamp01(1 - fabsf(d - SR + 0.3f) / 0.9f) * 0.8f);
  return mix(cb, face, clamp01(SR - d + 0.5f));
}

// 3-6 Chronograph: polished case, tachy ring, silver sunray dial, three sub-dials.
inline Col bg_chrono(int x, int y, const uint16_t *outer_row) {
  const float dx = x + 0.5f - 120, dy = y + 0.5f - 120;
  const float d = sqrtf(dx * dx + dy * dy);
  const float cOut = clamp01(119.5f - d + 0.5f);
  const Col oc = outer_row ? sky_col(outer_row, x) : C8(0, 0, 0);
  if (cOut <= 0) return oc;
  const float d2 = dx * dx + dy * dy + 1e-6f;
  // TL = atan2(LY, LX) = -2π/3: cosTL = -0.5, sinTL = -0.866
  const float cl = (-0.5f * dx - 0.866025f * dy) / d;  // cos(th - TL)
  Col cham = mix(C8(74, 78, 86), C8(246, 247, 250), clamp01(0.5f + 0.5f * cl));
  Col step = mix(C8(72, 76, 84), C8(214, 217, 222), clamp01(0.5f - 0.42f * cl));
  Col c = d > 116.5f ? cham : step;
  c = mix(c, C8(255, 255, 255), hairRing(d, 116.5f, 0.8f) * 0.7f);
  c = mix(c, C8(28, 31, 36), clamp01(113.5f - d + 0.5f));
  c = mix(c, C8(10, 11, 13), hairRing(d, 113.2f, 0.7f) * 0.6f);
  const float ty = clamp01(y / 240.0f);
  Col sv = mix(C8(234, 236, 238), C8(194, 198, 204), ty);
  // sb = 1 + 0.025*cos(2*(th - TL - PI/2)) via cos2θ/sin2θ (φ' = 2TL + π = -π/3)
  const float c2 = (dx * dx - dy * dy) / d2, s2 = 2 * dx * dy / d2;
  sv = scl(sv, 1 + 0.025f * (0.5f * c2 - 0.866025f * s2));
  c = mix(c, sv, clamp01(101.5f - d + 0.5f));
  c = mix(c, C8(46, 50, 56), std::max(hairRing(d, 101.2f, 0.6f), hairRing(d, 94.5f, 0.6f)) * 0.85f);
  c = subdialBg(c, x, y, 70, 120);
  c = subdialBg(c, x, y, 170, 120);
  c = subdialBg(c, x, y, 120, 170);
  return cOut >= 1 ? c : mix(oc, c, cOut);
}

inline Col silver_at(int y) { return mix(C8(234, 236, 238), C8(194, 198, 204), clamp01(y / 240.0f)); }

/* ---------- per-design marks (before text) and hands (after text) ---------- */

struct Angles;  // fwd

// marks: everything drawn before the text (ticks, batons, windows, sub-dial ticks,
// the 3-5 weather icon).
inline void marks_row(uint16_t *row, int y, int design, const Angles &a, const Ctx &ctx) {
  const Col ink = C8(26, 26, 28);
  switch (design) {
    case D_BAUHAUS: {
      for (int i = 0; i < 60; i++) {
        const float ang = i / 60.0f * TAU;
        if (i % 5)
          radial_row(row, y, ang, 104, 109, 1.0, C8(70, 68, 64), 230);
        else
          radial_row(row, y, ang, 92, 109, 2.6, ink, 256);
      }
      break;
    }
    case D_STATION: {
      const Col sink = C8(14, 14, 14);
      for (int i = 0; i < 60; i++) {
        const float ang = i / 60.0f * TAU;
        if (i % 5)
          radial_row(row, y, ang, 96, 104, 2.0, sink, 256);
        else
          radial_row(row, y, ang, 76, 104, 6.6, sink, 256);
      }
      break;
    }
    case D_DRESS: {
      const Col goldM = C8(200, 162, 88);
      for (int i = 0; i < 60; i++)
        if (i % 5) radial_row(row, y, i / 60.0f * TAU, 107, 110.5, 1.0, goldM, 191);
      auto faceted = [&](float ang, float l0, float l1, float w, float cx, float cy) {
        float barpts[8];
        bar(l0, l1, w, w, barpts);
        hand_row(row, y, ang, barpts, 4, C8(0, 0, 0), 128, cx, cy, 0.9f, 1.4f);
        const float s = sinf(ang), c = cosf(ang);
        float f1[8], f2[8];
        f1[0] = l0; f1[1] = -w / 2; f1[2] = l1; f1[3] = -w / 2; f1[4] = l1; f1[5] = 0; f1[6] = l0; f1[7] = 0;
        hand_row(row, y, ang, f1, 4, litGold(-c, -s, 0.06f), 256, cx, cy, 0, 0);
        f2[0] = l0; f2[1] = 0; f2[2] = l1; f2[3] = 0; f2[4] = l1; f2[5] = w / 2; f2[6] = l0; f2[7] = w / 2;
        hand_row(row, y, ang, f2, 4, litGold(c, s, -0.06f), 256, cx, cy, 0, 0);
      };
      for (int i = 0; i < 12; i++) {
        const float ang = i / 12.0f * TAU;
        if (i == 3) continue;  // date window
        if (i == 0) {
          faceted(ang, 82, 106, 4.4, 116.4, 120);
          faceted(ang, 82, 106, 4.4, 123.6, 120);
        } else {
          faceted(ang, 84, 106, 5.6, 120, 120);
        }
      }
      // date window at 3 (frame, cream, inner shade); the date text comes after
      static const float FRAME[8] = {195.4, 109.4, 224.6, 109.4, 224.6, 130.6, 195.4, 130.6};
      poly_row(row, y, FRAME, 4, goldM, 256);
      static const float CREAM[8] = {197, 111, 223, 111, 223, 129, 197, 129};
      poly_row(row, y, CREAM, 4, C8(244, 240, 228), 256);
      static const float SHADE[8] = {197, 111, 223, 111, 223, 112.4, 197, 112.4};
      poly_row(row, y, SHADE, 4, C8(0, 0, 0), 56);
      break;
    }
    case D_FIELD: {
      const Col cream = C8(236, 226, 196);
      for (int i = 1; i < 60; i++) {
        const float ang = i / 60.0f * TAU;
        if (i % 5)
          radial_row(row, y, ang, 105.5, 113.5, 1.2, cream, 217);
        else
          radial_row(row, y, ang, 103, 113.5, 2.8, cream, 256);
      }
      static const float TRI[6] = {115, -6.5, 115, 6.5, 101, 0};
      float pts[6];  // shape(0, ...): (l, w) -> (120 + w, 120 - l)
      for (int k = 0; k < 3; k++) {
        pts[2 * k] = 120 + TRI[2 * k + 1];
        pts[2 * k + 1] = 120 - TRI[2 * k];
      }
      poly_row(row, y, pts, 3, cream, 256);
      break;
    }
    case D_SKYDIAL: {
      const Col white = C8(255, 255, 255), edge = C8(8, 26, 56);
      for (int i = 0; i < 12; i++) {
        const float ang = i / 12.0f * TAU;
        const bool card = i % 3 == 0;
        float pts[8], grown[8];
        bar(card ? 97 : 102, 113, card ? 3.4 : 2.2, card ? 3.4 : 2.2, pts);
        grow(pts, 4, 1.0, grown);
        hand_row(row, y, ang, grown, 4, edge, 66);
        hand_row(row, y, ang, pts, 4, white, 256);
      }
      if (ctx.has_weather) {
        // weather icon at 9 (28 px), centred like the preview's complication group
        const int gx = ctx.icon_x;
        icons::blend_row(row, y, gx + 9 - 14, 121 - 14, ctx.cond, 0, ctx.icon_white);  // centre (icon_x + 9, 121)
      }
      break;
    }
    case D_CHRONO: {
      const Col white = C8(244, 245, 246), black = C8(22, 24, 28), trackC = C8(46, 50, 56);
      static const int TACHY[14] = {500, 400, 300, 250, 200, 180, 160, 140, 120, 110, 100, 90, 80, 70};
      auto tachyAng = [](int v) { return (3600.0f / v) / 60.0f * TAU; };
      for (int k = 0; k < 14; k++) onePx_row(row, y, tachyAng(TACHY[k]), 101.6, 104.2, white, 256);
      // minor hashes between the major tachy values (built once, as in the reference)
      static int tminor[64];
      static int tn{0};
      if (tn == 0) {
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
      }
      for (int k = 0; k < tn; k++) onePx_row(row, y, tachyAng(tminor[k]), 101.6, 103.2, C8(150, 154, 160), 256);
      static const float TRI[6] = {101.6, -3, 101.6, 3, 106.5, 0};
      float pts[6];
      for (int k = 0; k < 3; k++) {
        pts[2 * k] = 120 + TRI[2 * k + 1];
        pts[2 * k + 1] = 120 - TRI[2 * k];
      }
      poly_row(row, y, pts, 3, white, 256);
      for (int i = 0; i < 120; i++) {
        const float ang = i / 120.0f * TAU;
        if (i % 10 == 0)
          radial_row(row, y, ang, 94.5, 101.2, 1.6, black, 256);
        else if (i % 2 == 0)
          onePx_row(row, y, ang, 96.3, 101.2, trackC, 256);
        else
          onePx_row(row, y, ang, 98.6, 101.2, trackC, 191);
      }
      // applied faceted batons with a black lacquer insert
      for (int i = 1; i < 12; i++) {
        const float ang = i / 12.0f * TAU;
        const float s = sinf(ang), c = cosf(ang), w = 5.2;
        float barpts[8], f1[8], f2[8], insert[8];
        bar(79, 92.5, w, w, barpts);
        hand_row(row, y, ang, barpts, 4, C8(0, 0, 0), 77, 120, 120, 0.8, 1.3);
        f1[0] = 79; f1[1] = -w / 2; f1[2] = 92.5; f1[3] = -w / 2; f1[4] = 92.5; f1[5] = 0; f1[6] = 79; f1[7] = 0;
        hand_row(row, y, ang, f1, 4, litSteel(-c, -s, 0.05f), 256);
        f2[0] = 79; f2[1] = 0; f2[2] = 92.5; f2[3] = 0; f2[4] = 92.5; f2[5] = w / 2; f2[6] = 79; f2[7] = w / 2;
        hand_row(row, y, ang, f2, 4, litSteel(c, s, -0.05f), 256);
        bar(80.4, 91.1, 2.0, 2.0, insert);
        hand_row(row, y, ang, insert, 4, black, 256);
      }
      // sub-dial ticks (month 12, weekday 7, 24-hour 24)
      auto subTicks = [&](float sx, float sy, int n, float r0, float r1, int every) {
        for (int i = 0; i < n; i++) {
          const float ang = i / float(n) * TAU;
          if (every && i % every == 0)
            radial_row(row, y, ang, r0 - 1.5, r1, 1.5, white, 256, sx, sy);
          else
            onePx_row(row, y, ang, r0, r1, white, 217, sx, sy);
        }
      };
      subTicks(70, 120, 12, 19.8, 22.2, 0);
      for (int i = 0; i < 7; i++) onePx_row(row, y, i / 7.0f * TAU, 19.8, 22.2, white, 230, 170, 120);
      subTicks(120, 170, 24, 19.5, 22.2, 6);
      break;
    }
  }
  (void)a;
}

// hands: everything drawn after the text (sub-dial hands, main hands, caps).
inline void hands_row(uint16_t *row, int y, int design, const Angles &a, const Ctx &ctx) {
  switch (design) {
    case D_BAUHAUS: {
      static const float HP[8] = {-12, -2.5, 58, -1.9, 58, 1.9, -12, 2.5};
      static const float MP[8] = {-14, -2.0, 97, -1.35, 97, 1.35, -14, 2.0};
      hand_row(row, y, a.h, HP, 4, C8(26, 26, 28), 256);
      hand_row(row, y, a.m, MP, 4, C8(26, 26, 28), 256);
      disc_row(row, y, 120, 120, 4.2, C8(26, 26, 28), 256);
      disc_row(row, y, 120, 120, 2.4, C8(236, 96, 28), 256);
      break;
    }
    case D_STATION: {
      const Col ink = C8(14, 14, 14);
      static const float HP[8] = {-16, -4.7, 60, -4.1, 60, 4.1, -16, 4.7};
      static const float MP[8] = {-19, -3.7, 98, -3.0, 98, 3.0, -19, 3.7};
      hand_row(row, y, a.h, HP, 4, C8(0, 0, 0), 46, 120, 120, 1.5, 2.5);
      hand_row(row, y, a.m, MP, 4, C8(0, 0, 0), 46, 120, 120, 1.5, 2.5);
      hand_row(row, y, a.h, HP, 4, ink, 256);
      hand_row(row, y, a.m, MP, 4, ink, 256);
      disc_row(row, y, 120, 120, 5.5, ink, 256);
      disc_row(row, y, 120, 120, 1.6, C8(120, 120, 120), 256);
      break;
    }
    case D_DRESS: {
      const Col goldM = C8(200, 162, 88);
      auto dauphine = [&](float ang, float L, float w, float tail) {
        const float s = sinf(ang), c = cosf(ang);
        const float shd = 0.12f * L;
        float t1[6], t2[6];
        t1[0] = L; t1[1] = 0; t1[2] = shd; t1[3] = w; t1[4] = -tail; t1[5] = 0;
        hand_row(row, y, ang, t1, 3, C8(0, 0, 0), 115, 120, 120, 1.6, 2.4);
        hand_row(row, y, ang, t1, 3, litGold(c, s, -0.04f), 256, 120, 120, 0, 0);
        t2[0] = L; t2[1] = 0; t2[2] = -tail; t2[3] = 0; t2[4] = shd; t2[5] = -w;
        hand_row(row, y, ang, t2, 3, litGold(-c, -s, 0.04f), 256, 120, 120, 0, 0);
      };
      dauphine(a.h, 60, 5.2, 11);
      dauphine(a.m, 99, 4.4, 13);
      disc_row(row, y, 120, 120, 4.2, goldM, 256);
      disc_row(row, y, 120, 120, 1.6, C8(60, 44, 18), 256);
      break;
    }
    case D_FIELD: {
      const Col cream = C8(236, 226, 196), lume = C8(226, 218, 180), steel = C8(176, 176, 170),
                orange = C8(244, 112, 32);
      static const float HOUT[14] = {-15, -2.4, 4, -4.9, 44, -4.2, 58, 0, 44, 4.2, 4, 4.9, -15, 2.4};
      static const float HLUM[10] = {8, -3.5, 43, -3.0, 53, 0, 43, 3.0, 8, 3.5};
      static const float MOUT[14] = {-19, -2.1, 4, -4.0, 80, -3.3, 97, 0, 80, 3.3, 4, 4.0, -19, 2.1};
      static const float MLUM[10] = {9, -2.7, 79, -2.1, 91, 0, 79, 2.1, 9, 2.7};
      static const float MTIP[6] = {79.5, -2.08, 91, 0, 79.5, 2.08};
      (void)cream;
      hand_row(row, y, a.h, HOUT, 7, steel, 256);
      hand_row(row, y, a.h, HLUM, 5, lume, 256);
      hand_row(row, y, a.m, MOUT, 7, steel, 256);
      hand_row(row, y, a.m, MLUM, 5, lume, 256);
      hand_row(row, y, a.m, MTIP, 3, orange, 256);
      disc_row(row, y, 120, 120, 4.6, steel, 256);
      disc_row(row, y, 120, 120, 2.2, orange, 256);
      break;
    }
    case D_SKYDIAL: {
      const Col white = C8(255, 255, 255), edge = C8(8, 26, 56);
      auto haloHand = [&](float ang, const float *pts, int n) {
        float g1[10], g2[10];
        grow(pts, n, 2.0, g1);
        hand_row(row, y, ang, g1, n, edge, 51);
        grow(pts, n, 0.9, g2);
        hand_row(row, y, ang, g2, n, edge, 102);
        hand_row(row, y, ang, pts, n, white, 256);
      };
      static const float HP[10] = {-12, -2.9, 55, -2.3, 59, 0, 55, 2.3, -12, 2.9};
      static const float MP[10] = {-15, -2.3, 90, -1.75, 94, 0, 90, 1.75, -15, 2.3};
      haloHand(a.h, HP, 5);
      haloHand(a.m, MP, 5);
      disc_row(row, y, 120, 120, 5.6, edge, 77);
      disc_row(row, y, 120, 120, 4.2, white, 256);
      disc_row(row, y, 120, 120, 1.4, C8(90, 140, 210), 256);
      break;
    }
    case D_CHRONO: {
      const Col black = C8(22, 24, 28), white = C8(244, 245, 246), accent = C8(226, 78, 36);
      auto subHand = [&](float sx, float sy, float ang, float L) {
        float pts[10];
        pts[0] = -5; pts[1] = -1.0; pts[2] = L - 3; pts[3] = -0.75; pts[4] = L; pts[5] = 0; pts[6] = L - 3;
        pts[7] = 0.75; pts[8] = -5; pts[9] = 1.0;
        hand_row(row, y, ang, pts, 5, accent, 256, sx, sy, 0, 0);
        disc_row(row, y, sx, sy, 2.5, accent, 256);
        disc_row(row, y, sx, sy, 1.0, C8(60, 20, 10), 256);
      };
      subHand(70, 120, ctx.mon / 12.0f * TAU, 10);                       // month at 9
      subHand(170, 120, ((ctx.dow + 6) % 7) / 7.0f * TAU, 10);           // weekday at 3
      subHand(120, 170, (ctx.hour + ctx.minute / 60.0f) / 24.0f * TAU, 18);  // 24-hour at 6
      static const float HP[10] = {-14, -3.8, 70, -3.1, 76, 0, 70, 3.1, -14, 3.8};
      static const float MP[10] = {-16, -3.0, 92, -2.3, 99, 0, 92, 2.3, -16, 3.0};
      static const float HL[8] = {14, -1.6, 68, -1.3, 68, 1.3, 14, 1.6};
      static const float ML[8] = {16, -1.25, 90, -1.0, 90, 1.0, 16, 1.25};
      hand_row(row, y, a.h, HP, 5, C8(0, 0, 0), 77, 120, 120, 1.3, 2.1);
      hand_row(row, y, a.m, MP, 5, C8(0, 0, 0), 77, 120, 120, 1.3, 2.1);
      hand_row(row, y, a.h, HP, 5, black, 256);
      hand_row(row, y, a.h, HL, 4, white, 256);
      hand_row(row, y, a.m, MP, 5, black, 256);
      hand_row(row, y, a.m, ML, 4, white, 256);
      disc_row(row, y, 120, 120, 5.2, black, 256);
      disc_row(row, y, 120, 120, 3.0, C8(200, 204, 210), 256);
      disc_row(row, y, 120, 120, 1.5, accent, 256);
      break;
    }
  }
}

/* ---------- text preparation per design ---------- */

inline void prepare_texts(int design, Ctx &ctx, const Fonts &F, const uint16_t *skyrow120) {
  char buf[20];
  switch (design) {
    case D_BAUHAUS: {
      snprintf(buf, sizeof(buf), "%s %d", DAYS[ctx.dow], ctx.date);
      const Col paper = bg_bauhaus(120, 172);
      add_text(F.f11_500, buf, 120, 172, 'c', C8(112, 106, 98), paper);
      break;
    }
    case D_DRESS: {
      snprintf(buf, sizeof(buf), "%d", ctx.date);
      add_text(F.f13_500, buf, 210, 120.5f, 'c', C8(18, 30, 62), C8(244, 240, 228));
      break;
    }
    case D_FIELD: {
      for (int i = 1; i <= 12; i++) {
        const float ang = i / 12.0f * TAU;
        float r = (i == 12 ? 82 : 84);
        float x = 120 + r * sinf(ang), yy = 120 - r * cosf(ang);
        if (i >= 10 && i == 10) x += 2;
        snprintf(buf, sizeof(buf), "%d", i);
        add_text(F.f23_600, buf, x, yy, 'c', C8(236, 226, 196), field_dialAt(r));
      }
      break;
    }
    case D_SKYDIAL: {
      if (!ctx.has_weather) break;  // no complications without weather data
      // temperature string; centre the icon + temperature group at x=64 by the
      // temperature's ink width (faces.js: 22 + 4 + ink width): place it at
      // x=0, then move it (and set ctx.icon_x for the icon in marks_row)
      snprintf(buf, sizeof(buf), "%d°", (int)std::lround(ctx.temp));
      const Col bg = skyrow120 ? sky_col(skyrow120, 64) : C8(20, 40, 80);
      const int n0 = g_tel_n;
      add_text(F.f18_500, buf, 0, 120, 'l', C8(255, 255, 255), bg);
      const int tw = g_tel_n > n0 ? g_tel[n0].inkW : 0;
      ctx.icon_x = 64 - (22 + 4 + tw) / 2;
      if (tw) {
        g_tel[n0].x += ctx.icon_x + 26;
        g_tel[n0].sx += ctx.icon_x + 26;  // integer shift: lround(x - L) moves by the same amount
      }
      snprintf(buf, sizeof(buf), "%s %d", DAYS[ctx.dow], ctx.date);
      add_text(F.f18_500, buf, 176, 120, 'c', C8(255, 255, 255), bg);
      break;
    }
    case D_CHRONO: {
      const Col accent = C8(226, 78, 36), label = C8(168, 174, 182), subBg = C8(34, 38, 44);
      static const int TACHY[14] = {500, 400, 300, 250, 200, 180, 160, 140, 120, 110, 100, 90, 80, 70};
      for (int k = 0; k < 14; k++) {
        const float g = (3600.0f / TACHY[k]) / 60.0f * TAU;
        snprintf(buf, sizeof(buf), "%d", TACHY[k]);
        add_text(F.f8_600, buf, 120 + 108.2f * sinf(g), 120 - 108.2f * cosf(g), 'c', C8(226, 228, 232),
                 C8(28, 31, 36));
      }
      add_text(F.f18_700, "12", 120, 35, 'c', C8(22, 24, 28), silver_at(35));
      add_text(F.f8_500, "AUTOMATIC", 120, 66, 'c', C8(84, 88, 96), silver_at(66));
      // month at 9
      for (int i = 0; i < 12; i++) {
        const float ang = i / 12.0f * TAU;
        buf[0] = MON1[i];
        buf[1] = 0;
        add_text(F.f7_700, buf, 70 + 14.6f * sinf(ang), 120 - 14.6f * cosf(ang), 'c', i == ctx.mon ? accent : label,
                 subBg);
      }
      // weekday at 3 (Monday at the top)
      for (int i = 0; i < 7; i++) {
        const float ang = i / 7.0f * TAU;
        buf[0] = DOW1[i];
        buf[1] = 0;
        const int today = (ctx.dow + 6) % 7;
        add_text(F.f8_700, buf, 170 + 14.5f * sinf(ang), 120 - 14.5f * cosf(ang), 'c', i == today ? accent : label,
                 subBg);
      }
      // 24-hour at 6
      static const char *H24[4] = {"24", "6", "12", "18"};
      for (int k = 0; k < 4; k++) {
        const float g = (k * 6) / 24.0f * TAU;
        add_text(F.f7_600, H24[k], 120 + 12.5f * sinf(g), 170 - 12.5f * cosf(g), 'c', label, subBg);
      }
      break;
    }
  }
}

/* ---------- entry point ---------- */

// Render one strip (rows y0..y0+59) of a design and push it to the display.
// sky::begin()/sky::begin_fun() must have been called for this frame when the
// design uses the weather sky (3-5 always; 3-2/3-6 when around == 0 and there
// is weather data) — the sky rows are fetched per row from sky::render_row().
inline void render(esphome::display::Display &it, int y0, int design, Ctx &ctx, const Fonts &F) {
  static uint16_t row[W];
  static uint16_t skyrow[W];
  build_hash720();
  const Angles a = angles(ctx.hour, ctx.minute);
  const bool round = (design == D_STATION || design == D_CHRONO);
  const bool use_sky = design == D_SKYDIAL || (round && ctx.around == 0 && ctx.has_weather);
  // text preparation (one sky row gives the glyph background colour for 3-5)
  g_tel_n = 0;
  const uint16_t *sky120 = nullptr;
  if (design == D_SKYDIAL && ctx.has_weather) {
    sky::render_row(skyrow, 120);
    sky120 = skyrow;
  }
  prepare_texts(design, ctx, F, sky120);
  const uint16_t *outer = (round && ctx.around == 0 && ctx.has_weather) ? skyrow : nullptr;

  for (int y = y0; y < y0 + 60 && y < H; y++) {
    if (use_sky) sky::render_row(skyrow, y);
    if (design == D_SKYDIAL) {
      std::memcpy(row, skyrow, sizeof(row));  // the sky is the dial
    } else {
      for (int x = 0; x < W; x++) {
        Col c;
        switch (design) {
          case D_BAUHAUS: c = bg_bauhaus(x, y); break;
          case D_STATION: c = bg_station(x, y, outer); break;
          case D_DRESS: c = bg_dress(x, y); break;
          case D_FIELD: c = bg_field(x, y); break;
          default: c = bg_chrono(x, y, outer); break;
        }
        row[x] = dither565(c, x, y);
      }
    }
    marks_row(row, y, design, a, ctx);
    text_row(row, y);
    hands_row(row, y, design, a, ctx);
    it.draw_pixels_at(0, y, W, 1, (const uint8_t *)row, esphome::display::COLOR_BITNESS_565, true);
  }
}

}  // namespace impl

// Public entry (see impl::render for the contract).
inline void render(esphome::display::Display &it, int y0, int design, Ctx &ctx, const Fonts &F) {
  impl::render(it, y0, design, ctx, F);
}

}  // namespace analog