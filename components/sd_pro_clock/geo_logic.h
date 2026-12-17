// geo_logic.h — the pure parts of the IP-geolocation fallback (geo.h):
// the ip-api.com response parser, the persisted-form conversion, the
// POSIX offset sign, the low-precision sun elevation and the 60 s / 0.1 deg
// hold of the fallback elevation. No FreeRTOS, lwIP or ESPHome includes, so
// tests/test_geo_logic.cpp builds it on the host.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>

namespace geo {

// One lookup result.
struct Saved {
  int32_t valid;     // 0 = no lookup has succeeded yet
  int32_t offset_s;  // UTC offset in seconds, east positive, DST included
  float lat, lon;    // degrees
};

// Its persisted form: the sd-pro-clock.yaml global geo_saved, an int[4] with
// restore_value (flash is written only when the value changes). A plain int[4]
// (not Saved) so the value already restored from flash keeps its layout:
//   [0] valid, [1] offset_s, [2] lat x 1e4, [3] lon x 1e4
inline Saved from_store(const int *g) { return Saved{g[0], g[1], (float) g[2] / 1e4f, (float) g[3] / 1e4f}; }
inline void to_store(const Saved &s, int *g) {
  g[0] = s.valid;
  g[1] = s.offset_s;
  g[2] = (int) lroundf(s.lat * 1e4f);
  g[3] = (int) lroundf(s.lon * 1e4f);
}

// POSIX timezone offsets are positive WEST of UTC: UTC+10 (offset +36000,
// POSIX "<+10>-10") is std_offset_seconds = -36000; non-hour offsets
// (+19800 UTC+5:30, +20700 UTC+5:45) carry over exactly.
inline int32_t posix_offset(int32_t offset_s) { return -offset_s; }

namespace logic {

// Decimal number ("-33.8688") without strtod, ending at ',' or '}' (spaces
// allowed before it); nullptr when the text is not such a number (exponents,
// a truncated body, garbage). Very long digit runs overflow to inf, which the
// range checks reject.
inline const char *parse_num(const char *p, float &out) {
  bool neg = false;
  if (*p == '-') {
    neg = true;
    p++;
  }
  if (*p < '0' || *p > '9') return nullptr;
  float v = 0;
  while (*p >= '0' && *p <= '9') v = v * 10 + (float) (*p++ - '0');
  if (*p == '.') {
    p++;
    if (*p < '0' || *p > '9') return nullptr;
    float scale = 0.1f;
    for (; *p >= '0' && *p <= '9'; p++, scale *= 0.1f) v += (float) (*p - '0') * scale;
  }
  const char *e = p;
  while (*e == ' ') e++;
  if (*e != ',' && *e != '}') return nullptr;
  out = neg ? -v : v;
  return p;
}

// The value after "key": in the flat JSON object; nullptr when absent.
inline const char *field(const char *json, const char *key) {
  const char *p = strstr(json, key);
  if (p == nullptr) return nullptr;
  p += strlen(key);
  while (*p == ' ') p++;
  return p;
}

}  // namespace logic

// The JSON body:
// {"status":"success","timezone":"Australia/Sydney","offset":39600,"lat":-33.87,"lon":151.21}
// (timezone is requested but not needed: the clock applies the fixed offset).
// False unless status is "success" and offset/lat/lon are valid: a whole
// number of minutes within UTC-14..UTC+14, |lat| <= 90, |lon| <= 180.
inline bool parse_body(const char *body, Saved &out) {
  using namespace logic;
  const char *s = field(body, "\"status\":");
  if (s == nullptr || strncmp(s, "\"success\"", 9) != 0) return false;
  const char *o = field(body, "\"offset\":");
  const char *la = field(body, "\"lat\":");
  const char *lo = field(body, "\"lon\":");
  float off, lat, lon;
  if (o == nullptr || la == nullptr || lo == nullptr) return false;
  if (!parse_num(o, off) || !parse_num(la, lat) || !parse_num(lo, lon)) return false;
  if (!(off >= -14 * 3600 && off <= 14 * 3600)) return false;  // also rejects NaN/inf
  const int32_t off_i = (int32_t) off;
  if ((float) off_i != off || off_i % 60 != 0) return false;
  if (!(lat >= -90 && lat <= 90) || !(lon >= -180 && lon <= 180)) return false;
  out = Saved{1, off_i, lat, lon};
  return true;
}

// The whole HTTP/1.x response (NUL-terminated, possibly truncated at the
// receive cap): status 200, then the body after the blank line.
inline bool parse_response(const char *buf, Saved &out) {
  if (strncmp(buf, "HTTP/1.", 7) != 0 || buf[7] == 0 || strncmp(buf + 8, " 200", 4) != 0) return false;
  const char *body = strstr(buf, "\r\n\r\n");
  return body != nullptr && parse_body(body + 4, out);
}

// ---- sun elevation (low-precision solar position, well within 0.5 deg) ------
// Astronomical Almanac approximation: days since J2000.0 -> mean anomaly and
// longitude -> ecliptic longitude -> right ascension / declination; GMST from
// the UT day fraction (the 360-degree-per-day term reduced exactly, so float
// precision holds); elevation from the hour angle at the given latitude. No
// refraction (geometric elevation).
inline float sun_elevation(time_t utc, float lat_deg, float lon_deg) {
  constexpr float D2R = 0.017453292f;
  const int64_t s = (int64_t) utc - 946728000;  // seconds since 2000-01-01 12:00 UTC
  int64_t days = s / 86400;
  int64_t rem = s % 86400;
  if (rem < 0) {
    rem += 86400;
    days -= 1;
  }
  const float f = (float) rem / 86400.0f;  // UT day fraction since noon
  const float d = (float) days + f;
  const float g = fmodf(357.529f + 0.98560028f * d, 360.0f) * D2R;      // mean anomaly
  const float q = fmodf(280.459f + 0.98564736f * d, 360.0f);            // mean longitude
  const float L = (q + 1.915f * sinf(g) + 0.020f * sinf(2 * g)) * D2R;  // ecliptic longitude
  const float e = (23.439f - 0.00000036f * d) * D2R;                    // obliquity
  const float ra = atan2f(cosf(e) * sinf(L), cosf(L));                  // radians
  const float dec = asinf(sinf(e) * sinf(L));
  // GMST = 280.46061837 + 360.98564736629 * d (deg); 360 * whole days drops out
  const float gmst = fmodf(280.46061837f + 360.0f * f + 0.98564736629f * d, 360.0f);
  const float ha = (gmst + lon_deg) * D2R - ra;  // local hour angle
  const float lat = lat_deg * D2R;
  const float se = sinf(lat) * sinf(dec) + cosf(lat) * cosf(dec) * cosf(ha);
  return asinf(se < -1 ? -1 : (se > 1 ? 1 : se)) / D2R;
}

// ---- the fallback elevation as the sky sees it ------------------------------
// The sky caches its time-invariant work keyed on the exact bits of look.el,
// so a value that changed every 100 ms tick would rebuild the sky every
// frame. The fallback is therefore recomputed at most every 60 s, rounded to
// 0.1 deg, and held in between (the sun moves <= 0.25 deg per minute).
struct ElHold {
  bool have{false};
  uint32_t at_ms{0};
  float el{0};
};
inline float held_elevation(ElHold &h, uint32_t now_ms, time_t utc, float lat, float lon) {
  if (!h.have || now_ms - h.at_ms >= 60000) {
    h.have = true;
    h.at_ms = now_ms;
    h.el = roundf(sun_elevation(utc, lat, lon) * 10.0f) / 10.0f;
  }
  return h.el;
}

}  // namespace geo
