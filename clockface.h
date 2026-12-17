// Helpers for the clock face pages.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "analog.h"
#include "esphome/components/font/font.h"
#include "sky.h"

// Home Assistant weather states ("partlycloudy", "clear-night", ...) as display text.
inline std::string pretty_condition(const std::string &state) {
  static const char *const MAP[][2] = {
      {"clear-night", "Clear"},     {"cloudy", "Cloudy"},        {"exceptional", "Extreme"},
      {"fog", "Fog"},               {"hail", "Hail"},            {"lightning", "Lightning"},
      {"lightning-rainy", "Storms"}, {"partlycloudy", "Partly cloudy"}, {"pouring", "Pouring"},
      {"rainy", "Rain"},            {"snowy", "Snow"},           {"snowy-rainy", "Sleet"},
      {"sunny", "Sunny"},           {"windy", "Windy"},          {"windy-variant", "Windy"},
  };
  for (const auto &m : MAP)
    if (state == m[0]) return m[1];
  return state;
}

namespace clockui {

// ---- forecast rows ----------------------------------------------------------
// The Home Assistant template sensor (ha/clock-forecast.yaml) stores the
// weather.get_forecasts results as pipe-separated rows of semicolon-separated
// fields on the sensor's `daily` / `hourly` attributes; empty field = not
// provided ("hidden, not faked").
//   daily rows:  datetime;condition;tmax;tmin;temp;rain_probability;rain_mm
//   hourly rows: datetime;condition;temp
struct FcRow {
  char dt[25];
  int cond;     // sky::Cond, or -1 when unknown
  short v[5];   // daily: tmax, tmin, temp, rain_prob, rain_mm; hourly: temp
  uint8_t has;  // bit per field present
};

inline int cond_from_state(const char *s) {
  static const char *const NAMES[] = {"sunny",       "clear-night", "partlycloudy", "cloudy",          "fog",
                                      "rainy",       "pouring",     "snowy",         "snowy-rainy",     "hail",
                                      "lightning",   "lightning-rainy", "windy",     "windy-variant",   "exceptional"};
  if (!s || !*s) return -1;
  for (int i = 0; i < 15; i++) {
    if (strcmp(s, NAMES[i]) != 0) continue;
    if (i == 13) return sky::COND_WINDY;        // windy-variant shares the windy sky/icon
    if (i == 14) return sky::COND_EXCEPTIONAL;  // exceptional is last here, index 13 in sky::Cond
    return i;
  }
  return -1;
}

// Weekday (0 = Sunday) from an ISO "YYYY-MM-DD..." string (Hinnant's algorithm).
inline int weekday_from_iso(const char *dt) {
  const int y = (dt[0] - '0') * 1000 + (dt[1] - '0') * 100 + (dt[2] - '0') * 10 + (dt[3] - '0');
  const int m = (dt[5] - '0') * 10 + (dt[6] - '0');
  const int d = (dt[8] - '0') * 10 + (dt[9] - '0');
  int yy = y, mm = m;
  if (mm < 3) {
    mm += 12;
    yy -= 1;
  }
  const int era = (yy >= 0 ? yy : yy - 399) / 400;
  const unsigned yoe = (unsigned)(yy - era * 400);
  const unsigned doy = (unsigned)((153 * (mm - 3) + 2) / 5 + d - 1);
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  const long days = (long)era * 146097 + doe - 719468;  // days since 1970-01-01 (Thursday)
  return (int)(((days % 7) + 7 + 4) % 7);
}

// True when dt starts with a full "YYYY-MM-DD" date. Guards the pages against
// truncated or empty datetime fields (the strlen check keeps every read inside
// the current row's NUL-terminated string, never stale bytes from a previous
// parse).
inline bool valid_iso_date(const char *dt) {
  if (strlen(dt) < 10) return false;
  for (int i = 0; i < 4; i++)
    if (dt[i] < '0' || dt[i] > '9') return false;
  if (dt[4] != '-' || dt[7] != '-') return false;
  for (int i = 5; i <= 6; i++)
    if (dt[i] < '0' || dt[i] > '9') return false;
  for (int i = 8; i <= 9; i++)
    if (dt[i] < '0' || dt[i] > '9') return false;
  return true;
}

// Parse forecast attribute rows. Returns the number of rows parsed.
inline int parse_fc(const char *s, FcRow *rows, int max_rows, int nfields) {
  if (!s) return 0;
  int n = 0;
  while (*s && n < max_rows) {
    // one row until '|' or end
    const char *e = strchr(s, '|');
    const size_t len = e ? (size_t)(e - s) : strlen(s);
    FcRow &r = rows[n];
    r.cond = -1;
    r.has = 0;
    r.dt[0] = 0;
    memset(r.v, 0, sizeof(r.v));  // a missing field reads 0, never a previous parse's value
    const char *p = s;
    const char *end = s + len;
    for (int f = 0; f < nfields && p < end; f++) {
      const char *fs = p;
      while (p < end && *p != ';') p++;
      const size_t fl = (size_t)(p - fs);
      if (p < end) p++;  // step over ';'
      if (fl == 0) continue;  // missing field
      if (f == 0) {
        const size_t c = fl < sizeof(r.dt) - 1 ? fl : sizeof(r.dt) - 1;
        memcpy(r.dt, fs, c);
        r.dt[c] = 0;
      } else if (f == 1) {
        char buf[20];
        const size_t c = fl < sizeof(buf) - 1 ? fl : sizeof(buf) - 1;
        memcpy(buf, fs, c);
        buf[c] = 0;
        r.cond = cond_from_state(buf);
      } else {
        // A rounded integer (ha/clock-forecast.yaml); a ".ddd" tail is tolerated
        // and truncated. Anything else ("nan", "unknown", "12abc") stays unset.
        const char *fe = fs + fl;
        char *ne = nullptr;
        const long v = strtol(fs, &ne, 10);
        const char *q = ne;
        if (q != fs) {
          while (q < fe && *q >= '0' && *q <= '9') q++;  // digits a libc may leave after an overflow
          if (q < fe && *q == '.')
            for (q++; q < fe && *q >= '0' && *q <= '9';) q++;
        }
        if (q == fs || q != fe) continue;
        r.v[f - 2] = (short)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
        r.has |= (uint8_t)(1 << (f - 2));
      }
    }
    n++;
    if (!e) break;
    s = e + 1;
  }
  return n;
}

// ---- the shared "look" snapshot ---------------------------------------------
// Filled by the interval lambda once per tick (it has the entity references);
// the page lambdas and begin_frame() read it.
struct Look {
  int face{3};         // Clock face select index: 0 Digital, 1 Analog, 2 Weather, 3 Cycle, 4 Dashboard
  int render_as{0};    // page actually shown: 0 digital, 1 analog, 2 weather, 3 dashboard
  int bg{0};           // Background select: 0 = Weather sky, 1..8 = fun (index+1), 9 = Shuffle every hour
  int no_data_fun{0};  // no-data fallback fun index 0..7
  bool icon_white{false};
  int wlayout{0};      // Weather layout: 0 = A, 1 = B, 2 = C
  int design{0};       // Analog design 0..5
  int around{0};       // round dials: 0 = Weather sky, 1 = Black
  bool hour12{false};
  bool fahrenheit{false};
  // weather
  bool has_weather{false};
  float temp{0}, humidity{0}, wind{0};
  int cond{-1};
  float el{0};  // sun elevation (degrees)
  // time
  bool time_valid{false};
  int hour{0}, minute{0}, dow{0}, date{1}, mon{0};
  // forecast
  FcRow daily[3];
  int ndaily{0};
  FcRow hourly[8];
  int nhourly{0};
  // frame timing
  uint32_t tms{0};
  uint32_t frame_ms{125};  // 8 fps, the Animation default (the 100 ms interval derives it every tick)
  // user brightness (day-time value remembered across night dimming; NVS-
  // persisted in clockweb/bright — the loop loads it on its first tick, falling
  // back to the default below, and saves it debounced. The loop enforces it
  // from its first tick. The ALWAYS_ON cold boot comes up at 100% (the light
  // component's own default); the loop must NOT adopt that as a user change.)
  int user_brightness{70};  // owner default 2026-12-15; capped at webui_logic::kBrightnessCap
};
inline Look look;

// "Shuffle every hour": a stable per-hour pick from the 8 fun backgrounds.
inline uint32_t mix32(uint32_t x) {
  x ^= x >> 16;
  x *= 0x7feb352d;
  x ^= x >> 15;
  x *= 0x846ca68b;
  x ^= x >> 16;
  return x;
}
inline int shuffle_fun(int hour, int date) { return (int)(mix32((uint32_t)hour * 2654435761u + (uint32_t)date * 40503u) & 7u); }

// Set up the sky (or fun background) for the frame about to be rendered.
// Called by the interval lambda right before display update; the page lambdas
// then pull rows from sky::render_row().
inline void begin_frame() {
  // Keep the strip counter aligned even when this frame draws no sky (solid
  // analog designs never call sky::begin/begin_fun).
  sky::reset_strip();
  const uint32_t tms = look.tms;
  if (look.render_as == 1) {  // analog
    if (analog::design_uses_sky(look.design, look.around, look.has_weather)) {
      if (look.has_weather)
        sky::begin(look.cond >= 0 ? look.cond : sky::COND_CLOUDY, look.el, tms, look.frame_ms);
      else  // only 3-5 shows the sky without weather data
        sky::begin(sky::COND_CLEAR_NIGHT, -18, 0, 1000);  // calm static night sky, no motion
    }
    return;
  }
  // digital / weather
  int fun = -1;
  if (look.bg == 9)
    fun = shuffle_fun(look.hour, look.date);
  else if (look.bg >= 1 && look.bg <= 8)
    fun = look.bg - 1;
  if (fun >= 0) {
    sky::begin_fun(fun, tms);
    return;
  }
  if (!look.has_weather) {
    sky::begin_fun(look.no_data_fun, tms);  // no-data fallback background
    return;
  }
  sky::begin(look.cond >= 0 ? look.cond : sky::COND_CLOUDY, look.el, tms, look.frame_ms);
}

// True when a TextAlign::CENTER print at y in font f can put a pixel into the
// strip rows [y0, y0 + 60). The page lambdas run once per strip and pixels
// outside the strip are clipped one by one, so the pages skip the other prints.
// Bounds cover every glyph (and the full-height box of a missing glyph), so no
// pixel inside the strip is lost.
// The bounds are cached per font (fonts are static objects, so the pointer
// identifies one); a font past the cache's 8 slots is scanned on every call.
inline bool text_in_strip(esphome::font::Font *f, int y, int y0) {
  struct Ext {
    const esphome::font::Font *f;
    int lo, hi;
  };
  static Ext cache[8];
  static int ncache = 0;
  int k = 0;
  while (k < ncache && cache[k].f != f) k++;
  int lo, hi;
  if (k < ncache) {
    lo = cache[k].lo;
    hi = cache[k].hi;
  } else {
    lo = 0;
    hi = f->get_height();
    for (const auto &g : f->get_glyphs()) {
      if (g.offset_y < lo) lo = g.offset_y;
      if (g.offset_y + g.height > hi) hi = g.offset_y + g.height;
    }
    if (ncache < 8) cache[ncache++] = Ext{f, lo, hi};
  }
  const int ys = y - f->get_height() / 2;  // Display::get_text_bounds, CENTER_VERTICAL
  return ys + hi > y0 && ys + lo < y0 + 60;
}

// True when the analog design shows an animated sky right now.
inline bool analog_animated() {
  // (3-5 without weather data shows a static night sky)
  return look.has_weather && analog::design_uses_sky(look.design, look.around, look.has_weather);
}

// The analog face context of the current look. page_analog renders with it
// and the pacing interval's change check prepares with it, so the two always
// agree on what the face shows.
inline analog::Ctx analog_ctx() {
  analog::Ctx ctx;
  ctx.hour = look.hour;
  ctx.minute = look.minute;
  ctx.dow = look.dow;      // 0 = Sunday, as analog.h expects
  ctx.date = look.date;
  ctx.mon = look.mon;      // 0-based month
  ctx.has_weather = look.has_weather;
  ctx.temp = look.temp;    // already in the display unit (the interval converts)
  ctx.cond = look.cond;    // < 0: blend_row draws no icon
  ctx.around = look.around;
  ctx.icon_white = look.icon_white;
  return ctx;
}

inline constexpr const char *DAY_NAMES[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};

}  // namespace clockui