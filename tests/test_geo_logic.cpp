// tests/test_geo_logic.cpp — host-side tests for geo_logic.h (the pure parts
// of the IP-geolocation timezone/location fallback, geo.h).
//
// Pure logic, no ESPHome/IDF. Build and run it from the project root (this
// host has no g++; zig's bundled clang is the compiler — `zig` is on PATH or
// under ~/.cache/uv/archive-v0/*/ziglang/):
//   zig c++ -std=gnu++20 -Wall -Wextra -fsanitize=undefined -I. -Icomponents/sd_pro_clock \
//       tests/test_geo_logic.cpp -o /tmp/tgl && /tmp/tgl
// Add `-target x86-linux-musl -static` (drop -fsanitize) for a 32-bit build
// (32-bit long and pointers, like the clock).
//
// Prints "N checks passed" and returns 0 on success; prints each failed check
// and returns 1 otherwise.

#include "geo_logic.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

using namespace geo;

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

static void check_near(int line, double got, double want, double tol) {
  ++g_checks;
  if (!(std::fabs(got - want) <= tol)) {
    ++g_fail;
    std::printf("FAIL line %d  got %.4f, expected %.4f +/- %.4f\n", line, got, want, tol);
  }
}
#define CHECK_NEAR(got, want, tol) check_near(__LINE__, (got), (want), (tol))

static bool body_ok(const char *body, Saved &out) {
  out = Saved{-1, -1, -1, -1};
  return parse_body(body, out);
}

// ------------------------------------------------------------------ parser

static void test_parser_valid() {
  Saved s;
  CHECK(body_ok(
      "{\"status\":\"success\",\"timezone\":\"Australia/Sydney\",\"offset\":39600,\"lat\":-33.8688,\"lon\":151.209}",
      s));
  CHECK_EQ(s.valid, 1);
  CHECK_EQ(s.offset_s, 39600);
  CHECK_NEAR(s.lat, -33.8688, 1e-4);
  CHECK_NEAR(s.lon, 151.209, 1e-4);

  // negative and non-hour offsets, field order, spaces, integer lat/lon
  CHECK(body_ok("{ \"lon\": -74, \"lat\": 40, \"offset\": -18000, \"status\": \"success\" }", s));
  CHECK_EQ(s.offset_s, -18000);
  CHECK_NEAR(s.lat, 40, 1e-6);
  CHECK_NEAR(s.lon, -74, 1e-6);
  CHECK(body_ok("{\"status\":\"success\",\"offset\":19800,\"lat\":28.61,\"lon\":77.21}", s));  // UTC+5:30
  CHECK_EQ(s.offset_s, 19800);
  CHECK(body_ok("{\"status\":\"success\",\"offset\":20700,\"lat\":27.7,\"lon\":85.3}", s));  // UTC+5:45
  CHECK_EQ(s.offset_s, 20700);
  CHECK(body_ok("{\"status\":\"success\",\"offset\":0,\"lat\":0,\"lon\":0}", s));
  CHECK_EQ(s.offset_s, 0);
  // range limits are inclusive
  CHECK(body_ok("{\"status\":\"success\",\"offset\":50400,\"lat\":90,\"lon\":180}", s));
  CHECK(body_ok("{\"status\":\"success\",\"offset\":-50400,\"lat\":-90,\"lon\":-180}", s));

  // full HTTP response
  const char *resp =
      "HTTP/1.1 200 OK\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: 87\r\n"
      "Access-Control-Allow-Origin: *\r\n\r\n"
      "{\"status\":\"success\",\"timezone\":\"Europe/Berlin\",\"offset\":3600,\"lat\":52.52,\"lon\":13.405}";
  CHECK(parse_response(resp, s));
  CHECK_EQ(s.offset_s, 3600);
  CHECK_NEAR(s.lat, 52.52, 1e-4);
  CHECK(parse_response("HTTP/1.0 200 OK\r\n\r\n{\"status\":\"success\",\"offset\":3600,\"lat\":1,\"lon\":2}", s));
}

