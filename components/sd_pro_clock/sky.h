// Weather sky + fun background renderers for the SD Pro clock.
//
// Port of the approved preview engine (previews/src/sky/engine.js): integer per-pixel
// maths in the shape of the planned C++ (ESP32-C2, 4 strips of 60 rows, RGB565 output).
// Rules kept from the reference:
//  - Inner pixel loops use only integer add/sub/shift/and/or/compare, one occasional
//    integer multiply, and table lookups.
//  - Float is used only per frame or per row (table generation, plane setup).
//  - Every pixel goes through a per-row palette of NL levels x 4 dither phases, which
//    already contains the Bayer 4x4 dither for this row (y&3).
//
// Flash tables (textures, sprites, star list) are generated from the preview JS by
// tools/gen_sky_tables.js into sky_tables.h, so the look stays the same.
//
// Row buffers hold RGB565 in the display's byte order: the uint16 value stored is the
// byte-swap of the usual RGB565 number, because the ST7789 buffer is written to the
// panel byte-for-byte (see MipiSpiBuffer::convert_color / draw_pixels_internal).
// Kernels copy palette entries straight into the row buffer; helpers swap on store.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "sky_tables.h"

namespace sky {

// Condition indices — shared with icons.h (icons_data.h) and the weather pages.
enum Cond {
  COND_SUNNY = 0,
  COND_CLEAR_NIGHT,
  COND_PARTLYCLOUDY,
  COND_CLOUDY,
  COND_FOG,
  COND_RAINY,
  COND_POURING,
  COND_SNOWY,
  COND_SNOWY_RAINY,
  COND_HAIL,
  COND_LIGHTNING,
  COND_LIGHTNING_RAINY,
  COND_WINDY,
  COND_EXCEPTIONAL,
  COND_COUNT
};

// Fun backgrounds (settings order; matches the previews' 2-1..2-8).
enum FunBg {
  FUN_AURORA = 0,
  FUN_SYNTHWAVE,
  FUN_STARFIELD,
  FUN_CANDY,
  FUN_PLASMA,
  FUN_LAVA,
  FUN_OCEAN,
  FUN_BOKEH,
  FUN_COUNT
};

namespace impl {

constexpr int W = 240, H = 240, STRIP = 60;
inline constexpr uint8_t BAYER4[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
constexpr bool DITHER = true;  // OPT.dither in the reference; always on

/* ---------- helpers (per frame / per row only) ---------- */

struct Col {
  float r, g, b;
};
constexpr Col hexc(uint32_t h) { return {float((h >> 16) & 255), float((h >> 8) & 255), float(h & 255)}; }
constexpr Col C_(uint32_t h) { return hexc(h); }
inline Col mix(Col a, Col b, float t) { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t}; }
inline Col scl(Col a, float f) { return {a.r * f, a.g * f, a.b * f}; }
inline float lum(Col c) { return 0.3f * c.r + 0.59f * c.g + 0.11f * c.b; }
inline Col sat(Col c, float s) {
  float l = lum(c);
  return mix({l, l, l}, c, s);
}
inline float clampf(float v, float a, float b) { return v < a ? a : v > b ? b : v; }
inline int clampi(int v, int a, int b) { return v < a ? a : v > b ? b : v; }
inline float smoothf(float e0, float e1, float x) {
  float t = clampf((x - e0) / (e1 - e0), 0, 1);
  return t * t * (3 - 2 * t);
}

// mulberry32 / integer hash, exactly as in the reference (bolt shapes, flake motion).
inline uint32_t imul32(uint32_t a, uint32_t b) { return a * b; }
struct Mulberry {
  uint32_t a;
  explicit Mulberry(uint32_t seed) : a(seed) {}
  float next() {
    a += 0x6D2B79F5u;
    uint32_t t = a;
    t = imul32(t ^ (t >> 15), 1u | t) ;
    t = (t + imul32(t ^ (t >> 7), 61u | t)) ^ t;
    return (float)(t ^ (t >> 14)) / 4294967296.0f;
  }
  int range(int n) { return (int)(next() * n); }
};
inline uint32_t ihash(uint32_t n) {
  n = (n ^ 61) ^ (n >> 16);
  n = imul32(n, 9);
  n ^= n >> 4;
  n = imul32(n, 0x27d4eb2d);
  n ^= n >> 15;
  return n;
}

// Exact results from cheap integer maths: sinf/expf of the time-driven arguments cost
// thousands of soft-float instructions (sinf's argument reduction for the large,
// ever-growing time arguments dominates), but the renderer only keeps integers
// computed from them. sinQ30/expNegQ30 give the value within a few dozen Q30 units;
// callers then check that the whole error interval rounds to one integer, which is
// then exactly what the sinf/expf expression would give, and otherwise fall back to
// sinf/expf (rare: when the value sits within ~1e-3 of a rounding boundary).

// sin(a) in Q30 within 20 units, for 1 <= |a| < 2^23; false otherwise (use sinf).
inline bool sinQ30(float a, int32_t &out) {
  uint32_t b;
  std::memcpy(&b, &a, sizeof(b));
  const int e = (int)((b >> 23) & 0xFF);
  if (e < 127 || e >= 150) return false;
  const uint32_t m = (b & 0x7FFFFFu) | 0x800000u;  // |a| = m * 2^-sh
  const int sh = 150 - e;                          // 1..23
  // turns = |a| / (2 pi): m * K / 2^(64 + sh), K = 2^64 / (2 pi); keep the fraction in Q32
  const uint64_t lo64 = (uint64_t)m * 0x9391054Au, hi64 = (uint64_t)m * 0x28BE60DBu;
  const uint32_t ph = (uint32_t)((hi64 + (lo64 >> 32)) >> sh);
  // sin(pi/2 u), u in Q30: odd degree-9 fit, max error 1.4e-8 (15 Q30 units)
  uint32_t u = ph & 0x3FFFFFFFu;
  if (ph & 0x40000000u) u = 0x40000000u - u;
  const int64_t uq = u, u2 = (uq * uq) >> 30;
  int64_t p = 162935;
  p = -5018883 + ((p * u2) >> 30);
  p = 85566353 + ((p * u2) >> 30);
  p = -693598269 + ((p * u2) >> 30);
  p = 1686629702 + ((p * u2) >> 30);
  int32_t s = (int32_t)((p * uq) >> 30);
  if ((ph >> 31) ^ (b >> 31)) s = -s;
  out = s;
  return true;
}
// lo <= sinf(a) <= hi (margin 2^-20: sinQ30's error, sinf's own < 1 ulp and the
// int -> float rounding), for callers that evaluate a monotonic float expression at
// both bounds. False when sinQ30 does not apply.
inline bool sinfBounds(float a, float &lo, float &hi) {
  int32_t s;
  if (!sinQ30(a, s)) return false;
  lo = (float)(s - 1024) * (1.0f / 1073741824.0f);
  hi = (float)(s + 1024) * (1.0f / 1073741824.0f);
  return true;
}
// lround(v / 2^30) for v > 0 when every value within m of v rounds the same, else -1.
inline long roundQ30(int64_t v, int64_t m) {
  const int64_t a = (v - m + (1 << 29)) >> 30;
  return a == ((v + m + (1 << 29)) >> 30) ? (long)a : -1;
}

// e^-q in Q30 for 0 <= q < 7 from an integer exp (e^(-n/16) table and a degree-4
// polynomial for the remaining < 1/16); within 70 Q30 units of the true value (and so
// of expf, < 1 ulp). Returns false (caller uses expf) for q outside [0, 7).
inline bool expNegQ30(float q, int32_t &v) {
  static const int32_t EXPN16[112] = {  // e^(-n/16), Q30
    1073741824, 1008687096, 947573834, 890163238, 836230973, 785566300, 737971244, 693259826,
    651257337, 611799650, 574732583, 539911296, 507199724, 476470046, 447602185, 420483340,
    395007542, 371075245, 348592932, 327472754, 307632183, 288993691, 271484449, 255036038,
    239584185, 225068513, 211432301, 198622266, 186588351, 175283534, 164663642, 154687176,
    145315154, 136510954, 128240173, 120470494, 113171556, 106314838, 99873547, 93822515,
    88138096, 82798079, 77781597, 73069048, 68642018, 64483209, 60576369, 56906232,
    53458458, 50219573, 47176923, 44318618, 41633489, 39111043, 36741425, 34515374,
    32424194, 30459711, 28614250, 26880601, 25251987, 23722047, 22284801, 20934633,
    19666268, 18474749, 17355420, 16303908, 15316105, 14388149, 13516415, 12697497,
    11928194, 11205501, 10526594, 9888820, 9289687, 8726853, 8198120, 7701421,
    7234816, 6796480, 6384702, 5997873, 5634480, 5293104, 4972411, 4671148,
    4388137, 4122274, 3872518, 3637894, 3417485, 3210430, 3015920, 2833194,
    2661540, 2500285, 2348801, 2206494, 2072809, 1947224, 1829248, 1718419,
    1614306, 1516500, 1424620, 1338306, 1257222, 1181051, 1109495, 1042274,
  };
  uint32_t b;
  std::memcpy(&b, &q, sizeof(b));
  const int e = (int)((b >> 23) & 0xFF);
  if ((b >> 31) || e >= 130) return false;
  const uint32_t m = (b & 0x7FFFFFu) | 0x800000u;
  uint32_t qf;  // q in Q24, truncated
  if (e == 0)
    qf = 0;
  else if (e >= 126)
    qf = m << (e - 126);
  else
    qf = 126 - e >= 32 ? 0 : m >> (126 - e);
  const uint32_t n = qf >> 20;
  if (n >= 112) return false;
  const int64_t ONE = 1 << 30, F = (int64_t)(qf & 0xFFFFFu) << 6;  // remainder, Q30
  int64_t p = ONE - F / 4;
  p = ONE - (uint32_t)((F * p) >> 30) / 3u;  // >= 0 and < 2^26: a 32-bit divide
  p = ONE - ((F * p) >> 30) / 2;
  p = ONE - ((F * p) >> 30);
  v = (int32_t)(((int64_t)EXPN16[n] * p) >> 30);
  return true;
}

// std::lround(scale * expf(-q)) for scale 1..256, from expNegQ30 when the whole
// interval it guarantees rounds to one integer (margin 2^-19 covers its error, expf's
// own and the rounding of scale * expf), else with expf itself.
inline long lroundExpNeg(int scale, float q) {
  int32_t v;
  if (expNegQ30(q, v)) {
    const int64_t a = ((int64_t)scale * (v - 2048) + (1 << 29)) >> 30;
    if (a == (((int64_t)scale * (v + 2048) + (1 << 29)) >> 30)) return (long)a;
  }
  return std::lround((float)scale * expf(-q));
}

/* ---------- RGB565 storage helpers ---------- */

// Palette/lookup values are plain RGB565 (r5<<11|g6<<5|b5); row buffers store the
// byte-swapped value so the panel sees big-endian bytes.
inline uint16_t swap565(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }
inline uint16_t get565(const uint16_t *row, int x) { return swap565(row[x]); }

// Alpha-blend one pixel of the strip row (a: 0..256), as in the reference blend().
inline void blend(uint16_t *row, int x, int y, uint8_t r, uint8_t g, uint8_t b, int a) {
  if (a <= 0 || x < 0 || x >= W) return;
  (void)y;
  uint16_t c = get565(row, x);
  int cr = (c >> 11) & 31, cg = (c >> 5) & 63, cb = c & 31;
  if (a > 256) a = 256;
  cr += (((r >> 3) - cr) * a + 128) >> 8;
  cg += (((g >> 2) - cg) * a + 128) >> 8;
  cb += (((b >> 3) - cb) * a + 128) >> 8;
  row[x] = swap565((uint16_t)((cr << 11) | (cg << 5) | cb));
}

/* ---------- per-row palette ---------- */

constexpr int MAXL = 32;
struct LevelSet {
  int n;
  int16_t R[MAXL], G[MAXL], B[MAXL], A[MAXL], Hw[MAXL];
  uint8_t M[MAXL];
};
extern LevelSet LV_A, LV_B;
extern int16_t SKYR[H], SKYG[H], SKYB[H], HAZE[H], ROWA[H];
struct FrameHaze {
  uint8_t hc[3];  // haze colour
  int fla;        // flash amount (0..256)
  uint8_t fc[3];  // flash colour
};
extern FrameHaze FR;
extern uint16_t PAL[MAXL * 4];  // levels x 4 dither phases, byte-swapped RGB565

inline void setLevel(LevelSet &L, int k, Col col, float alpha, float hazeW, int mode) {
  L.R[k] = (int16_t)std::lround(col.r);
  L.G[k] = (int16_t)std::lround(col.g);
  L.B[k] = (int16_t)std::lround(col.b);
  L.A[k] = (int16_t)std::lround(alpha * 256);
  L.Hw[k] = (int16_t)std::lround((hazeW ? hazeW : 0.0f) * 256);
  L.M[k] = (uint8_t)(mode ? mode : 0);
}

// rowPal's level colours before the dither depend only on L, FR and the row's
// SKYR/G/B, HAZE and ROWA; a row whose inputs equal the previous row's reuses them
// (PCR/PCG/PCB). begin()/begin_fun() and the kernels that change a LevelSet between
// rows (aurora, synthwave) reset g_pc_L.
extern const LevelSet *g_pc_L;
extern int16_t g_pc_in[5], PCR[MAXL], PCG[MAXL], PCB[MAXL];

inline void rowPal(int y, const LevelSet &L) {
  const int sr = SKYR[y], sg = SKYG[y], sb = SKYB[y], hz = HAZE[y], ra = ROWA[y];
  const int bo = (y & 3) << 2;
  if (&L != g_pc_L || sr != g_pc_in[0] || sg != g_pc_in[1] || sb != g_pc_in[2] || hz != g_pc_in[3] || ra != g_pc_in[4]) {
    g_pc_L = &L;
    g_pc_in[0] = (int16_t)sr;
    g_pc_in[1] = (int16_t)sg;
    g_pc_in[2] = (int16_t)sb;
    g_pc_in[3] = (int16_t)hz;
    g_pc_in[4] = (int16_t)ra;
    const int hr = FR.hc[0], hg = FR.hc[1], hb = FR.hc[2], fla = FR.fla;
    const int fr = FR.fc[0], fg = FR.fc[1], fb = FR.fc[2];
    for (int k = 0; k < L.n; k++) {
      int tr = L.R[k], tg = L.G[k], tb = L.B[k];
      const int hw = (hz * L.Hw[k]) >> 8;
      if (hw) {
        tr += ((hr - tr) * hw) >> 8;
        tg += ((hg - tg) * hw) >> 8;
        tb += ((hb - tb) * hw) >> 8;
      }
      int a = L.A[k] + ra;
      a = a < 0 ? 0 : a > 256 ? 256 : a;
      int r, g, b;
      if (L.M[k] == 0) {
        r = sr + (((tr - sr) * a) >> 8);
        g = sg + (((tg - sg) * a) >> 8);
        b = sb + (((tb - sb) * a) >> 8);
      } else {
        r = sr + ((tr * a) >> 8);
        g = sg + ((tg * a) >> 8);
        b = sb + ((tb * a) >> 8);
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
      }
      if (fla) {
        r += ((fr - r) * fla) >> 8;
        g += ((fg - g) * fla) >> 8;
        b += ((fb - b) * fla) >> 8;
      }
      PCR[k] = (int16_t)r;
      PCG[k] = (int16_t)g;
      PCB[k] = (int16_t)b;
    }
  }
  int dr[4], dg[4];  // this row's dither offsets per phase
  for (int p = 0; p < 4; p++) {
    const int t = DITHER ? BAYER4[bo + p] : 8;
    dr[p] = t >> 1;
    dg[p] = t >> 2;
  }
  for (int k = 0; k < L.n; k++) {
    const int r = PCR[k], g = PCG[k], b = PCB[k], o = k << 2;
    for (int p = 0; p < 4; p++) {
      int r5 = (r + dr[p]) >> 3, g6 = (g + dg[p]) >> 2, b5 = (b + dr[p]) >> 3;
      if (r5 > 31) r5 = 31;
      if (g6 > 63) g6 = 63;
      if (b5 > 31) b5 = 31;
      PAL[o | p] = swap565((uint16_t)((r5 << 11) | (g6 << 5) | b5));
    }
  }
}

template <typename F> inline void setSkyRows(F fn) {
  for (int y = 0; y < H; y++) {
    Col c = fn(float(y) / (H - 1), y);
    SKYR[y] = (int16_t)clampi(std::lround(c.r), 0, 255);
    SKYG[y] = (int16_t)clampi(std::lround(c.g), 0, 255);
    SKYB[y] = (int16_t)clampi(std::lround(c.b), 0, 255);
  }
}
template <typename F> inline void setRows(int16_t *arr, F fn) {
  for (int y = 0; y < H; y++) arr[y] = (int16_t)std::lround(fn(float(y) / (H - 1), y));
}

constexpr int MAX_BOLT_SEGS = 256;
struct BoltSeg {
  int16_t xa, ya, xb, yb;
  uint16_t alpha;  // 0..256
};

// Per-background scratch. Only one background is active at a time, so the members
// share one union (the largest member decides the footprint: 4 KB). The weather sky
// uses it too (sky member; bolt, rebuilt on every lightning flash frame, which uses
// no other member); a change of background is a static-key change, so every setup
// rebuilds its part of the union when it becomes active.
union FunScratch {
  struct {
    uint32_t COLW[240];      // per column: edge height | ray << 8 | ridge << 16
    uint8_t AURH[240][3];    // per row hue (RGB888)
    float wt[17];            // per level: white mix weight max(0, k/16 - 0.7) * 1.4
  } aurora;
  struct {
    uint8_t gl[2048];        // sun disc + bloom -> level
    uint8_t gl2[2048];       // same, band gaps show the brightest glow level
  } synth;
  struct {
    uint8_t GXB[6 * 240];    // per blob per column gaussian
    uint32_t ACC[240];       // per column accumulator
    float cy[6], sg[6];
    int16_t xa[6], xb[6];    // per blob: columns [xa, xb) where GXB can be non-zero
    int16_t ya[6], yb[6];    // per blob: rows ya..yb where the row gaussian can reach 3
  } lava;
  struct {
    uint8_t ROWI[240];       // combined disc index per column
  } bokeh;
  struct {
    uint16_t PALF[1024];     // candy/plasma frame palette: [y-phase][level][x-phase]
  } pal;
  struct {
    float hzp[240];          // exceptional: 0.7 * t^2.2 per row (HAZE factor)
    int16_t fy[110], ix[110];  // snow/hail: flake head row and column of this frame
  } sky;
  struct {
    BoltSeg seg[MAX_BOLT_SEGS];  // lightning: this flash frame's bolt
  } bolt;
};
inline FunScratch g_fun;

/* ---------- glow: distance-squared -> level table (RAM 2 KB, rebuilt when the static key changes) ---------- */

extern uint8_t GL[2048];
extern int32_t MJ[4], DB[4];

inline void rowMJ(int y, int k) {
  const int bo = (y & 3) << 2;
  for (int p = 0; p < 4; p++) MJ[p] = 256 + (DITHER ? BAYER4[bo + p] : 8) * k;
}
inline void rowDB(int y, int k) {
  const int bo = (y & 3) << 2;
  for (int p = 0; p < 4; p++) DB[p] = (DITHER ? BAYER4[bo + p] : 8) * k;
}

// Glow profile functions (the reference's closures).
enum GlowFn { GLOW_SUN, GLOW_MOON, GLOW_OCEAN };
struct SkyKeyOut {
  Col z, h, hb, glow, lit, sh, sun;
  float gs, gr;
  float stars;
};
extern SkyKeyOut gK;  // current keyframe, used by the glow fn

inline float glowFnR(float r) {
  const SkyKeyOut &K = gK;  // current keyframe
  return K.gs * (0.6f * expf(-(r * r) / (K.gr * K.gr)) + 0.4f * expf(-r / (K.gr * 0.3f)));
}
inline float glowFnMoon(float r) { return 0.36f * expf(-(r * r) / 900.0f) + 0.22f * expf(-r / 22.0f); }
inline float glowFnOcean(float r) {
  if (r < 12.5f) return 1.0f;
  if (r < 13.5f) return 0.93f;
  return 0.62f * expf(-(r - 13.0f) / 16.0f) + 0.3f * expf(-(r - 13.0f) / 70.0f);
}

// fn(r) -> 0..1; jk = jitter strength used by the kernel.
// The sun and moon glows are ca e^(-r^2 / b) + cc e^(-r / d) (an el change rebuilds the
// sun's table): their level comes from expNegQ30 when the whole error interval (margin
// 2^-16 of full scale, far above expNegQ30's error and that of the float function)
// rounds to one level, else from the float function (as lroundExpNeg does).
inline void buildGL(int shift, int NG, int base, GlowFn fn, int jk) {
  const float m = 1.0f + 7.5f * (jk ? jk : 0) / 256.0f;
  const bool sun = fn == GLOW_SUN;
  const float ib = sun ? 1 / (gK.gr * gK.gr) : 1 / 900.0f, id = sun ? 1 / (gK.gr * 0.3f) : 1 / 22.0f;
  const float sc = (NG - 1) * 16777216.0f;  // coefficients in levels, Q24
  const int64_t ca = (int64_t)((sun ? gK.gs * 0.6f : 0.36f) * sc), cc = (int64_t)((sun ? gK.gs * 0.4f : 0.22f) * sc);
  const int64_t M = (int64_t)(NG - 1) << 14, E7 = 979126;  // margin; e^-7 in Q30, rounded up (bound for q >= 7)
  for (int i = 0; i < 2048; i++) {
    const float r2 = ((i << shift) + (1 << shift) / 2) / m, r = sqrtf(r2);
    int lv = -1;
    if (fn != GLOW_OCEAN) {
      int32_t e1, e2;
      const bool k1 = expNegQ30(r2 * ib, e1), k2 = expNegQ30(r * id, e2);
      const int64_t lo = ((ca * (k1 ? e1 : 0) + cc * (k2 ? e2 : 0)) >> 24) - M + (1 << 29);
      const int64_t hi = ((ca * (k1 ? e1 : E7) + cc * (k2 ? e2 : E7)) >> 24) + M + (1 << 29);
      if ((lo >> 30) == (hi >> 30)) lv = clampi((int)(lo >> 30), 0, NG - 1);
    }
    if (lv < 0) {
      float f;
      if (fn == GLOW_SUN) f = glowFnR(r);
      else if (fn == GLOW_MOON) f = glowFnMoon(r);
      else f = glowFnOcean(r);
      f = clampf(f, 0, 1);
      lv = clampi((int)floorf(f * (NG - 1) + 0.5f), 0, NG - 1);
    }
    GL[i] = (uint8_t)((base + lv) << 2);
  }
}

/* ---------- perspective cloud plane (per-row setup, integer per pixel) ---------- */

// The reference's maths in integers (32-bit hardware divide; yh, oy whole numbers):
// K12 = K in Q12, truncated (so K12 / dist >> 12 = floor(K / dist)), A22 = s0 * yh in
// Q22 (s = A22 / dist), ox in Q22, the shear in Q30. Rounding is floor(x + 1/2), the
// reference's Math.round.
struct Plane {
  int tw, th, yh, oy;
  uint32_t K12, A22;
  int32_t ox22, sh30;
};
extern int PR_ROW, PR_U, PR_DU;

inline void planeRow(const Plane &P, int y) {
  const uint32_t dist = (uint32_t)(P.yh - y);
  const int v = (int)(P.K12 / dist >> 12) + P.oy;
  PR_ROW = (((v % P.th) + P.th) % P.th) * P.tw;
  const uint32_t s = P.A22 / dist, s120 = 120 * s + 120 * (P.A22 % dist) / dist;  // s, 120 s in Q22
  PR_U = (int)((P.ox22 - (int64_t)s120 + (((int64_t)P.sh30 * y) >> 8) + (1 << 13)) >> 14);
  PR_DU = (int)((s + (1 << 13)) >> 14);
}

/* ---------- sprites ---------- */

extern uint32_t g_tms;  // frame time base (ms)

// Star list is in flash (sky_STX/STY/STM/STP; per row: sky_STROW/STLIST). Twinkle +
// extinction as in the reference; vis(x,y) 0..256 optional cloud/horizon filter,
// filter global 0..256.
static_assert(sizeof(sky_STX) == sky_NSTAR && sizeof(sky_STY) == sky_NSTAR && sky_NSTAR <= 256 &&
                  sizeof(sky_STROW) / sizeof(sky_STROW[0]) == H + 1,
              "star tables: sky_STLIST holds uint8 indices < sky_NSTAR, sky_STROW one start per row + 1");
typedef int (*VisFn)(int x, int y);

inline void stampStarsRow(uint16_t *row, int y, int vis, VisFn filter) {
  const uint32_t tms = g_tms;
  for (int k = sky_STROW[y]; k < sky_STROW[y + 1]; k++) {  // the stars on rows y-1..y+1
    const int i = sky_STLIST[k];
    const int sy = sky_STY[i];
    // main pixel plus, for bright stars, the four cross arms (rows y-1..y+1)
    if (sy != y && !(sky_STM[i] > 190 && (sy == y - 1 || sy == y + 1))) continue;
    const int x = sky_STX[i];
    const int ph = (sky_STP[i] + ((tms * (24 + (i & 31))) >> 10)) & 255;
    int a = (sky_STM[i] * (176 + ((sky_SIN[ph] * 80) >> 7))) >> 8;
    a = (a * vis) >> 8;
    a = (a * (256 - ((sy * sy) >> 8))) >> 8;  // horizon extinction (uses the star's own row)
    if (filter) a = (a * filter(x, sy)) >> 8;
    if (a < 8) continue;
    const int tint = i % 5;
    const int r = tint == 0 ? 200 : 236, b = tint == 1 ? 205 : 255;
    if (sy == y) {
      blend(row, x, y, (uint8_t)r, 232, (uint8_t)b, (uint8_t)a);
      if (sky_STM[i] > 190) {
        const int a2 = a >> 2;
        blend(row, x - 1, y, (uint8_t)r, 232, (uint8_t)b, (uint8_t)a2);
        blend(row, x + 1, y, (uint8_t)r, 232, (uint8_t)b, (uint8_t)a2);
      }
    } else {
      // cross arm of a bright star one row up/down
      if (sky_STM[i] > 190) {
        const int a2 = a >> 2;
        blend(row, x, y, (uint8_t)r, 232, (uint8_t)b, (uint8_t)a2);
      }
    }
  }
}

struct SunState {
  bool up{false};
  int x{0}, y{0};
  Col col{255, 255, 255};
  int alpha{256};
  VisFn vis{nullptr};
};
inline SunState g_sun{};
struct MoonState {
  bool up{false};
  int x{0}, y{0};
  Col col{255, 246, 225};
  int alpha{256};
};
inline MoonState g_moon{};

inline void stampSunRow(uint16_t *row, int y) {
  if (!g_sun.up) return;
  const int j = y - (g_sun.y - 15);
  if (j < 0 || j >= 31) return;
  const int x0 = g_sun.x - 15;
  for (int i = 0; i < 31; i++) {
    const int a = sky_SUNA[j * 31 + i];
    if (!a) continue;
    const int v = g_sun.vis ? g_sun.vis(x0 + i, y) : 256;
    if (v) blend(row, x0 + i, y, (uint8_t)g_sun.col.r, (uint8_t)g_sun.col.g, (uint8_t)g_sun.col.b,
                 (uint8_t)((a * g_sun.alpha * v) >> 16));
  }
}

inline void stampMoonRow(uint16_t *row, int y) {
  if (!g_moon.up) return;
  const int j = y - (g_moon.y - 9);
  if (j < 0 || j >= 19) return;
  for (int i = 0; i < 19; i++) {
    const int a = sky_MOONA[j * 19 + i];
    if (!a) continue;
    const int l = sky_MOONL[j * 19 + i];
    blend(row, g_moon.x - 9 + i, y, (uint8_t)((int)(g_moon.col.r * l) >> 8), (uint8_t)((int)(g_moon.col.g * l) >> 8),
          (uint8_t)((int)(g_moon.col.b * l) >> 8), (uint8_t)((a * g_moon.alpha) >> 8));
  }
}

// Lightning: deterministic schedule + bolt, as in the reference.
struct FlashState {
  bool on{false};
  float amt{0};
  uint32_t seed{0};
};
inline FlashState flashState(uint32_t tms, uint32_t frameMs, int seed) {
  const uint32_t WIN = 2700, w = tms / WIN;
  const uint32_t h = ihash(w * 31 + seed);
  FlashState fs;
  if ((h & 3) == 0) return fs;
  const uint32_t start = w * WIN + 300 + (h >> 8) % 1700;
  const float dur = std::max(420.0f, frameMs * 1.6f);
  const float age = (float)(int32_t)(tms - start);
  if (age < 0 || age > dur) return fs;
  fs.on = true;
  fs.amt = age < dur * 0.45f ? 1.0f : 0.45f;
  fs.seed = h;
  return fs;
}

// Bolt segments (precomputed per flash frame into g_fun.bolt), then stamped per row.
extern int g_bolt_n;

inline void makeBolt(int seed) {
  Mulberry R((uint32_t)seed);
  BoltSeg *segs = g_fun.bolt.seg;
  g_bolt_n = 0;
  // The reference's walk() recurses depth-first and interleaves the child's random
  // draws with the parent's loop; reproduce that with an explicit stack so the RNG
  // sequence (and therefore the bolt shape) matches the preview.
  struct Walk {
    int x, y, i, n;
    float dirn, alpha;
    int depth;
    bool done;
  };
  Walk stack[16];
  int sp = 0;
  {
    const int x0 = 70 + R.range(100);          // argument order matters: x first, dir second
    const float dir0 = (R.next() - 0.5f) * 0.8f;
    stack[sp++] = {x0, -2, 0, 40, dir0, 1.0f, 0, false};
  }
  while (sp > 0) {
    Walk &w = stack[sp - 1];
    if (w.i >= w.n || w.y >= 236) {
      w.done = true;
      sp--;
      continue;
    }
    const int nx = (int)std::lround(w.x + (R.next() - 0.5f) * 16.0f + w.dirn * 3.0f);
    const int ny = (int)std::lround(w.y + 7.0f + R.next() * 9.0f);
    if (g_bolt_n < MAX_BOLT_SEGS)
      segs[g_bolt_n++] = {(int16_t)w.x, (int16_t)w.y, (int16_t)nx, (int16_t)ny,
                          (uint16_t)std::lround(256.0f * w.alpha)};
    w.x = nx;
    w.y = ny;
    w.i++;
    if (w.depth < 2 && R.next() < 0.22f && sp < 16) {
      const int cn = 3 + R.range(4);            // child args in reference order: n, then dir
      const float cd = R.next() < 0.5f ? -2.0f : 2.0f;
      stack[sp++] = {nx, ny, 0, cn, cd, w.alpha * 0.6f, w.depth + 1, false};
    }
  }
}

// Bresenham line stamping three pixels wide (bolt core + halo), per row.
inline void stampBoltRow(uint16_t *row, int y, float amt) {
  for (int s = 0; s < g_bolt_n; s++) {
    const BoltSeg &sg = g_fun.bolt.seg[s];
    // iterate the segment's pixels on row y
    int xa = sg.xa, ya = sg.ya;
    const int xb = sg.xb, yb = sg.yb;
    if (y < std::min(ya, yb) || y > std::max(ya, yb)) continue;
    const int a = (int)std::lround(sg.alpha * amt);
    if (a <= 0) continue;
    const int dx = std::abs(xb - xa), dy = -std::abs(yb - ya);
    const int sx = xa < xb ? 1 : -1, sy = ya < yb ? 1 : -1;
    int e = dx + dy;
    for (;;) {
      if (ya == y) {
        blend(row, xa, y, 246, 242, 255, a);
        blend(row, xa - 1, y, 190, 175, 255, a >> 1);
        blend(row, xa + 1, y, 190, 175, 255, a >> 1);
      }
      if (xa == xb && ya == yb) break;
      const int e2 = 2 * e;
      if (e2 >= dy) {
        e += dy;
        xa += sx;
      }
      if (e2 <= dx) {
        e += dx;
        ya += sy;
      }
    }
  }
}

// Snow flakes / hail pellets: the reference's makeFlakes (flash tables sky_FLAKES /
// sky_PELLETS, sizes sky_FLAKES_S / sky_PELLETS_S) + motion.
constexpr int MAX_PELLETS = 70;
// The tables must cover the counts setupSky gives (110 or 40 flakes, MAX_PELLETS
// pellets) and fit the per-frame fy/ix arrays, or prepSnow/stampSnowRow go out of bounds.
static_assert(sizeof(sky_FLAKES) / sizeof(sky_FLAKES[0]) == 110 && sizeof(sky_FLAKES_S) == 110, "flake tables");
static_assert(sizeof(sky_PELLETS) / sizeof(sky_PELLETS[0]) == MAX_PELLETS && sizeof(sky_PELLETS_S) == MAX_PELLETS,
              "pellet tables");
static_assert(sizeof(g_fun.sky.fy) == 110 * sizeof(int16_t) && sizeof(g_fun.sky.ix) == sizeof(g_fun.sky.fy),
              "fy/ix hold one entry per flake (pellets: MAX_PELLETS <= 110)");

struct SnowSpec {
  int n{0};
  Col col{255, 255, 255};
  bool pellets{false};
};
extern SnowSpec g_snow;

// Flake positions of this frame (they move with time only), computed once per frame
// by setupSky instead of per flake per row: head row fy, and column ix for the flakes
// that touch a row 0..239 (the only ones stampSnowRow draws). The time terms are
// reduced to their period in double (a float of millis() loses the motion within days).
inline void prepSnow() {
  const uint32_t tms = g_tms;
  const double ts = tms / 1000.0;
  const int n = g_snow.pellets ? MAX_PELLETS : g_snow.n;
  int16_t *fys = g_fun.sky.fy, *ixs = g_fun.sky.ix;
  float drift[4];  // tms * 0.004 * s mod 240, per flake size s
  for (int s = 1; s <= 3; s++) drift[s] = (float)fmod(tms * 0.004 * s, 240.0);
  for (int i = 0; i < n; i++) {
    int fy;
    if (g_snow.pellets) {
      const float *f = sky_PELLETS[i];  // x, y, v
      const double v = 380 + f[2] * 6.0;
      fy = (int)std::lround(fmod(f[1] + v * ts, 280.0)) - 20;
      fys[i] = (int16_t)fy;
      if (fy < 0 || fy > 241) continue;  // rows y..y+2 for y in 0..239
      float fx = fmodf(f[0] - fy * 0.12f, 240.0f);
      if (fx < 0) fx += 240;
      ixs[i] = (int16_t)std::lround(fx);
    } else {
      const float *f = sky_FLAKES[i];  // x, y, v, amp, w, ph
      fy = (int)std::lround(fmod(f[1] + f[2] * ts, 280.0)) - 20;
      fys[i] = (int16_t)fy;
      if (fy < -1 || fy > 240) continue;  // rows y-1..y+1 for y in 0..239
      // column from sinfBounds: fx is monotonic in the sine (amp > 0) between wraps, so
      // equal rounding at both bounds, away from the wrap at 0/240, is sinf's result
      const float dr = drift[sky_FLAKES_S[i]];
      auto fxOf = [&](float sn, float &pre) {
        pre = f[0] + f[3] * sn - dr;
        const float fx = fmodf(pre, 240.0f);
        return fmodf(fx + 240.0f, 240.0f);
      };
      const float a = (float)fmod(tms * (double)f[4] + f[5], 2 * M_PI);
      float sl, sh, pl, ph;
      long ix = -1;
      if (sinfBounds(a, sl, sh)) {
        const float fl = fxOf(sl, pl), fh = fxOf(sh, ph);
        if (ph - pl < 0.5f && fl >= 1 && fl <= 239 && fh >= 1 && fh <= 239 && std::lround(fl) == std::lround(fh))
          ix = std::lround(fl);
      }
      if (ix < 0) ix = std::lround(fxOf(sinf(a), pl));
      ixs[i] = (int16_t)ix;
    }
  }
}

// Flake patterns from the reference: s1 = 1 px; s2 = 2x2; s3 = 3x3 with soft edges.
// For row y, a flake contributes every pattern pixel whose row equals y.
inline void stampSnowRow(uint16_t *row, int y) {
  if (g_snow.n <= 0) return;
  const int n = g_snow.pellets ? MAX_PELLETS : g_snow.n;
  const uint8_t *sz = g_snow.pellets ? sky_PELLETS_S : sky_FLAKES_S;
  const int16_t *fys = g_fun.sky.fy, *ixs = g_fun.sky.ix;
  const Col c = g_snow.col;
  const uint8_t cr = (uint8_t)clampi((int)c.r, 0, 255), cg = (uint8_t)clampi((int)c.g, 0, 255),
                cb = (uint8_t)clampi((int)c.b, 0, 255);
  static const int16_t P1[1][3] = {{0, 0, 150}};
  static const int16_t P2[4][3] = {{0, 0, 220}, {1, 0, 150}, {0, 1, 150}, {1, 1, 90}};
  static const int16_t P3[9][3] = {{0, 0, 245}, {-1, 0, 160}, {1, 0, 160}, {0, -1, 160}, {0, 1, 160},
                                  {-1, -1, 70}, {1, -1, 70}, {-1, 1, 70}, {1, 1, 70}};
  for (int i = 0; i < n; i++) {
    const int s = sz[i];
    const int fy = fys[i];
    if (g_snow.pellets) {
      if (fy < y || fy > y + 2) continue;  // pattern rows are y..y-2 below the head
      const int ix = ixs[i];
      // head + trail upward
      static const int16_t PH[3][3] = {{0, 0, 250}, {0, -1, 150}, {0, -2, 70}};
      static const int16_t PH2[2][3] = {{1, 0, 200}, {1, -1, 90}};
      for (int k = 0; k < 3; k++)
        if (fy + PH[k][1] == y) blend(row, ix + PH[k][0], y, cr, cg, cb, (uint8_t)PH[k][2]);
      if (s > 1)
        for (int k = 0; k < 2; k++)
          if (fy + PH2[k][1] == y) blend(row, ix + PH2[k][0], y, cr, cg, cb, (uint8_t)PH2[k][2]);
    } else {
      if (fy < y - 1 || fy > y + 1) continue;
      const int ix = ixs[i];
      const int16_t (*pat)[3] = s == 1 ? P1 : s == 2 ? P2 : P3;
      const int np = s == 1 ? 1 : s == 2 ? 4 : 9;
      for (int k = 0; k < np; k++)
        if (fy + pat[k][1] == y) blend(row, ix + pat[k][0], y, cr, cg, cb, (uint8_t)pat[k][2]);
    }
  }
}

// Starfield parallax stars + planet (the starfield background's own sprite).
inline float g_plx_off[3];  // per layer: tms * speed / 1000 mod 256 (setupStarfield)
inline void stampParallaxRow(uint16_t *row, int y) {
  const uint32_t tms = g_tms;
  static const int LAYER_A[3] = {150, 210, 256};
  for (int k = sky_STROW[y]; k < sky_STROW[y + 1]; k++) {  // the stars on rows y-1..y+1
    const int i = sky_STLIST[k];
    const int layer = i % 3;
    const int sy = sky_STY[i];
    const bool arms = layer == 2 && sky_STM[i] > 150;
    if (sy != y && !(arms && (sy == y - 1 || sy == y + 1))) continue;
    int x = (int)std::lround(fmodf((float)sky_STX[i] - g_plx_off[layer], 256.0f));
    x = ((x % 256) + 256) % 256;
    if (x >= 240) continue;
    const int ph = (sky_STP[i] + ((tms * (20 + (i & 31))) >> 10)) & 255;
    int a = (sky_STM[i] * (170 + ((sky_SIN[ph] * 86) >> 7))) >> 8;
    a = (a * LAYER_A[layer]) >> 8;
    const int r = i % 4 == 0 ? 200 : 240, bl = i % 7 == 1 ? 200 : 255;
    if (sy == y) {
      blend(row, x, y, (uint8_t)r, 236, (uint8_t)bl, (uint8_t)a);
      if (arms) {
        const int a2 = a >> 2;
        blend(row, x - 1, y, (uint8_t)r, 236, (uint8_t)bl, (uint8_t)a2);
        blend(row, x + 1, y, (uint8_t)r, 236, (uint8_t)bl, (uint8_t)a2);
      }
    } else if (arms) {
      // vertical arm of a bright layer-2 star one row away (same twinkle as the star)
      blend(row, x, y, (uint8_t)r, 236, (uint8_t)bl, (uint8_t)(a >> 2));
    }
  }
  // planet sprite at (166, 4), opaque palette indices (4-bit, high nibble first)
  const int j = y - 4;
  if (j >= 0 && j < 50) {
    for (int i = 0; i < 76; i++) {
      const int p = j * 76 + i;
      const int v = (sky_PLANET[p >> 1] >> ((p & 1) ? 0 : 4)) & 0x0F;
      const int x = 166 + i;
      if (v && x < 240) row[x] = swap565(sky_PL565[v]);
    }
  }
}

/* ---------- state (RAM) ---------------------------------------------------- */

inline LevelSet LV_A{}, LV_B{};
inline int16_t SKYR[H], SKYG[H], SKYB[H], HAZE[H], ROWA[H];
inline FrameHaze FR{};
inline uint16_t PAL[MAXL * 4];
inline const LevelSet *g_pc_L{nullptr};
inline int16_t g_pc_in[5], PCR[MAXL], PCG[MAXL], PCB[MAXL];
inline uint8_t GL[2048];
inline int32_t MJ[4], DB[4];
inline uint8_t LC[256], LS[256], RMAP[256];
inline int PR_ROW, PR_U, PR_DU;
inline uint32_t g_tms{0};
inline int g_bolt_n{0};
inline SnowSpec g_snow;
inline SkyKeyOut gK;

// Per-frame kernel parameters.
inline LevelSet *g_L{&LV_A};
inline int g_gsh{6}, g_jk{12}, g_gx{0}, g_gy{0};
inline Plane g_P1{}, g_P2{};
inline int g_edge0{0};                 // cloud edge level (<<2) for the vis filter
inline const uint8_t *g_ktex{nullptr};     // cloud texture used by the cloud kernel
inline int g_kmask{0};
inline const uint8_t *g_vis_tex{nullptr};  // cloud texture for the sun/star vis filter
inline int g_vis_mask{0};
inline int g_roy{0}, g_rox{0};         // rain tile offsets

typedef void (*RowKernel)(uint16_t *row, int y);
inline RowKernel g_kernel{nullptr};
// Columns [g_skip0, g_skip1) of the current row may be left unrendered
// (render_row_except; empty otherwise). Only the weather kernels skip them,
// and they still render every 8th column there (x % 8 == 0, the pixels
// trackRowAvg samples), so the row average stays exact.
inline int g_skip0{W}, g_skip1{W};

struct SpriteFlags {
  bool stars{false}, sun{false}, moon{false}, bolt{false}, snow{false}, parallax{false};
  int star_vis{0};
  VisFn star_filter{nullptr};
  float bolt_amt{0};
};
inline SpriteFlags g_sp;

inline int g_strip_next{0};

// Time-invariant frame state (SKYR/G/B, HAZE, ROWA, LV_A/LV_B, GL, LC, LS, RMAP and
// the fun backgrounds' static tables) depends only on the background and, for the
// weather sky, the condition and sun elevation. The setups rebuild it only when this
// key changes ("fresh"); everything that moves with time is still set every frame.
// Row kernels that modify that state (aurora, synthwave) always set it before use.
// Of the weather tables, the HAZE/ROWA reset, fog's ROWA and the exceptional's hzp do
// not depend on el: they are rebuilt only when the kind changes (g_kind_fresh).
inline int g_static_kind{-1};   // weather condition, or 100 + fun background
inline uint32_t g_static_el{0};  // bit pattern of el (weather sky; 0 for fun)
inline bool g_kind_fresh{false};  // the last static_fresh() changed the kind
inline bool static_fresh(int kind, float el) {
  uint32_t e;
  std::memcpy(&e, &el, sizeof(e));
  g_kind_fresh = kind != g_static_kind;
  if (!g_kind_fresh && e == g_static_el) return false;
  g_static_kind = kind;
  g_static_el = e;
  return true;
}

/* ---------- visibility filters (sprite occlusion) ---------- */

// visCloud's planeRow(g_P1, y) for the last row asked (stars and the sun ask the
// same rows pixel after pixel); setupSky invalidates it every frame (g_P1 moves).
inline int g_vis_y{-1000}, g_vis_row{0}, g_vis_u{0}, g_vis_du{0};
inline int visCloud(int x, int y) {
  if (y != g_vis_y) {
    planeRow(g_P1, y);
    g_vis_y = y;
    g_vis_row = PR_ROW;
    g_vis_u = PR_U;
    g_vis_du = PR_DU;
  }
  const int u = g_vis_u + g_vis_du * x;
  const int k = LC[g_vis_tex[g_vis_row + ((u >> 8) & g_vis_mask)]];
  if (k == 0) return 256;
  if (k == g_edge0) return 120;
  if (k == g_edge0 + 4) return 40;
  return 0;
}
inline int visMoonGlow(int x, int y) {
  const int dx = x - g_moon.x, dy = y - g_moon.y;
  const int d = dx * dx + dy * dy;
  return d < 400 ? 0 : d < 2500 ? 120 : 256;
}
inline int visHorizon(int, int y) { return y < 70 ? 256 : 0; }

inline void render_sprites_row(uint16_t *row, int y) {
  if (g_sp.stars) stampStarsRow(row, y, g_sp.star_vis, g_sp.star_filter);
  if (g_sp.sun) stampSunRow(row, y);
  if (g_sp.moon) stampMoonRow(row, y);
  if (g_sp.bolt) stampBoltRow(row, y, g_sp.bolt_amt);
  if (g_sp.snow) stampSnowRow(row, y);
  if (g_sp.parallax) stampParallaxRow(row, y);
}

/* =====================================================================
   SKY (weather conditions)
   ===================================================================== */

struct SkyKey {
  float el;
  Col z, h, hb, glow, lit, sh, sun;
  float gs, gr, stars;
};
// sun elevation keyframes: el, zenith, horizon, horizon band, glow colour, glow
// strength, glow radius, cloud lit, cloud shadow, sun disc, star visibility
inline const SkyKey KEYS[11] = {
    {-18, C_(0x02040b), C_(0x070d1c), C_(0x091021), C_(0x0c1426), C_(0x141a28), C_(0x080b13), C_(0x000000), 0.00f, 90, 1.0f},
    {-12, C_(0x040a1b), C_(0x0d1932), C_(0x141f3c), C_(0x232a4a), C_(0x1b2336), C_(0x0b101b), C_(0x000000), 0.16f, 110, 0.9f},
    {-8, C_(0x091530), C_(0x21325a), C_(0x3a3c66), C_(0x55436c), C_(0x2c3554), C_(0x12182e), C_(0x000000), 0.34f, 125, 0.55f},
    {-4, C_(0x12275a), C_(0x475f95), C_(0x9c7484), C_(0xcf8a6c), C_(0x6a6488), C_(0x262b4a), C_(0x000000), 0.55f, 135, 0.12f},
    {-1, C_(0x1e3e78), C_(0x8a88a2), C_(0xe2976e), C_(0xff9e5c), C_(0xdf8f6a), C_(0x4a3c5c), C_(0xff8a3c), 0.80f, 140, 0.0f},
    {0.5f, C_(0x29508e), C_(0xc29e92), C_(0xf3ae72), C_(0xffae5c), C_(0xffb27a), C_(0x5c4a64), C_(0xffb060), 0.95f, 140, 0.0f},
    {4, C_(0x3164a4), C_(0xd2bea8), C_(0xf2c894), C_(0xffc67c), C_(0xffd09a), C_(0x6d6878), C_(0xffd890), 0.85f, 120, 0.0f},
    {8, C_(0x2e66ac), C_(0xc4cdc8), C_(0xe6d8bc), C_(0xffe0a8), C_(0xffe4c0), C_(0x7a7e8e), C_(0xfff0c8), 0.70f, 105, 0.0f},
    {15, C_(0x2a64b2), C_(0xb2cce4), C_(0xc8dcec), C_(0xfff2d8), C_(0xfff4e6), C_(0x8a94a6), C_(0xfffaf0), 0.55f, 90, 0.0f},
    {30, C_(0x245fb4), C_(0xa6c6e6), C_(0xbcd6ee), C_(0xfff8ec), C_(0xffffff), C_(0x95a1b3), C_(0xffffff), 0.45f, 80, 0.0f},
    {60, C_(0x1c55ac), C_(0xa0c2e6), C_(0xb6d2ee), C_(0xffffff), C_(0xffffff), C_(0x9ca8ba), C_(0xffffff), 0.40f, 70, 0.0f},
};

// light fraction keyframes: [-18,.07] [-12,.09] [-8,.14] [-4,.26] [-1,.42] [2,.6] [8,.8] [20,.95] [60,1]
inline const float LIGHTK_X[9] = {-18, -12, -8, -4, -1, 2, 8, 20, 60};
inline const float LIGHTK_Y[9] = {0.07f, 0.09f, 0.14f, 0.26f, 0.42f, 0.6f, 0.8f, 0.95f, 1.0f};

inline SkyKeyOut skyKey(float el) {
  const SkyKey *a = &KEYS[0], *b = &KEYS[10];
  float t = 0;
  if (el <= KEYS[0].el) {
    a = b = &KEYS[0];
  } else if (el >= KEYS[10].el) {
    a = b = &KEYS[10];
  } else {
    for (int i = 1; i < 11; i++)
      if (el <= KEYS[i].el) {
        a = &KEYS[i - 1];
        b = &KEYS[i];
        t = (el - a->el) / (b->el - a->el);
        break;
      }
  }
  SkyKeyOut o;
  if (a == b) {
    o.z = a->z; o.h = a->h; o.hb = a->hb; o.glow = a->glow; o.lit = a->lit; o.sh = a->sh; o.sun = a->sun;
    o.gs = a->gs; o.gr = a->gr; o.stars = a->stars;
  } else {
    o.z = mix(a->z, b->z, t); o.h = mix(a->h, b->h, t); o.hb = mix(a->hb, b->hb, t);
    o.glow = mix(a->glow, b->glow, t); o.lit = mix(a->lit, b->lit, t); o.sh = mix(a->sh, b->sh, t);
    o.sun = mix(a->sun, b->sun, t);
    o.gs = a->gs + (b->gs - a->gs) * t; o.gr = a->gr + (b->gr - a->gr) * t;
    o.stars = a->stars + (b->stars - a->stars) * t;
  }
  return o;
}

inline float lightF(float el) {
  if (el <= LIGHTK_X[0]) return LIGHTK_Y[0];
  if (el >= LIGHTK_X[8]) return LIGHTK_Y[8];
  for (int i = 1; i < 9; i++)
    if (el <= LIGHTK_X[i]) {
      const float t = (el - LIGHTK_X[i - 1]) / (LIGHTK_X[i] - LIGHTK_X[i - 1]);
      return LIGHTK_Y[i - 1] + (LIGHTK_Y[i] - LIGHTK_Y[i - 1]) * t;
    }
  return LIGHTK_Y[8];
}

inline void sunPos(float el, int &x, int &y) {
  y = (int)std::lround(236 - el * 3.6f);
  x = y < 140 ? (int)std::lround(211 + (y - 20) / 120.0f * 17) : 229;
}
inline void moonPos(float el, int &x, int &y) {
  x = 20;
  y = (int)std::lround(clampf(30 + (el + 14) * 9, 30, 118));
}

inline void skyRowsFrom(const SkyKeyOut &K, float desat) {
  setSkyRows([&](float t, int) {
    Col c = mix(K.z, K.h, powf(t, 1.55f));
    c = mix(c, K.hb, powf(t, 7) * 0.85f);
    return desat > 0 ? sat(c, desat) : c;
  });
}

inline Col overcastCol(Col base, float el, const SkyKeyOut &K) {
  const float lf = lightF(el);
  const float warm = 0.32f * smoothf(-4, 0, el) * (1 - smoothf(4, 12, el));
  Col c = mix(base, {base.r * K.lit.r / 255, base.g * K.lit.g / 255, base.b * K.lit.b / 255}, warm);
  c = mix(c, {base.r * 1.0f, base.g * 0.85f, base.b * 0.7f}, warm * 0.6f);
  c = scl(c, lf);
  const float night = 1 - smoothf(-10, 0, el), l = lum(c);
  return mix(c, {l * 0.78f, l * 0.92f, l * 1.35f}, night * 0.55f);
}

struct OvcDef {
  Col L, D, hz;
  float cov2;  // < 0: rain family (one cloud layer + streak tile)
  float v1, v2;
};
inline const OvcDef OVC[COND_COUNT] = {
    /* sunny */ {},
    /* clear-night */ {},
    /* partlycloudy */ {},
    /* cloudy */ {C_(0xccd1d8), C_(0x7b838e), C_(0xd3d7dc), 0.42f, 1.3f, 3.4f},
    /* fog */ {},
    /* rainy */ {C_(0x959da7), C_(0x4c535e), C_(0xa6acb3), -1, 0, 0},
    /* pouring */ {C_(0x737a84), C_(0x2c323a), C_(0x80868d), -1, 0, 0},
    /* snowy */ {C_(0xe2e6ea), C_(0xa3abb5), C_(0xe6e9ec), 0.30f, 0.8f, 2.0f},
    /* snowy-rainy */ {C_(0xaeb5be), C_(0x666e78), C_(0xbbc1c7), -1, 0, 0},
    /* hail */ {C_(0xa3aca8), C_(0x454e4b), C_(0xb0b6b3), 0.55f, 2.2f, 6.0f},
    /* lightning */ {C_(0x4c4f62), C_(0x0d0e13), C_(0x5a566c), 0.6f, 2.6f, 7.0f},
    /* lightning-rainy */ {C_(0x4e5264), C_(0x0e0f14), C_(0x5c586c), -1, 0, 0},
    /* windy */ {},
    /* exceptional */ {C_(0x94401f), C_(0x140503), C_(0x7e2a10), 0.55f, 2.0f, -5.0f},
};

/* --- kernels: each renders one row of the current frame --- */

inline void kClearRow(uint16_t *row, int y) {
  const LevelSet &L = *g_L;
  rowPal(y, L);
  rowMJ(y, g_jk);
  const int sh = g_gsh + 8, sx = g_gx, sy = g_gy;
  const int dy = y - sy;
  auto run = [&](int xa, int xb) __attribute__((always_inline)) {
    int32_t d = (xa - sx) * (xa - sx) + dy * dy, dd = 2 * xa + 1 - 2 * sx;
    for (int x = xa; x < xb; x++) {
      int32_t i = (d * MJ[x & 3]) >> sh;
      if (i > 2047) i = 2047;
      row[x] = PAL[GL[i] | (x & 3)];
      d += dd;
      dd += 2;
    }
  };
  if (g_skip0 >= W) {  // the whole row (a constant-bound loop: the fast code)
    run(0, W);
  } else {
    run(0, g_skip0);
    for (int x = (g_skip0 + 7) & ~7; x < g_skip1; x += 8) run(x, x + 1);  // trackRowAvg's samples
    run(g_skip1, W);
  }
}

inline void kCloudRow(uint16_t *buf, int y) {
  const LevelSet &L = *g_L;
  rowPal(y, L);
  planeRow(g_P1, y);
  rowMJ(y, g_jk);
  const int sh = g_gsh + 8, sx = g_gx, sy = g_gy;
  const int trow = PR_ROW, du = PR_DU, u0 = PR_U;
  const int dy = y - sy;
  const uint8_t *tex = g_ktex;  // cloud texture for this frame
  const int mask = g_kmask;
  auto run = [&](int xa, int xb) __attribute__((always_inline)) {
    int32_t d = (xa - sx) * (xa - sx) + dy * dy, dd = 2 * xa + 1 - 2 * sx;
    int32_t u = u0 + du * xa;
    for (int x = xa; x < xb; x++) {
      int32_t i = (d * MJ[x & 3]) >> sh;
      if (i > 2047) i = 2047;
      const int k = LC[tex[trow + ((u >> 8) & mask)]];
      buf[x] = PAL[(k ? k : GL[i]) | (x & 3)];
      d += dd;
      dd += 2;
      u += du;
    }
  };
  if (g_skip0 >= W) {  // the whole row (a constant-bound loop: the fast code)
    run(0, W);
  } else {
    run(0, g_skip0);
    for (int x = (g_skip0 + 7) & ~7; x < g_skip1; x += 8) run(x, x + 1);  // trackRowAvg's samples
    run(g_skip1, W);
  }
}

inline void kStratusRow(uint16_t *row, int y) {
  const LevelSet &L = *g_L;
  rowPal(y, L);
  planeRow(g_P1, y);
  const int r1 = PR_ROW, du1 = PR_DU, u10 = PR_U;
  planeRow(g_P2, y);
  const int r2 = PR_ROW, du2 = PR_DU, u20 = PR_U;
  auto run = [&](int xa, int xb) __attribute__((always_inline)) {
    int32_t u1 = u10 + du1 * xa, u2 = u20 + du2 * xa;
    for (int x = xa; x < xb; x++) {
      const int a = sky_T1[r1 + ((u1 >> 8) & 255)], b = sky_T2[r2 + ((u2 >> 8) & 127)];
      row[x] = PAL[LS[(a & 0xF0) | (b >> 4)] | (x & 3)];
      u1 += du1;
      u2 += du2;
    }
  };
  if (g_skip0 >= W) {  // the whole row (a constant-bound loop: the fast code)
    run(0, W);
  } else {
    run(0, g_skip0);
    for (int x = (g_skip0 + 7) & ~7; x < g_skip1; x += 8) run(x, x + 1);  // trackRowAvg's samples
    run(g_skip1, W);
  }
}

inline void kRainRow(uint16_t *row, int y) {
  const LevelSet &L = *g_L;
  rowPal(y, L);
  planeRow(g_P1, y);
  const int r1 = PR_ROW, du1 = PR_DU, u10 = PR_U;
  const int rr = ((y - g_roy) & 63) << 7;
  const int ox = g_rox;
  auto run = [&](int xa, int xb) __attribute__((always_inline)) {
    int32_t u1 = u10 + du1 * xa;
    for (int x = xa; x < xb; x++) {
      const int k = LC[sky_T1[r1 + ((u1 >> 8) & 255)]] + RMAP[sky_RAIN[rr + ((x + ox) & 127)]];
      row[x] = PAL[k | (x & 3)];
      u1 += du1;
    }
  };
  if (g_skip0 >= W) {  // the whole row (a constant-bound loop: the fast code)
    run(0, W);
  } else {
    run(0, g_skip0);
    for (int x = (g_skip0 + 7) & ~7; x < g_skip1; x += 8) run(x, x + 1);  // trackRowAvg's samples
    run(g_skip1, W);
  }
}

inline void kFogRow(uint16_t *row, int y) {
  const LevelSet &L = *g_L;
  rowPal(y, L);
  planeRow(g_P1, y);
  const int r1 = PR_ROW, du1 = PR_DU, u10 = PR_U;
  planeRow(g_P2, y);
  const int r2 = PR_ROW, du2 = PR_DU, u20 = PR_U;
  auto run = [&](int xa, int xb) __attribute__((always_inline)) {
    int32_t u1 = u10 + du1 * xa, u2 = u20 + du2 * xa;
    for (int x = xa; x < xb; x++) {
      const int s = sky_T2[r1 + ((u1 >> 8) & 127)] + sky_T2[r2 + ((u2 >> 8) & 127)];
      row[x] = PAL[((s >> 5) << 2) | (x & 3)];
      u1 += du1;
      u2 += du2;
    }
  };
  if (g_skip0 >= W) {  // the whole row (a constant-bound loop: the fast code)
    run(0, W);
  } else {
    run(0, g_skip0);
    for (int x = (g_skip0 + 7) & ~7; x < g_skip1; x += 8) run(x, x + 1);  // trackRowAvg's samples
    run(g_skip1, W);
  }
}

/* --- sky setup per condition --- */

// Per frame, in double like the reference. Valid inputs (the double -> integer
// conversions and planeRow's 32-bit maths are undefined or wrong outside them):
// yh >= 240 (dist = yh - y >= 1), 0 <= dvTop yh^2 < 2^19 (K12 < 2^31), 0 <= s0 yh < 512
// (A22 < 2^31), 120 s0 yh / (yh - 239) < 1024 (120 s in Q22 < 2^32), |ox| < 256 (|ox22|
// < 2^30), |shear| < 2 (|sh30| < 2^31). The calls below have yh 400..520 (dist >= 161),
// ox in [-88, 256) and shear <= 0.45; their largest values are K12 1.66e9 (windy), A22
// 1.53e9 (fog P2) and 120 s 6.6e8 (fog P2). No runtime check: assert() is evaluated in
// this firmware's release build (assertions "silent", not disabled).
inline Plane plane(int tw, int th, double s0, double dvTop, int yh, double ox, int oy, double shear) {
  return Plane{tw, th, yh, oy, (uint32_t)(dvTop * yh * yh * 4096), (uint32_t)std::lround(s0 * yh * 4194304),
               (int32_t)std::lround(ox * 4194304), (int32_t)std::lround(shear * 1073741824)};
}

inline void setupSky(int cond, float el, uint32_t tms, uint32_t frameMs) {
  const bool fresh = static_fresh(cond, el);
  gK = skyKey(el);
  const SkyKeyOut &K = gK;
  LevelSet &L = LV_A;
  g_L = &L;
  g_gsh = 6;
  g_jk = 12;
  g_kernel = kClearRow;
  g_sp = SpriteFlags{};
  FR.fla = 0;
  FR.hc[0] = (uint8_t)clampi((int)K.h.r, 0, 255);
  FR.hc[1] = (uint8_t)clampi((int)K.h.g, 0, 255);
  FR.hc[2] = (uint8_t)clampi((int)K.h.b, 0, 255);
  if (g_kind_fresh) {
    std::memset(HAZE, 0, sizeof(HAZE));
    std::memset(ROWA, 0, sizeof(ROWA));
  }
  g_sun = SunState{};
  g_moon = MoonState{};
  g_snow = SnowSpec{};
  g_vis_y = -1000;

  int sx, sy, mx, my;
  sunPos(el, sx, sy);
  moonPos(el, mx, my);
  const bool sunUp = el > -0.8f;
  const Col sunCol = K.sun;
  g_gx = sx;
  g_gy = sy;
  const int starVis = (int)std::lround(256 * K.stars);
  const OvcDef &ovc = OVC[cond];

  if (cond == COND_SUNNY || cond == COND_CLEAR_NIGHT) {
    const bool moonGlow = cond == COND_CLEAR_NIGHT && el < -9;
    if (fresh) {
      skyRowsFrom(K, 0);
      L.n = 16;
      Col gcol = moonGlow ? Col{96, 116, 156} : K.glow;
      for (int k = 0; k < 16; k++) setLevel(L, k, gcol, k / 15.0f, 0, 0);
    }
    if (moonGlow) {
      g_gx = mx;
      g_gy = my;
      if (fresh) buildGL(5, 16, 0, GLOW_MOON, g_jk);
      g_gsh = 5;
    } else {
      if (fresh) buildGL(6, 16, 0, GLOW_SUN, g_jk);
    }
    g_kernel = kClearRow;
    if (starVis > 4) {
      g_sp.stars = true;
      g_sp.star_vis = starVis;
      g_sp.star_filter = moonGlow ? visMoonGlow : nullptr;
    }
    if (cond == COND_CLEAR_NIGHT) {
      const float day = smoothf(-6, 4, el);
      g_moon.up = true;
      g_moon.x = mx;
      g_moon.y = my;
      g_moon.col = mix({255, 246, 225}, {235, 240, 250}, day);
      g_moon.alpha = (int)std::lround(256 * (1 - day * 0.55f));
      g_sp.moon = true;
    }
    if (cond == COND_SUNNY && sunUp) {
      g_sun.up = true;
      g_sun.x = sx;
      g_sun.y = sy;
      g_sun.col = sunCol;
      g_sun.alpha = 256;
      g_sp.sun = true;
    }
  } else if (cond == COND_PARTLYCLOUDY || cond == COND_WINDY) {
    const bool windy = cond == COND_WINDY;
    const int NG = windy ? 8 : 7;
    const int edge0 = NG;
    if (fresh) {
      skyRowsFrom(K, 0);
      L.n = windy ? 16 : 20;
      for (int k = 0; k < NG; k++) setLevel(L, k, K.glow, k / float(NG - 1), 0, 0);
      buildGL(6, NG, 0, GLOW_SUN, g_jk);
      setRows(HAZE, [](float t, int) { return 256 * t * t; });
    }
    if (cond == COND_PARTLYCLOUDY) {
      if (fresh) {
        const Col edgeC = mix(K.sh, K.lit, 0.72f);
        setLevel(L, NG, edgeC, 0.36f, 0.55f, 0);
        setLevel(L, NG + 1, edgeC, 0.7f, 0.55f, 0);
        const int ns = L.n - NG - 2;
        for (int k = 0; k < ns; k++) setLevel(L, NG + 2 + k, mix(K.sh, K.lit, powf(k / float(ns - 1), 0.9f)), 1, 0.55f, 0);
        const float cover = 0.40f, th = 16 * (1 - cover);
        for (int t = 0; t < 256; t++) {
          const int D = t >> 4, Lt = t & 15;
          const float a = smoothf(th - 0.8f, th + 2.8f, D + 0.5f);
          if (a < 0.2f)
            LC[t] = 0;
          else if (a < 0.5f)
            LC[t] = edge0 << 2;
          else if (a < 0.8f)
            LC[t] = (edge0 + 1) << 2;
          else {
            const float dens = clampf((D - th) / (15 - th), 0, 1);
            const float s = clampf(Lt / 15.0f * 0.82f + 0.22f * (1 - dens) - 0.02f, 0, 1);
            LC[t] = (uint8_t)((NG + 2 + (int)std::lround(s * (ns - 1))) << 2);
          }
        }
      }
      g_P1 = plane(256, 128, 0.55, 0.42, 480, fmod(tms * 0.0024, 256), 0, 0);
      g_edge0 = edge0 << 2;
      g_ktex = g_vis_tex = sky_T1;
      g_kmask = g_vis_mask = 255;
      g_kernel = kCloudRow;
      if (starVis > 4) {
        g_sp.stars = true;
        g_sp.star_vis = starVis;
        g_sp.star_filter = visCloud;
      }
      if (sunUp) {
        g_sun.up = true;
        g_sun.x = sx;
        g_sun.y = sy;
        g_sun.col = sunCol;
        g_sun.alpha = 256;
        g_sun.vis = visCloud;
        g_sp.sun = true;
      }
    } else {
      if (fresh) {
        const Col cc = mix(K.lit, {255, 255, 255}, 0.35f);
        for (int k = 0; k < 8; k++) setLevel(L, NG + k, cc, 0.07f + 0.6f * powf(k / 7.0f, 1.2f), 0.5f, 0);
        for (int t = 0; t < 256; t++) {
          const float c = smoothf(0.42f, 1.0f, t / 255.0f);
          LC[t] = c < 0.05f ? 0 : (uint8_t)((NG + std::min(7, (int)floorf(c * 8))) << 2);
        }
      }
      g_P1 = plane(128, 128, 0.3, 1.5, 520, fmod(tms * 0.0105, 128), 0, 0.45);
      g_edge0 = -1;
      g_ktex = g_vis_tex = sky_T2;
      g_kmask = g_vis_mask = 127;
      g_kernel = kCloudRow;
      if (starVis > 4) {
        g_sp.stars = true;
        g_sp.star_vis = starVis;
        g_sp.star_filter = visCloud;
      }
      if (sunUp) {
        g_sun.up = true;
        g_sun.x = sx;
        g_sun.y = sy;
        g_sun.col = sunCol;
        g_sun.alpha = 256;
        g_sp.sun = true;  // no cloud filter for cirrus
      }
    }
  } else if (cond == COND_FOG) {
    const Col fogC = overcastCol(hexc(0xd6d9dc), el, K);
    if (fresh) {
      skyRowsFrom(K, 0.35f);
      setSkyRows([&](float, int y) { return mix({float(SKYR[y]), float(SKYG[y]), float(SKYB[y])}, fogC, 0.25f); });
      L.n = 16;
      for (int k = 0; k < 16; k++) setLevel(L, k, fogC, (k - 7.5f) * 0.05f, 0, 0);
    }
    if (g_kind_fresh) setRows(ROWA, [](float t, int) { return 256 * (0.34f + 0.6f * powf(t, 1.25f)); });
    g_P1 = plane(128, 128, 0.45, 0.30, 520, fmod(tms * 0.0016, 128), 0, 0);
    g_P2 = plane(128, 128, 0.7, 0.45, 520, 40 - fmod(tms * 0.0011, 128), 17, 0);
    g_kernel = kFogRow;
    if (sunUp) {
      g_sun.up = true;
      g_sun.x = sx;
      g_sun.y = sy;
      g_sun.col = mix(sunCol, fogC, 0.25f);
      g_sun.alpha = 70;
      g_sp.sun = true;
    }
  } else if (ovc.cov2 >= 0) {  // two-layer overcast family
    const Col cl = overcastCol(ovc.L, el, K);
    const Col cd = overcastCol(ovc.D, el, K);
    const Col hzc = overcastCol(ovc.hz, el, K);
    if (fresh) setSkyRows([&](float, int) { return cd; });
    FR.hc[0] = (uint8_t)hzc.r;
    FR.hc[1] = (uint8_t)hzc.g;
    FR.hc[2] = (uint8_t)hzc.b;
    const bool exc = cond == COND_EXCEPTIONAL;
    if (exc) {
      // 256 * (0.15 + 0.7 * t^2.2 * (0.85 + 0.15 * sin)): the t^2.2 factor is cached per
      // row, the sine once per frame (same operations and order as before).
      float *hzp = g_fun.sky.hzp;
      if (g_kind_fresh)
        for (int y = 0; y < H; y++) hzp[y] = 0.7f * powf(float(y) / (H - 1), 2.2f);
      const float sw = 0.85f + 0.15f * sinf((float)fmod(tms * 0.0011, 2 * M_PI));
      for (int y = 0; y < H; y++) HAZE[y] = (int16_t)std::lround(256 * (0.15f + hzp[y] * sw));
    } else if (fresh) {
      setRows(HAZE, [&](float t, int) { return 256 * 0.55f * t * t; });
    }
    if (fresh) {
      L.n = 16;
      for (int k = 0; k < 16; k++) setLevel(L, k, mix(cl, cd, powf(k / 15.0f, 0.95f)), 1, exc ? 1 : 0.8f, 0);
      const float thL = 16 * (1 - ovc.cov2);
      for (int a = 0; a < 16; a++)
        for (int b = 0; b < 16; b++) {
          const float up = 1 + (a / 15.0f) * 6.5f, s = smoothf(thL - 4, thL + 6, b + 0.5f);
          LS[(a << 4) | b] = (uint8_t)(clampi((int)std::lround(up + (10.5f + (b - thL) * 0.3f - up) * s * 0.85f), 0, 15) << 2);
        }
    }
    g_P1 = plane(256, 128, 0.42, 0.36, 480, fmod(tms * 0.001 * ovc.v1, 256), 0, 0);
    g_P2 = plane(128, 128, 0.5, 0.42, 480, fmod(fmod(tms * 0.001 * ovc.v2, 128) + 128, 128), 31, 0);
    g_kernel = kStratusRow;
    if (cond == COND_SNOWY) {
      Col c = overcastCol(hexc(0xf6f9fc), el, K);
      c = {std::min(255.0f, c.r * 1.12f + 10), std::min(255.0f, c.g * 1.12f + 10), std::min(255.0f, c.b * 1.12f + 10)};
      g_snow = SnowSpec{110, c, false};
      g_sp.snow = true;
    }
    if (cond == COND_HAIL) {
      Col c = overcastCol(hexc(0xeef4f7), el, K);
      c = {std::min(255.0f, c.r * 1.15f + 14), std::min(255.0f, c.g * 1.15f + 14), std::min(255.0f, c.b * 1.15f + 14)};
      g_snow = SnowSpec{70, c, true};
      g_sp.snow = true;
    }
    if (cond == COND_EXCEPTIONAL && el > -2) {
      g_sun.up = true;
      g_sun.x = sx;
      g_sun.y = sy;
      g_sun.col = {196, 70, 30};
      g_sun.alpha = 150;
      g_sp.sun = true;
    }
    if (cond == COND_LIGHTNING) {
      const FlashState fs = flashState(tms, frameMs, 5);
      if (fs.on) {
        FR.fla = (int)std::lround(95 * fs.amt);
        FR.fc[0] = 212;
        FR.fc[1] = 214;
        FR.fc[2] = 240;
        makeBolt((int)fs.seed);
        g_sp.bolt = true;
        g_sp.bolt_amt = fs.amt;
      }
    }
  } else {  // rain family: one cloud layer + streak tile
    const Col cl = overcastCol(ovc.L, el, K);
    const Col cd = overcastCol(ovc.D, el, K);
    const Col hzc = overcastCol(ovc.hz, el, K);
    FR.hc[0] = (uint8_t)hzc.r;
    FR.hc[1] = (uint8_t)hzc.g;
    FR.hc[2] = (uint8_t)hzc.b;
    if (fresh) {
      setSkyRows([&](float, int) { return cd; });
      setRows(HAZE, [](float t, int) { return 256 * 0.5f * t * t; });
      const bool heavy = cond == COND_POURING || cond == COND_LIGHTNING_RAINY;
      Col streak = mix(cl, {235, 242, 250}, 0.55f);
      streak = scl(streak, 0.45f + 0.55f * lightF(el));
      L.n = 24;
      for (int k = 0; k < 8; k++) {
        const Col c = mix(cl, cd, k / 7.0f);
        setLevel(L, k, c, 1, 0.8f, 0);
        setLevel(L, 8 + k, mix(c, streak, heavy ? 0.24f : 0.18f), 1, 0.5f, 0);
        setLevel(L, 16 + k, mix(c, streak, heavy ? 0.5f : 0.36f), 1, 0.4f, 0);
      }
      for (int t = 0; t < 256; t++) {
        const int D = t >> 4, Lt = t & 15;
        LC[t] = (uint8_t)((int)std::lround(clampf(D / 15.0f * 0.75f + (1 - Lt / 15.0f) * 0.4f - 0.1f, 0, 1) * 7) << 2);
      }
      int thr;
      switch (cond) {
        case COND_POURING: thr = 8; break;
        case COND_SNOWY_RAINY: thr = 196; break;
        case COND_LIGHTNING_RAINY: thr = 40; break;
        default: thr = 130; break;  // rainy
      }
      for (int v = 0; v < 256; v++) RMAP[v] = v == 0 || (v & 0xFE) < thr ? 0 : (uint8_t)(((v & 1) ? 8 : 16) << 2);
    }
    const int frame = (int)(tms / 125);  // rain tile phase steps with time, decorrelated per frame
    g_roy = ((int)(tms * 0.36) + frame * 13) & 63;
    g_rox = ((int)(tms * 0.09)) & 127;
    g_P1 = plane(256, 128, 0.4, 0.34, 480, fmod(tms * 0.0018, 256), 0, 0);
    g_kernel = kRainRow;
    if (cond == COND_SNOWY_RAINY) {
      g_snow = SnowSpec{40, mix(cl, {255, 255, 255}, 0.7f), false};
      g_sp.snow = true;
    }
    if (cond == COND_LIGHTNING_RAINY) {
      const FlashState fs = flashState(tms, frameMs, 9);
      if (fs.on) {
        FR.fla = (int)std::lround(95 * fs.amt);
        FR.fc[0] = 212;
        FR.fc[1] = 214;
        FR.fc[2] = 240;
        makeBolt((int)fs.seed);
        g_sp.bolt = true;
        g_sp.bolt_amt = fs.amt;
      }
    }
  }
  if (g_sp.snow) prepSnow();
}

/* =====================================================================
   FUN BACKGROUNDS (choice 2)
   ===================================================================== */


// Small constant tables, built once at boot (they never change).
inline uint8_t LA2[256];   // aurora: intensity x ray -> fine level
inline uint8_t CMB[256];   // bokeh: disc overlap combiner
inline uint8_t LW_OCEAN[64];  // ocean: wave x glitter -> level

inline void bootConsts() {
  static bool done = false;
  if (done) return;
  done = true;
  for (int i = 0; i < 16; i++)
    for (int r = 0; r < 16; r++) {
      const float e = powf((i / 15.0f) * (r / 15.0f), 0.75f);
      LA2[i | (r << 4)] = (uint8_t)std::min(255, (int)std::lround(e * 256.0f));
    }
  for (int o = 0; o < 16; o++)
    for (int n = 0; n < 16; n++) {
      int r;
      if (o == 0)
        r = n;
      else if (n == 0)
        r = o;
      else {
        const int ho = o > 12 ? 3 : (o - 1) >> 2, io = o > 12 ? o - 10 : ((o - 1) & 3) + 1;
        const int hn = (n - 1) >> 2, inn = ((n - 1) & 3) + 1;
        if (ho == hn && ho < 3)
          r = ho * 4 + std::min(4, io + inn);
        else
          r = 13 + clampi(((io + inn) >> 1) - 1, 0, 2);
      }
      CMB[(o << 4) | n] = (uint8_t)r;
    }
  for (int w = 0; w < 16; w++)
    for (int p = 0; p < 4; p++) {
      int lv = clampi((int)std::lround(powf(w / 15.0f, 1.2f) * 7), 0, 7);
      if (p > 0 && w >= 15 - p) lv = (w == 15 && p == 3) ? 14 : 8 + std::min(3, p + w - 13);
      LW_OCEAN[w | (p << 4)] = (uint8_t)(lv << 2);
    }
}

/* --- 2-1 Aurora --- */

inline int auroraVis(int x, int y) {
  const uint32_t c = g_fun.aurora.COLW[x];
  if (y >= (int)(c >> 16) - 1) return 0;
  int q = (int)(c & 255) - (y - 8);
  if (q < 0) q = 0;
  const int lv = LA2[sky_AUR_PROF[q] | ((c >> 4) & 0xF0)];
  return lv > 60 ? 30 : 256 - lv * 3;
}

// Row hue (RGB888) the colours of levels 1..16 were last set from; they depend on it
// only, so rows of equal hue (the whole lower half) reuse them. Reset by setupAurora,
// which also sets the levels' constant alpha/mode once.
inline int32_t g_aur_hue{-1};

inline void auroraRow(uint16_t *row, int y) {
  LevelSet &L = *g_L;
  const uint8_t *hrgb = g_fun.aurora.AURH[y];
  const int32_t hue = (hrgb[0] << 16) | (hrgb[1] << 8) | hrgb[2];
  if (hue != g_aur_hue) {
    g_aur_hue = hue;
    g_pc_L = nullptr;  // the level colours change
    const Col hc = {float(hrgb[0]), float(hrgb[1]), float(hrgb[2])};
    for (int k = 1; k <= 16; k++) {
      const float wt = g_fun.aurora.wt[k];
      if (wt > 0) {
        const Col c = mix(hc, {215, 255, 235}, wt);
        L.R[k] = (int16_t)std::lround(c.r);
        L.G[k] = (int16_t)std::lround(c.g);
        L.B[k] = (int16_t)std::lround(c.b);
      } else {  // mix(hc, .., 0) is hc itself (whole numbers)
        L.R[k] = hrgb[0];
        L.G[k] = hrgb[1];
        L.B[k] = hrgb[2];
      }
    }
  }
  rowPal(y, L);
  rowDB(y, 1);
  const int yq = y - 8;
  // 4 pixels per step so the dither phase (x & 3) and DB[x & 3] are constants
  const uint32_t *colw = g_fun.aurora.COLW;
  auto px = [&](int x, int32_t db, int p) __attribute__((always_inline)) {
    const uint32_t c = colw[x];
    int q = (int)(c & 255) - yq;
    if (q < 0) q = 0;
    int lv = ((LA2[sky_AUR_PROF[q] | ((c >> 4) & 0xF0)] + db) >> 4) << 2;
    if (y >= (int)(c >> 16)) lv = 68;
    row[x] = PAL[lv | p];
  };
  const int32_t d0 = DB[0], d1 = DB[1], d2 = DB[2], d3 = DB[3];
  for (int x = 0; x < W; x += 4) {
    px(x, d0, 0);
    px(x + 1, d1, 1);
    px(x + 2, d2, 2);
    px(x + 3, d3, 3);
  }
}

inline void setupAurora(uint32_t tms, bool fresh) {
  LevelSet &L = LV_A;
  g_L = &L;
  g_sp = SpriteFlags{};
  FR.fla = 0;
  // hue by screen row: green low, teal, violet, magenta fringe at the top
  static const float HK_X[6] = {0, 0.12f, 0.26f, 0.36f, 0.5f, 1.0f};
  static const Col HK_C[6] = {C_(0xc0408e), C_(0x8a52e0), C_(0x3f8fd8), C_(0x2ee6a0), C_(0x46ff9e), C_(0x46ff9e)};
  if (fresh) {
    std::memset(HAZE, 0, sizeof(HAZE));
    std::memset(ROWA, 0, sizeof(ROWA));
    setSkyRows([](float t, int) {
      return mix(mix(C_(0x01030a), C_(0x04101d), powf(t, 1.3f)), C_(0x0a2430), powf(t, 5) * 0.8f);
    });
    L.n = 18;
    setLevel(L, 0, {0, 0, 0}, 0, 0, 1);
    setLevel(L, 17, C_(0x020407), 1, 0, 0);
    for (int k = 1; k <= 16; k++) {  // colour: auroraRow
      const float a = k / 16.0f;
      g_fun.aurora.wt[k] = std::max(0.0f, a - 0.7f) * 1.4f;
      setLevel(L, k, hexc(0), a * 0.92f, 0, 1);
    }
    for (int y = 0; y < 240; y++) {
      const float x = y / 239.0f;
      Col c = HK_C[5];
      if (x <= HK_X[0])
        c = HK_C[0];
      else if (x >= HK_X[5])
        c = HK_C[5];
      else
        for (int i = 1; i < 6; i++)
          if (x <= HK_X[i]) {
            const float t = (x - HK_X[i - 1]) / (HK_X[i] - HK_X[i - 1]);
            c = mix(HK_C[i - 1], HK_C[i], t);
            break;
          }
      g_fun.aurora.AURH[y][0] = (uint8_t)clampi((int)std::lround(c.r), 0, 255);
      g_fun.aurora.AURH[y][1] = (uint8_t)clampi((int)std::lround(c.g), 0, 255);
      g_fun.aurora.AURH[y][2] = (uint8_t)clampi((int)std::lround(c.b), 0, 255);
    }
  }
  // The time terms reduced to their period in double (a float of millis() loses them
  // within days); the sine phases shifted by whole turns so every argument is >= 1.
  constexpr double TAU = 2 * M_PI;
  const float p1 = (float)(fmod(tms * 0.00032, TAU) + TAU), p2 = (float)(TAU - fmod(tms * 0.00055, TAU));
  const float p3 = (float)(fmod(tms * 0.0011, TAU) + TAU), p4 = (float)(2 * TAU - fmod(tms * 0.00025, TAU));
  const float pf = (float)fmod(tms * 0.009, 128), ps = (float)fmod(tms * 0.004, 128);
  for (int x = 0; x < 240; x++) {
    const float a1 = x * 0.021f + p1, a2 = x * 0.053f + p2 + 1.3f, a3 = x * 0.13f + p3;
    const float a4 = x * 0.017f + p4 + 0.6f;
    const int tf = sky_T2[37 * 128 + ((int)floorf(x * 1.35f + pf) & 127)];
    const int ts = sky_T2[90 * 128 + ((int)floorf(x * 0.37f - ps) & 127)];
    // top = 96 + 18 s1 + 10 s2 + 4 s3 and ray = 15 A C (0.7 + 0.3 s4) in integers (see
    // sinQ30): the float expressions below differ from these by < 3e-5, the margin
    // is 2^-10.
    int32_t q1, q2, q3, q4;
    long top = -1, ray = -1;
    if (sinQ30(a1, q1) && sinQ30(a2, q2) && sinQ30(a3, q3))
      top = roundQ30(((int64_t)96 << 30) + 18 * (int64_t)q1 + 10 * (int64_t)q2 + 4 * (int64_t)q3, 1 << 20);
    if (top < 0) top = std::lround(96 + 18 * sinf(a1) + 10 * sinf(a2) + 4 * sinf(a3));
    if (sinQ30(a4, q4)) {
      // (n << 30) / d in 32-bit maths: 2^30 = 1275 * 842150 + 574 = 5100 * 210537 + 3124,
      // 7 * 2^30 = 10 * 751619276 + 8 (E = (7 * 2^30 + 3 q4) / 10, q4 = 10 qk + qm)
      const uint32_t na = 510 + 3 * tf, nc = 2295 + 18 * ts;
      const int32_t qk = q4 / 10, qm = q4 % 10;
      const int64_t A = na * 842150u + na * 574u / 1275;                                 // 0.4 + 0.6 fine
      const int64_t C = std::min<uint32_t>(1u << 30, nc * 210537u + nc * 3124u / 5100);   // clamp(0.45 + 0.9 slow)
      const int64_t E = 751619276 + 3 * qk + (3 * qm + 28) / 10 - 2;                     // 0.4 + 0.6 env
      ray = roundQ30(15 * ((((A * C) >> 30) * E) >> 30), 1 << 20);
    }
    if (ray < 0) {
      const float fine = tf / 255.0f, slow = ts / 255.0f;
      const float env = 0.5f + 0.5f * sinf(a4);
      ray = std::lround(15 * (0.4f + 0.6f * fine) * clampf(0.45f + slow * 0.9f, 0, 1) * (0.4f + 0.6f * env));
    }
    ray = clampi((int)ray, 1, 15);
    g_fun.aurora.COLW[x] = ((uint32_t)((int)top & 255)) | ((uint32_t)ray << 8) | ((uint32_t)sky_AUR_RIDGE[x] << 16);
  }
  g_aur_hue = -1;
  g_kernel = auroraRow;
  g_sp.stars = true;
  g_sp.star_vis = 230;
  g_sp.star_filter = auroraVis;
}

/* --- 2-2 Synthwave --- */

inline float g_sw_scroll, g_sw_zph;  // band scroll mod 11, grid phase mod 1 (setupSynth)

inline void synthRow(uint16_t *row, int y) {
  const int HY = 140, CX = 120, CY = 102;
  g_pc_L = nullptr;  // both halves change their levels on every row
  if (y < HY) {
    LevelSet &L = LV_A;
    const float top = (y - (CY - 46)) / (2 * 46.0f);
    setLevel(L, 10, mix(mix(C_(0xffe27a), C_(0xff9a52), clampf(top * 1.6f, 0, 1)), C_(0xff3d8a), clampf(top * 1.6f - 0.6f, 0, 1)),
             1, 0, 0);
    const Col c10 = {float(L.R[10]), float(L.G[10]), float(L.B[10])};
    setLevel(L, 11, mix(c10, C_(0xff5aa0), 0.5f), 1, 0, 0);
    rowPal(y, L);
    const int yy = y - CY + 6, per = 11;
    bool gap = false;
    if (yy > 0) {
      const float w = clampf(0.6f + yy * 0.085f, 0, 7);
      const float v = fmodf(fmodf(yy + g_sw_scroll, (float)per) + per, (float)per);
      gap = v < w;
    }
    const uint8_t *gl = gap ? g_fun.synth.gl2 : g_fun.synth.gl;
    const int dy = y - CY;
    int32_t d = CX * CX + dy * dy, dd = 1 - 2 * CX;
    rowMJ(y, 4);
    for (int x = 0; x < W; x++) {
      int32_t i = (d * MJ[x & 3]) >> 12;
      if (i > 2047) i = 2047;
      const int m = sky_SW_RIDGE[x];
      const int lv = y > m ? 48 : y == m ? 52 : gl[i];
      row[x] = PAL[lv | (x & 3)];
      d += dd;
      dd += 2;
    }
  } else {
    LevelSet &L = LV_B;
    const float dist = y - HY + 0.6f, Z = 30 / dist, dZ = 30 / (dist * dist);
    const float ph = Z + g_sw_zph, f = ph - floorf(ph), dz = std::min(f, 1 - f);
    const float wline = 0.05f;
    const float cov = dZ > 1 ? wline * 2
                             : clampf((wline / 2 + dZ / 2 - dz) / dZ, 0, 1) * std::min(1.0f, wline / dZ * 3 + 0.35f);
    const int hl = (int)std::lround(clampf(cov, 0, 1) * 7) << 2;
    HAZE[y] = (int16_t)std::lround(256 * powf(clampf(1 - dist / 70.0f, 0, 1), 2));
    for (int k = 1; k < 8; k++) L.Hw[k] = 256;
    rowPal(y, L);
    const float du = Z / 22;
    const int cls = du > 0.4f ? 3 : du > 0.2f ? 2 : du > 0.1f ? 1 : 0;
    const int vl = cls * 64;
    // lround(((-120 * du) + 0.5 + 64) * 65536) without double maths: u16 below is exact
    // (a float times 2^16), and so are its whole part n and fraction fr
    const float u16 = -120 * du * 65536.0f;
    const int32_t n = (int32_t)floorf(u16), m = n + 4227072;  // + 64.5 * 65536
    const float fr = u16 - n;
    int32_t u = m + (fr > 0.5f || (fr == 0.5f && m >= 0));
    const int32_t duf = (int32_t)std::lround(du * 65536);
    for (int x = 0; x < W; x++) {
      int lv = sky_SW_VL[vl + ((u >> 10) & 63)];
      if (lv < hl) lv = hl;
      row[x] = PAL[lv | (x & 3)];
      u += duf;
    }
  }
}
inline void setupSynth(uint32_t tms, bool fresh) {
  LevelSet &LA = LV_A, &LB = LV_B;
  g_sp = SpriteFlags{};
  FR.fla = 0;
  const int HY = 140, R = 46;
  // synthRow sets LV_A levels 10/11, LV_B Hw and HAZE[140..239] itself on every row
  if (fresh) {
    std::memset(HAZE, 0, sizeof(HAZE));
    std::memset(ROWA, 0, sizeof(ROWA));
    setSkyRows([](float, int y) {
      if (y < HY) {
        const float u = clampf(y / 140.0f, 0, 1);
        return mix(mix(C_(0x0c0624), C_(0x3a1150), powf(u, 1.4f)), C_(0xa1306e), powf(u, 5));
      }
      return mix(C_(0x0b0418), C_(0x4c1448), powf(clampf(1 - (y - HY) / 60.0f, 0, 1), 2.2f));
    });
    LA.n = 14;
    setLevel(LA, 0, {0, 0, 0}, 0, 0, 1);
    for (int k = 1; k <= 9; k++)
      setLevel(LA, k, mix(C_(0xff3d9a), C_(0xff9a5a), k / 9.0f), 0.08f + 0.55f * k / 9.0f, 0, 1);
    setLevel(LA, 12, C_(0x12072a), 1, 0, 0);
    setLevel(LA, 13, C_(0xff5fd2), 0.85f, 0, 0);
    LB.n = 8;
    setLevel(LB, 0, {0, 0, 0}, 0, 0, 1);
    for (int k = 1; k < 8; k++) setLevel(LB, k, C_(0xff4fd8), 0.12f + 0.88f * k / 7.0f, 0, 0);
    for (int i = 0; i < 2048; i++) {
      const float r = sqrtf((i * 16 + 8) / (1 + 30 / 256.0f));
      int lv;
      if (r < R - 0.5f)
        lv = 10;
      else if (r < R + 0.6f)
        lv = 11;
      else {
        const float f = 0.8f * expf(-(r - R) / 14) + 0.28f * expf(-(r - R) / 55);
        lv = clampi((int)floorf(f * 9 + 0.5f), 0, 9);
      }
      g_fun.synth.gl[i] = (uint8_t)(lv << 2);
      g_fun.synth.gl2[i] = (uint8_t)((lv >= 10 ? 9 : lv) << 2);
    }
  }
  FR.hc[0] = 0x6a;
  FR.hc[1] = 0x1c;
  FR.hc[2] = 0x5a;
  g_sw_scroll = (float)fmod(tms * 0.0045, 11);  // only (yy + scroll) mod 11 and the
  g_sw_zph = (float)fmod(tms * 0.0011, 1);      // fraction of Z + zph are used
  g_L = &LA;
  g_kernel = synthRow;
  g_sp.stars = true;
  g_sp.star_vis = 150;
  g_sp.star_filter = visHorizon;
}

/* --- 2-3 Starfield --- */

inline int32_t g_sf_u;  // nebula u offset (setupStarfield)
inline void starfieldRow(uint16_t *row, int y) {
  LevelSet &L = *g_L;
  rowPal(y, L);
  const int r = ((((int)floorf(y * 0.42f)) + 9) & 127) << 7;
  const int du = 108;
  int32_t u = g_sf_u;
  for (int x = 0; x < W; x++) {
    row[x] = PAL[((sky_T2[r + ((u >> 8) & 127)] >> 4) << 2) | (x & 3)];
    u += du;
  }
}

inline void setupStarfield(uint32_t tms, bool fresh) {
  LevelSet &L = LV_A;
  g_L = &L;
  g_sp = SpriteFlags{};
  FR.fla = 0;
  FR.hc[0] = 0x1d;
  FR.hc[1] = 0x5a;
  FR.hc[2] = 0x74;
  if (fresh) {
    std::memset(ROWA, 0, sizeof(ROWA));
    setSkyRows([](float t, int) { return mix(C_(0x020309), C_(0x080a1c), t); });
    setRows(HAZE, [](float t, int) { return 256 * t; });
    L.n = 16;
    for (int k = 0; k < 16; k++) {
      const float e = clampf((k - 5) / 10.0f, 0, 1);
      setLevel(L, k, C_(0x4a2a74), e * e * 0.42f, 0.9f, 0);
    }
  }
  g_sf_u = (int32_t)floor(fmod(tms * 0.0009, 128) * 256 + 0.5);
  for (int l = 0; l < 3; l++) g_plx_off[l] = (float)fmod(tms * (l == 0 ? 1.3 : l == 1 ? 3.2 : 7.0) / 1000, 256);
  g_kernel = starfieldRow;
  g_sp.parallax = true;
}

/* --- 2-4 Candy / 2-5 Plasma (frame palettes) --- */

template <typename F> inline void buildFramePal(int n, F colFn) {
  for (int k = 0; k < n; k++) {
    const Col c = colFn(k);
    for (int yp = 0; yp < 4; yp++)
      for (int p = 0; p < 4; p++) {
        const int t = DITHER ? BAYER4[(yp << 2) + p] : 8;
        const int r5 = std::min(31, ((int)std::lround(c.r) + (t >> 1)) >> 3);
        const int g6 = std::min(63, ((int)std::lround(c.g) + (t >> 2)) >> 2);
        const int b5 = std::min(31, ((int)std::lround(c.b) + (t >> 1)) >> 3);
        g_fun.pal.PALF[(yp * n + k) * 4 + p] = swap565((uint16_t)((r5 << 11) | (g6 << 5) | b5));
      }
  }
}

inline int g_candy_off;
inline void candyRow(uint16_t *row, int y) {
  const int base = (y & 3) * 128;
  const int s0 = y + ((sky_SIN[(y + (g_tms >> 6)) & 255] * 7) >> 7) + g_candy_off;
  for (int x = 0; x < W; x++) row[x] = g_fun.pal.PALF[base + ((sky_CANDY_STR[(s0 + x) & 255] << 2) | (x & 3))];
}

inline void setupCandy(uint32_t tms, bool fresh) {
  g_sp = SpriteFlags{};
  FR.fla = 0;
  static const Col HUES[4] = {C_(0xc25b78), C_(0xd58b5c), C_(0x5b9a88), C_(0x5c6fb2)};
  if (fresh)
    buildFramePal(32, [&](int k) {
      const int h = k >> 3, s = k & 7;
      const Col c = HUES[h], nx = HUES[(h + 1) & 3];
      if (s < 4) return mix(scl(c, 1.08f), scl(c, 0.8f), s / 3.0f);
      return mix(scl(c, 0.8f), scl(nx, 0.8f), (s - 3) / 5.0f);
    });
  g_candy_off = (int)(tms * 0.007);
  g_kernel = candyRow;
}

inline int g_pl_t1, g_pl_t2, g_pl_t3, g_pl_off;
inline void plasmaRow(uint16_t *row, int y) {
  const int base = (y & 3) * 256;
  const int rowT = sky_SIN[(y * 2 + g_pl_t3) & 255] +
                   sky_SIN[((y >> 1) + (sky_SIN[(y + g_pl_t2) & 255] >> 2) + g_pl_t1) & 255] + 512 + g_pl_off;
  int a = g_pl_t1, b = y * 2 + g_pl_t2;
  for (int x = 0; x < W; x++) {
    const int v = sky_SIN[a & 255] + sky_SIN[b & 255] + rowT;
    row[x] = g_fun.pal.PALF[base + ((((v >> 3) & 63) << 2) | (x & 3))];
    a += 2;
    b += 3;
  }
}

inline void setupPlasma(uint32_t tms, bool fresh) {
  g_sp = SpriteFlags{};
  FR.fla = 0;
  static const Col KEYS6[6] = {C_(0x141a46), C_(0x1d5e86), C_(0x3e9f98), C_(0xe4c07a), C_(0xd4655a), C_(0x6a2c6e)};
  if (fresh)
    buildFramePal(64, [&](int k) {
      const float f = k / 64.0f * 6;
      const int i = (int)floorf(f);
      const float t = f - i;
      const float s = t * t * (3 - 2 * t);
      return scl(mix(KEYS6[i % 6], KEYS6[(i + 1) % 6], s), 0.9f);
    });
  g_pl_t1 = (int)((tms >> 5) & 255);
  g_pl_t2 = (int)((tms >> 6) & 255);
  // reference: (tms * 3 >> 7) & 255 — ToInt32(tms*3), arithmetic >>7
  g_pl_t3 = (int)((int32_t)(uint32_t)((uint64_t)tms * 3u) >> 7) & 255;
  g_pl_off = (int)(tms >> 4);
  g_kernel = plasmaRow;
}

/* --- 2-6 Lava lamp --- */

inline void lavaRow(uint16_t *row, int y) {
  LevelSet &L = *g_L;
  rowPal(y, L);
  for (int i = 0; i < 6; i++) {
    if (y < g_fun.lava.ya[i] || y > g_fun.lava.yb[i]) continue;  // gy < 3 there
    const long gy = lroundExpNeg(256, powf((y - g_fun.lava.cy[i]) / (g_fun.lava.sg[i] * 1.3f), 2.0f));
    if (gy < 3) continue;
    const uint32_t gyi = (uint32_t)gy;
    const uint8_t *g = &g_fun.lava.GXB[i * 240];
    uint32_t *acc = g_fun.lava.ACC;
    const int xb = g_fun.lava.xb[i];
    for (int x = g_fun.lava.xa[i]; x < xb; x++) acc[x] += (uint32_t)g[x] * gyi;  // GXB is 0 outside
  }
  rowDB(y, 1);
  // 4 pixels per step so the dither phase (x & 3) and DB[x & 3] are constants
  uint32_t *acc = g_fun.lava.ACC;
  auto px = [&](int x, int32_t db, int p) __attribute__((always_inline)) {
    int f = (int)(acc[x] >> 8) + db;
    acc[x] = 0;
    if (f > 1023) f = 1023;
    row[x] = PAL[sky_LAVA_LV[f] | p];
  };
  const int32_t d0 = DB[0], d1 = DB[1], d2 = DB[2], d3 = DB[3];
  for (int x = 0; x < W; x += 4) {
    px(x, d0, 0);
    px(x + 1, d1, 1);
    px(x + 2, d2, 2);
    px(x + 3, d3, 3);
  }
}

inline void setupLava(uint32_t tms, bool fresh) {
  LevelSet &L = LV_A;
  g_L = &L;
  g_sp = SpriteFlags{};
  FR.fla = 0;
  FR.hc[0] = 0xff;
  FR.hc[1] = 0xd8;
  FR.hc[2] = 0x90;
  if (fresh) {
    std::memset(ROWA, 0, sizeof(ROWA));
    setSkyRows([](float t, int) { return mix(C_(0x1c0513), C_(0x4c0f22), powf(t, 1.3f)); });
    setRows(HAZE, [](float t, int) { return 256 * 0.35f * t; });
    L.n = 16;
    setLevel(L, 0, {0, 0, 0}, 0, 0, 1);
    for (int k = 1; k <= 5; k++) setLevel(L, k, C_(0xff4a1e), 0.04f * k, 0, 1);
    setLevel(L, 6, mix(C_(0x5a1020), C_(0xc0301c), 0.5f), 1, 0, 0);
    setLevel(L, 7, mix(C_(0x8a1c1c), C_(0xe0461e), 0.75f), 1, 0, 0);
    static const uint32_t RAMP[8] = {0xe0461e, 0xec5a22, 0xf67028, 0xfc8a32, 0xffa03e, 0xffb54e, 0xffc864, 0xffd884};
    for (int k = 0; k < 8; k++) setLevel(L, 8 + k, C_(RAMP[k]), 1, 0.45f, 0);
    // lavaRow expects a cleared ACC (and clears it after each row); the shared union
    // held another background's data until now
    std::memset(g_fun.lava.ACC, 0, sizeof(g_fun.lava.ACC));
  }
  const double t = tms / 1000.0;
  constexpr double TAU = 2 * M_PI;
  for (int i = 0; i < 6; i++) {
    const float bx = sky_BLOBS[i][0], ph = sky_BLOBS[i][1], s = sky_BLOBS[i][2], per = sky_BLOBS[i][3],
                ph2 = sky_BLOBS[i][4];
    // sine arguments reduced to one turn in double (a float of millis() loses them within days)
    const float cx = bx + 16 * sinf((float)fmod(t / per * 2.7 + ph2, TAU));
    g_fun.lava.cy[i] = 120 + 92 * sinf((float)fmod(t / per * TAU / 3 + ph, TAU));
    g_fun.lava.sg[i] = s;
    // Columns more than 2.6 s from cx are 0 (255 e^-6.76 < 0.3), rows more than
    // 2.2 * 1.3 s from cy give gy < 3 (256 e^-4.84 < 2.1): skip their exp.
    const int xa = clampi((int)floorf(cx - 2.6f * s), 0, 240), xb = clampi((int)ceilf(cx + 2.6f * s) + 1, 0, 240);
    g_fun.lava.xa[i] = (int16_t)xa;
    g_fun.lava.xb[i] = (int16_t)xb;
    const float ry = 2.2f * s * 1.3f, cyi = g_fun.lava.cy[i];
    g_fun.lava.ya[i] = (int16_t)clampi((int)floorf(cyi - ry), -1, 240);
    g_fun.lava.yb[i] = (int16_t)clampi((int)ceilf(cyi + ry), -1, 240);
    uint8_t *g = &g_fun.lava.GXB[i * 240];
    std::memset(g, 0, 240);
    for (int x = xa; x < xb; x++) g[x] = (uint8_t)lroundExpNeg(255, powf((x - cx) / s, 2.0f));
  }
  g_kernel = lavaRow;
}

/* --- 2-7 Ocean dusk --- */

inline float g_ocean_wox, g_ocean_woy;

inline void oceanRow(uint16_t *row, int y) {
  const int HY = 150, SX = 196, SY = 153;
  if (y < HY) {
    LevelSet &L = LV_A;
    rowPal(y, L);
    planeRow(g_P1, y);
    rowMJ(y, 3);
    const int r = PR_ROW, du = PR_DU, dy = y - SY;
    int32_t u = PR_U, d = SX * SX + dy * dy, dd = 1 - 2 * SX;
    for (int x = 0; x < W; x++) {
      int32_t i = (d * MJ[x & 3]) >> 11;
      if (i > 2047) i = 2047;
      const int k = LC[sky_T2[r + ((u >> 8) & 127)]];
      const int g = GL[i];
      row[x] = PAL[(g > 20 || !k ? g : k) | (x & 3)];
      d += dd;
      dd += 2;
      u += du;
    }
  } else {
    LevelSet &L = LV_B;
    rowPal(y, L);
    const float dist = y - HY + 0.7f, z = 28 / dist;
    const int du = (int)std::lround(std::min(1.5f * z, 9.0f) * 256);
    const int v = (int)floorf(z * 420 + g_ocean_woy);
    const int r = (v & 127) << 7;
    int32_t u = (int32_t)std::lround((g_ocean_wox - 120 * du / 256.0f) * 256);
    const float w = 4 + 0.75f * (y - HY);
    const int inv = (int)std::lround(64 / w * 256);
    int pxs = (128 << 8) - SX * inv;
    for (int x = 0; x < W; x++) {
      const int t = sky_T2[r + ((u >> 8) & 127)];
      int pi = pxs >> 8;
      if (pi < 0) pi = 0;
      else if (pi > 255) pi = 255;
      const int lv = LW_OCEAN[(t >> 4) | sky_OC_PW[pi]];
      row[x] = PAL[lv | (x & 3)];
      u += du;
      pxs += inv;
    }
  }
}

inline void setupOcean(uint32_t tms, bool fresh) {
  LevelSet &LA = LV_A, &LB = LV_B;
  g_sp = SpriteFlags{};
  FR.fla = 0;
  const int HY = 150;
  static const float SK_X[5] = {0, 0.42f, 0.72f, 0.9f, 1.0f};
  static const Col SK_C[5] = {C_(0x18204e), C_(0x4b437e), C_(0xb8698a), C_(0xec9a7c), C_(0xf8bc80)};
  FR.hc[0] = 0xff;
  FR.hc[1] = 0xb3;
  FR.hc[2] = 0x8a;
  if (fresh) {
    std::memset(ROWA, 0, sizeof(ROWA));
    setSkyRows([&](float, int y) {
      if (y < HY) {
        const float x = y / float(HY);
        Col c = SK_C[4];
        if (x <= SK_X[0])
          c = SK_C[0];
        else if (x >= SK_X[4])
          c = SK_C[4];
        else
          for (int i = 1; i < 5; i++)
            if (x <= SK_X[i]) {
              const float t = (x - SK_X[i - 1]) / (SK_X[i] - SK_X[i - 1]);
              c = mix(SK_C[i - 1], SK_C[i], t);
              break;
            }
        return c;
      }
      const float d = (y - HY) / 90.0f;
      return mix(C_(0xd99078), mix(C_(0x3a2c5a), C_(0x141433), clampf(d * 1.2f, 0, 1)), clampf(powf(d, 0.55f), 0, 1));
    });
    setRows(HAZE, [&](float, int y) {
      return y < HY ? 256 * powf(y / float(HY), 3) : 256 * powf(clampf(1 - (y - HY) / 50.0f, 0, 1), 2);
    });
    LA.n = 16;
    for (int k = 0; k < 8; k++) setLevel(LA, k, C_(0xffcf8e), k / 7.0f, 0, 0);
    for (int k = 0; k < 8; k++) setLevel(LA, 8 + k, mix(C_(0x6a4a7c), C_(0x8a5a86), k / 7.0f), 0.12f + 0.5f * k / 7.0f, 1, 0);
    buildGL(3, 8, 0, GLOW_OCEAN, 0);
    for (int t = 0; t < 256; t++) {
      const float c = smoothf(0.62f, 0.95f, t / 255.0f);
      LC[t] = c < 0.08f ? 0 : (uint8_t)((8 + std::min(7, (int)floorf(c * 8))) << 2);
    }
    LB.n = 16;
    for (int k = 0; k < 8; k++) setLevel(LB, k, mix(C_(0x0e0c24), C_(0x584676), powf(k / 7.0f, 1.3f)), 1, 0.85f, 0);
    for (int k = 0; k < 4; k++) setLevel(LB, 8 + k, mix(C_(0xe7875e), C_(0xffc78a), k / 3.0f), 0.55f + 0.15f * k, 0.2f, 0);
    for (int k = 0; k < 4; k++) setLevel(LB, 12 + k, mix(C_(0xffd9a0), C_(0xfff4dc), k / 3.0f), 0.8f + 0.06f * k, 0, 0);
  }
  g_P1 = plane(128, 128, 0.34, 0.5, 400, fmod(tms * 0.0012, 128), 0, 0.15);
  g_ocean_wox = (float)fmod(tms * 0.0016, 128);
  g_ocean_woy = -(float)fmod(tms * 0.0032, 128);  // only its texture row mod 128 is used
  g_L = &LA;
  g_kernel = oceanRow;
}

/* --- 2-8 Bokeh --- */

struct BokehDisc {
  int x, y;
  uint8_t r, base;
  int p, inv;
};
inline BokehDisc g_bkd[15];

inline void bokehRow(uint16_t *row, int y) {
  LevelSet &L = *g_L;
  rowPal(y, L);
  uint8_t *rowi = g_fun.bokeh.ROWI;
  for (int di = 0; di < 15; di++) {
    const BokehDisc &d = g_bkd[di];
    const int dy = y - d.y;
    if (dy <= -(int)d.r || dy >= (int)d.r) continue;
    const int hw = (int)floorf(sqrtf(float(d.r * d.r - dy * dy)));
    int xa = d.x - hw, xb = d.x + hw;
    if (xa < 0) xa = 0;
    if (xb > 239) xb = 239;
    int dd2 = (xa - d.x) * (xa - d.x) + dy * dy, inc = 2 * (xa - d.x) + 1;
    for (int x = xa; x <= xb; x++) {
      int q = (dd2 * d.inv) >> 8;
      if (q > 255) q = 255;
      const int v = sky_BOK_P[d.p + q];
      if (v) rowi[x] = CMB[(rowi[x] << 4) | (d.base + v - 1)];
      dd2 += inc;
      inc += 2;
    }
  }
  for (int x = 0; x < W; x++) {
    row[x] = PAL[(rowi[x] << 2) | (x & 3)];
    rowi[x] = 0;
  }
}

inline void setupBokeh(uint32_t tms, bool fresh) {
  LevelSet &L = LV_A;
  g_L = &L;
  g_sp = SpriteFlags{};
  FR.fla = 0;
  if (fresh) {
    std::memset(HAZE, 0, sizeof(HAZE));
    std::memset(ROWA, 0, sizeof(ROWA));
    setSkyRows([](float t, int) {
      if (t <= 0.55f) return mix(C_(0x0a0e1d), C_(0x1b1330), t / 0.55f);
      return mix(C_(0x1b1330), C_(0x2b1427), (t - 0.55f) / 0.45f);
    });
    L.n = 16;
    setLevel(L, 0, {0, 0, 0}, 0, 0, 1);
    static const Col HC[3] = {C_(0xffc46b), C_(0xff7a8f), C_(0x5cc8d6)};
    for (int h = 0; h < 3; h++)
      for (int i = 1; i <= 4; i++) setLevel(L, h * 4 + i, HC[h], 0.1f + 0.1f * i, 0, 1);
    for (int i = 0; i < 3; i++) setLevel(L, 13 + i, C_(0xffe9cc), 0.45f + 0.12f * i, 0, 1);
    // bokehRow expects a cleared ROWI (and clears it after each row); the shared union
    // held another background's data until now
    std::memset(g_fun.bokeh.ROWI, 0, sizeof(g_fun.bokeh.ROWI));
  }
  for (int i = 0; i < 15; i++) {
    const float bx = sky_DISCS[i][0], by = sky_DISCS[i][1];
    const int r = (int)sky_DISCS[i][2];
    const int hue = (int)sky_DISCS[i][3], cls = (int)sky_DISCS[i][4];
    const float vy = sky_DISCS[i][5], ph = sky_DISCS[i][6], w = sky_DISCS[i][7];
    const float span = 240 + 2 * r;
    // time terms reduced in double (a float of millis() loses them within days)
    const float yf = (float)fmod(fmod(by - tms * (double)vy / 1000, span) + span, span) - r;
    const float sn = sinf((float)fmod(tms * (double)w + ph, 2 * M_PI));
    g_bkd[i] = {(int)std::lround(bx + 14 * sn), (int)std::lround(yf), (uint8_t)r,
                (uint8_t)(hue * 4 + 1), cls * 256, (int)std::lround(65536.0f / float(r * r))};
  }
  g_kernel = bokehRow;
}

inline void setupFun(int fun, uint32_t tms) {
  const bool fresh = static_fresh(100 + fun, 0.0f);  // static tables (and the shared union) to rebuild
  switch (fun) {
    case FUN_AURORA: setupAurora(tms, fresh); break;
    case FUN_SYNTHWAVE: setupSynth(tms, fresh); break;
    case FUN_STARFIELD: setupStarfield(tms, fresh); break;
    case FUN_CANDY: setupCandy(tms, fresh); break;
    case FUN_PLASMA: setupPlasma(tms, fresh); break;
    case FUN_LAVA: setupLava(tms, fresh); break;
    case FUN_OCEAN: setupOcean(tms, fresh); break;
    case FUN_BOKEH: setupBokeh(tms, fresh); break;
  }
}

/* --- per-row average colour (for blending font glyphs against the background) --- */

inline uint8_t ROWAVG[240][3];
inline void trackRowAvg(uint16_t *row, int y) {
  uint32_t sr = 0, sg = 0, sb = 0;
  int n = 0;
  for (int x = 0; x < W; x += 8) {
    const uint16_t c = get565(row, x);
    sr += (c >> 11) & 31;
    sg += (c >> 5) & 63;
    sb += c & 31;
    n++;
  }
  ROWAVG[y][0] = (uint8_t)((sr * 255) / (31 * n));
  ROWAVG[y][1] = (uint8_t)((sg * 255) / (63 * n));
  ROWAVG[y][2] = (uint8_t)((sb * 255) / (31 * n));
}

}  // namespace impl

/* =====================================================================
   Public API
   ===================================================================== */

// Set up one animation frame. Call once per frame, before rendering any row of it.
// tms = millis(); frameMs = 1000/fps (used by the lightning schedule); cond = a Cond
// index; el = sun elevation in degrees (Home Assistant sun.sun).
inline void begin(int cond, float el, uint32_t tms, uint32_t frameMs) {
  impl::bootConsts();
  impl::g_tms = tms;
  impl::g_pc_L = nullptr;
  impl::setupSky(cond, el, tms, frameMs);
  impl::g_strip_next = 0;
}
// Set up a fun background instead of the weather sky.
inline void begin_fun(int fun, uint32_t tms) {
  impl::bootConsts();
  impl::g_tms = tms;
  impl::g_pc_L = nullptr;
  impl::setupFun(fun, tms);
  impl::g_strip_next = 0;
}

// The strip this page lambda call is responsible for (0, 60, 120 or 180). The display
// calls each page lambda once per strip, in order; begin()/begin_fun() realign the
// counter at the start of every frame.
inline int next_strip() {
  const int y = impl::g_strip_next;
  impl::g_strip_next = (y + impl::STRIP) % impl::H;
  return y;
}

// Realign the strip counter to the first strip without setting up a frame.
// begin()/begin_fun() do this themselves; clockui::begin_frame() also calls this
// so the counter stays aligned for frames that draw no sky (solid analog
// designs), where begin()/begin_fun() are never invoked.
inline void reset_strip() { impl::g_strip_next = 0; }

// Render one row (0..239) of the current frame into buf (240 x uint16, display byte
// order), sprites included, and track its average colour. Push it with:
//   it.draw_pixels_at(0, y, 240, 1, (const uint8_t *)buf, COLOR_BITNESS_565, true);
inline void render_row(uint16_t *buf, int y) {
  if (impl::g_kernel) impl::g_kernel(buf, y);
  impl::render_sprites_row(buf, y);
  impl::trackRowAvg(buf, y);
}

// render_row, except that columns [x0, x1) may be left unrendered: their
// content is undefined (the caller covers them — the round analog dials).
// The weather kernels skip them but for the columns the row average samples
// (the fun backgrounds render the whole row); every other column, and the
// row average behind text_bg(), are identical to render_row's (the sprites
// only blend into the pixel they write).
inline void render_row_except(uint16_t *buf, int y, int x0, int x1) {
  if (x0 < x1) {
    impl::g_skip0 = x0;
    impl::g_skip1 = x1;
  }
  if (impl::g_kernel) impl::g_kernel(buf, y);
  impl::g_skip0 = impl::g_skip1 = impl::W;
  impl::render_sprites_row(buf, y);
  impl::trackRowAvg(buf, y);
}

// Background colour at row y (for blending ESPHome font glyphs against the
// background, which only supports a fixed background colour per print call).
inline void text_bg(int y, uint8_t &r, uint8_t &g, uint8_t &b) {
  y = impl::clampi(y, 0, 239);
  r = impl::ROWAVG[y][0];
  g = impl::ROWAVG[y][1];
  b = impl::ROWAVG[y][2];
}

}  // namespace sky