static void test_parser_reject() {
  Saved s;
  // 'fail' status (ip-api answers e.g. {"status":"fail","message":"private range"})
  CHECK(!body_ok("{\"status\":\"fail\",\"message\":\"private range\"}", s));
  CHECK(!body_ok("{\"status\":\"fail\",\"offset\":3600,\"lat\":1,\"lon\":2}", s));
  CHECK(!body_ok("{\"status\":\"successful\",\"offset\":3600,\"lat\":1,\"lon\":2}", s));  // needs the closing quote
  CHECK_EQ(s.valid, -1);  // out untouched on failure

  // missing fields
  CHECK(!body_ok("{\"offset\":3600,\"lat\":1,\"lon\":2}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"lat\":1,\"lon\":2}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":3600,\"lon\":2}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":3600,\"lat\":1}", s));
  CHECK(!body_ok("", s));
  CHECK(!body_ok("{}", s));

  // truncated bodies (the receive cap / a dropped connection)
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":3600,\"lat\":52.5,\"lon\":13.4", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":3600,\"lat\":52.5,\"lon\":", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":36", s));
  CHECK(!body_ok("{\"status\":\"succ", s));

  // non-whole-minute, fractional, out-of-range, overflowing offsets
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":3601,\"lat\":1,\"lon\":2}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":3600.5,\"lat\":1,\"lon\":2}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":50460,\"lat\":1,\"lon\":2}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":-50460,\"lat\":1,\"lon\":2}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":2147483647,\"lat\":1,\"lon\":2}", s));
  const std::string huge = "{\"status\":\"success\",\"offset\":" + std::string(400, '9') + ",\"lat\":1,\"lon\":2}";
  CHECK(!body_ok(huge.c_str(), s));  // the digit run overflows to inf
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":inf,\"lat\":1,\"lon\":2}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":NaN,\"lat\":1,\"lon\":2}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":3.6e3,\"lat\":1,\"lon\":2}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":\"3600\",\"lat\":1,\"lon\":2}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":-,\"lat\":1,\"lon\":2}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":3600.,\"lat\":1,\"lon\":2}", s));

  // out-of-range / garbage lat, lon
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":0,\"lat\":90.1,\"lon\":0}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":0,\"lat\":-90.1,\"lon\":0}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":0,\"lat\":0,\"lon\":180.5}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":0,\"lat\":0,\"lon\":-181}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":0,\"lat\":1e2,\"lon\":0}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":0,\"lat\":null,\"lon\":0}", s));
  CHECK(!body_ok("{\"status\":\"success\",\"offset\":0,\"lat\":12abc,\"lon\":0}", s));
  const std::string long_lat = "{\"status\":\"success\",\"offset\":0,\"lat\":" + std::string(500, '1') + ",\"lon\":0}";
  CHECK(!body_ok(long_lat.c_str(), s));

  // hostile / oversized: a large body of junk, keys inside junk, binary bytes
  std::string junk(4000, 'A');
  CHECK(!body_ok(junk.c_str(), s));
  junk += "\"status\":\"success\"";
  CHECK(!body_ok(junk.c_str(), s));  // no offset/lat/lon
  std::string bin = "{\"status\":\"success\",\"offset\":\x01\x02\xff,\"lat\":1,\"lon\":2}";
  CHECK(!body_ok(bin.c_str(), s));
  CHECK_EQ(s.valid, -1);

  // HTTP layer
  const char *body = "{\"status\":\"success\",\"offset\":3600,\"lat\":1,\"lon\":2}";
  CHECK(!parse_response((std::string("HTTP/1.1 404 Not Found\r\n\r\n") + body).c_str(), s));
  CHECK(!parse_response((std::string("HTTP/1.1 429 Too Many Requests\r\n\r\n") + body).c_str(), s));
  CHECK(!parse_response((std::string("HTTP/1.1 200 OK\r\nX: y\r\n") + body).c_str(), s));  // no blank line
  CHECK(!parse_response((std::string("HTTP/2 200\r\n\r\n") + body).c_str(), s));
  CHECK(!parse_response((std::string("ICY 200 OK\r\n\r\n") + body).c_str(), s));
  CHECK(!parse_response("", s));
  CHECK(!parse_response("HTTP/1.", s));
  CHECK(!parse_response("HTTP/1.1", s));
  CHECK(!parse_response("HTTP/1.1 200 OK\r\n\r\n", s));
  CHECK(!parse_response("HTTP/1.1 200 OK\r\n\r\n{\"status\":\"success\",\"offset\":3600,\"lat\":1,\"lo", s));
}

// ------------------------------------------------------------------ storage + sign

static void test_store_and_sign() {
  int g[4] = {0, 0, 0, 0};
  CHECK_EQ(from_store(g).valid, 0);
  to_store(Saved{1, 19800, -33.8688f, 151.2093f}, g);
  CHECK_EQ(g[0], 1);
  CHECK_EQ(g[1], 19800);
  CHECK_EQ(g[2], -338688);
  CHECK_EQ(g[3], 1512093);
  const Saved s = from_store(g);
  CHECK_EQ(s.valid, 1);
  CHECK_EQ(s.offset_s, 19800);
  CHECK_NEAR(s.lat, -33.8688, 1e-4);
  CHECK_NEAR(s.lon, 151.2093, 1e-4);
  to_store(Saved{1, -50400, -90.0f, -180.0f}, g);
  CHECK_EQ(from_store(g).offset_s, -50400);
  CHECK_NEAR(from_store(g).lon, -180.0, 1e-4);

  // POSIX sign: positive = west. UTC+10 "<+10>-10" -> -36000.
  CHECK_EQ(posix_offset(36000), -36000);
  CHECK_EQ(posix_offset(-18000), 18000);
  CHECK_EQ(posix_offset(19800), -19800);
  CHECK_EQ(posix_offset(20700), -20700);
  CHECK_EQ(posix_offset(0), 0);
}

// ------------------------------------------------------------------ sun

struct SunRef {
  const char *what;
  int64_t utc;
  float lat, lon;
  float el;  // NOAA solar-position algorithm (independent, full precision), no refraction
};

static void test_sun() {
  static const SunRef REF[] = {
      {"equinox noon equator", 1774008420, 0.0f, 0.0f, 89.88f},
      {"polar night Longyearbyen", 1797850800, 78.22f, 15.65f, -11.66f},
      {"London solstice noon", 1782043320, 51.48f, 0.0f, 61.96f},
      {"Sydney summer noon", 1797472200, -33.87f, 151.21f, 79.48f},
      {"New York July afternoon", 1783195200, 40.71f, -74.01f, 48.43f},
      {"Tokyo midnight", 1797519600, 35.68f, 139.69f, -76.75f},
      {"Quito near sunrise", 1788261300, -0.18f, -78.47f, 0.24f},
      {"McMurdo midnight sun", 1797854400, -77.85f, 166.67f, 11.57f},
  };
  for (const auto &r : REF) {
    const float got = sun_elevation((time_t) r.utc, r.lat, r.lon);
    ++g_checks;
    if (!(std::fabs(got - r.el) <= 0.5f)) {
      ++g_fail;
      std::printf("FAIL sun %s: got %.3f, expected %.2f +/- 0.5\n", r.what, got, r.el);
    }
  }
  // polar night: the sun stays below the horizon all day at 78 N on Dec 21
  float mx = -90;
  for (int m = 0; m < 1440; m += 10) {
    const float e = sun_elevation((time_t) (1797811200 + m * 60), 78.22f, 15.65f);
    if (e > mx) mx = e;
  }
  CHECK(mx < -10.5f && mx > -13.0f);
  // the equinox noon maximum on the equator is ~90 deg (within the day's sweep)
  mx = -90;
  for (int m = 0; m < 1440; m++) {
    const float e = sun_elevation((time_t) (1773964800 + m * 60), 0.0f, 0.0f);
    if (e > mx) mx = e;
  }
  CHECK(mx > 89.4f && mx <= 90.0f);
  // pre-2000 timestamps go through the negative-remainder path
  CHECK_NEAR(sun_elevation((time_t) 946684800 - 86400 * 7, 0.0f, 0.0f),
             sun_elevation((time_t) 946684800 - 86400 * 7 + 60, 0.0f, 0.0f), 0.3);
  CHECK(std::isfinite(sun_elevation((time_t) 0, 89.9f, 179.9f)));
}

// ------------------------------------------------------------------ hold

static void test_hold() {
  const float lat = 51.48f, lon = 0.0f;
  const time_t t0 = 1782043320;  // London solstice noon
  ElHold h;
  const float e0 = held_elevation(h, 1000, t0, lat, lon);
  CHECK(h.have);
  CHECK_NEAR(e0, std::round(sun_elevation(t0, lat, lon) * 10) / 10, 1e-4);
  CHECK_NEAR(e0 * 10, std::round(e0 * 10), 1e-3);  // quantised to 0.1 deg
  // held (bit-identical) for 60 s although the time moves on
  for (uint32_t ms = 1100; ms < 61000; ms += 100) {
    const float e = held_elevation(h, ms, t0 + (ms - 1000) / 1000 + 3000, lat, lon);
    if (std::memcmp(&e, &e0, sizeof(e)) != 0) {
      CHECK(false);
      break;
    }
  }
  // recomputed at 60 s
  const time_t t1 = t0 + 3 * 3600;  // 15:02 UTC: much lower
  const float e1 = held_elevation(h, 61000, t1, lat, lon);
  CHECK_NEAR(e1, std::round(sun_elevation(t1, lat, lon) * 10) / 10, 1e-4);
  CHECK(e1 < e0 - 5);
  CHECK_EQ(h.at_ms, 61000u);
  // millis() wrap: still 60 s apart in unsigned arithmetic
  ElHold w;
  held_elevation(w, 0xFFFFF000u, t0, lat, lon);
  const float before = w.el;
  CHECK_EQ(held_elevation(w, 0xFFFFF000u + 59999u, t1, lat, lon), before);
  CHECK(held_elevation(w, 0xFFFFF000u + 60000u, t1, lat, lon) != before);
  // reset (the YAML clears `have` while Home Assistant's value is used):
  // 1 ms after the last recompute (at_ms wrapped to 55904), so only the reset
  // can force this recompute
  CHECK_EQ(w.at_ms, 55904u);
  w.have = false;
  CHECK_NEAR(held_elevation(w, 55905u, t0, lat, lon), e0, 1e-4);
}

int main() {
  test_parser_valid();
  test_parser_reject();
  test_store_and_sign();
  test_sun();
  test_hold();
  if (g_fail) {
    std::printf("%d of %d checks FAILED\n", g_fail, g_checks);
    return 1;
  }
  std::printf("%d checks passed\n", g_checks);
  return 0;
}
