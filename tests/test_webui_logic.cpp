// tests/test_webui_logic.cpp — host-side tests for webui_logic.h (stage 5, task 2a).
//
// Pure logic, no ESPHome/IDF. Build and run with a plain host compiler:
//   g++ -std=c++17 -I. tests/test_webui_logic.cpp -o /tmp/twl && /tmp/twl
//
// Prints "N checks passed" and returns 0 on success; prints each failed check
// and returns 1 otherwise.

#include "webui_logic.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

using namespace webui_logic;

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

static void check_str(int line, const std::string &got, const std::string &want) {
  ++g_checks;
  if (got != want) {
    ++g_fail;
    std::printf("FAIL line %d\n  got:      \"%s\"\n  expected: \"%s\"\n", line,
                got.c_str(), want.c_str());
  }
}
#define CHECK_STR(got, want) check_str(__LINE__, (got), (want))

// --------------------------------------------------------------- passwords

static void test_password() {
  // Length boundaries: 7 short, 8 ok, 64 ok, 65 long.
  CHECK_EQ(validate_password("1234567", 7), 1);
  CHECK_EQ(validate_password("12345678", 8), 0);
  CHECK_EQ(validate_password(std::string(64, 'a').c_str(), 64), 0);
  CHECK_EQ(validate_password(std::string(65, 'a').c_str(), 65), 2);

  // Empty string is too short.
  CHECK_EQ(validate_password("", 0), 1);

  // Each banned char, at first / last / middle position.
  const std::string banned("@:/ ");
  for (char b : banned) {
    std::string first = std::string(1, b) + "abcdefg";   // 8 chars
    std::string last = std::string("abcdefg") + b;       // 8 chars
    std::string mid = std::string("abcd") + b + "efgh";  // 10 chars
    CHECK_EQ(validate_password(first.c_str(), first.size()), 3);
    CHECK_EQ(validate_password(last.c_str(), last.size()), 3);
    CHECK_EQ(validate_password(mid.c_str(), mid.size()), 3);
  }

  // Length is checked BEFORE characters.
  std::string short_bad = "ab@cd";              // 5 chars, has '@' -> too_short
  CHECK_EQ(validate_password(short_bad.c_str(), short_bad.size()), 1);
  std::string long_bad = std::string(64, 'a') + "@";  // 65 chars, has '@' -> too_long
  CHECK_EQ(validate_password(long_bad.c_str(), long_bad.size()), 2);

  // Allowed specials (quote, backslash, punctuation) pass.
  CHECK_EQ(validate_password("a'b\"c\\de", 8), 0);
  CHECK_EQ(validate_password("!#$%&()*+", 9), 0);

  // UTF-8 bytes pass through (not banned).
  std::string utf8 = "pass\xC3\xA4word";  // 'ä' as 2 UTF-8 bytes, 10 bytes total
  CHECK_EQ(validate_password(utf8.c_str(), utf8.size()), 0);

  // Control bytes (0x00..0x1F, 0x7F) are banned: an embedded NUL would truncate
  // the NVS copy while S.auth keeps the full string. First / middle / last.
  const unsigned char ctrl[] = {0x00, 0x01, 0x09, 0x0A, 0x0D, 0x1B, 0x1F, 0x7F};
  for (unsigned char c : ctrl) {
    std::string first = std::string(1, (char) c) + "abcdefg";   // 8 bytes
    std::string mid = std::string("abcd") + (char) c + "efgh";  // 9 bytes
    std::string last = std::string("abcdefg") + (char) c;       // 8 bytes
    CHECK_EQ(validate_password(first.data(), first.size()), 3);
    CHECK_EQ(validate_password(mid.data(), mid.size()), 3);
    CHECK_EQ(validate_password(last.data(), last.size()), 3);
  }
  // Neighbours of the control ranges pass: '!' (0x21), '~' (0x7E), 0x80, 0xFF.
  CHECK_EQ(validate_password("!abcdefg", 8), 0);
  CHECK_EQ(validate_password("~abcdefg", 8), 0);
  CHECK_EQ(validate_password("\x80" "abcdefg", 8), 0);
  CHECK_EQ(validate_password("\xFF" "abcdefg", 8), 0);
  // Length still wins over characters: 7 bytes with a NUL is too_short.
  CHECK_EQ(validate_password(std::string("abc\0def", 7).data(), 7), 1);
}

// ----------------------------------------------------------------- lockout

static void test_lockout() {
  Lockout l{};
  CHECK_EQ(lockout_tries_left(l), 5);
  CHECK(!lockout_locked(l, 0));

  // 4 failures: not locked yet.
  for (uint32_t t = 1000; t <= 4000; t += 1000) lockout_on_failure(l, t);
  CHECK_EQ(lockout_tries_left(l), 1);
  CHECK(!lockout_locked(l, 4000));

  // 5th failure locks for 60 s.
  lockout_on_failure(l, 5000);
  CHECK_EQ(lockout_tries_left(l), 0);
  CHECK(lockout_locked(l, 5000));
  CHECK_EQ(lockout_retry_after_s(l, 5000), 60u);

  // fails stays capped at 5; an extra failure while locked is a no-op (no extension).
  lockout_on_failure(l, 5500);
  CHECK_EQ(lockout_tries_left(l), 0);
  CHECK(lockout_locked(l, 5500));
  CHECK_EQ(lockout_retry_after_s(l, 5500), 60u);  // 59500 ms remaining -> ceil 60 s

  // retry_after decrements as time passes.
  CHECK_EQ(lockout_retry_after_s(l, 10000), 55u);
  CHECK_EQ(lockout_retry_after_s(l, 35000), 30u);
  CHECK_EQ(lockout_retry_after_s(l, 64999), 1u);
  CHECK(lockout_locked(l, 64999));

  // Expiry: now past lock_until (5000+60000=65000) is not locked.
  CHECK(!lockout_locked(l, 65000));
  CHECK_EQ(lockout_retry_after_s(l, 65000), 0u);
  CHECK(!lockout_locked(l, 70000));

  // Success resets the counter and the lock.
  Lockout s{};
  for (uint32_t t = 0; t < 5000; t += 1000) lockout_on_failure(s, t);
  CHECK(lockout_locked(s, 4000));
  lockout_on_success(s);
  CHECK_EQ(lockout_tries_left(s), 5);
  CHECK(!lockout_locked(s, 4000));

  // After a lock EXPIRES, a new failure starts a fresh streak (not an instant re-lock).
  Lockout e{};
  for (uint32_t t = 0; t < 5000; t += 1000) lockout_on_failure(e, t);  // locks at t=4000..? see below
  // (loop above: failures at 0,1000,2000,3000,4000 -> 5th at 4000, lock_until=64000)
  CHECK(lockout_locked(e, 4000));
  CHECK(!lockout_locked(e, 64001));           // expired
  lockout_on_failure(e, 64001);               // one failure after expiry
  CHECK_EQ(lockout_tries_left(e), 4);         // fresh streak: 1 used, 4 left
  CHECK(!lockout_locked(e, 64001));

  // millis() wrap: lock near 0xFFFFFFFF, lock_until wraps past 0.
  Lockout w{};
  const uint32_t base = 0xFFFFFF00u;
  for (int i = 0; i < 5; ++i) lockout_on_failure(w, base + i);  // 5th at base+4, lock_until=base+4+60000 (wraps)
  CHECK(lockout_locked(w, 0xFFFFFFFFu));
  CHECK_EQ(lockout_retry_after_s(w, 0xFFFFFFFFu), 60u);
  // Just before the wrapped lock_until (0xE964) still locked; at/after it not.
  uint32_t until = w.lock_until_ms;  // = (0xFFFFFF04 + 60000) mod 2^32 = 0x0000E964
  CHECK_EQ(until, 0x0000E964u);
  CHECK(lockout_locked(w, until - 1));
  CHECK(!lockout_locked(w, until));
  CHECK(!lockout_locked(w, until + 1));
}

// ---------------------------------------------------------------- sessions

static void test_sessions() {
  Sessions s{};
  CHECK_EQ(sessions_count(s), 0);

  // Hex encoding is lowercase, 32 chars + NUL.
  uint8_t r[16];
  for (int i = 0; i < 16; ++i) r[i] = (uint8_t)i;  // 00 01 ... 0f
  char out[33];
  CHECK(sessions_issue(s, r, 1000, out));
  CHECK_STR(out, "000102030405060708090a0b0c0d0e0f");
  CHECK_EQ(out[32], '\0');
  CHECK_EQ(sessions_count(s), 1);
  CHECK_EQ(s.slots[0].issued_ms, 1000u);

  // Fill the remaining slots.
  for (int i = 1; i < 4; ++i) {
    for (int j = 0; j < 16; ++j) r[j] = (uint8_t)(i * 16 + j);
    CHECK(sessions_issue(s, r, 1000 + i, out));
  }
  CHECK_EQ(sessions_count(s), 4);

  // Lookup hit for each issued token.
  Sessions copy = s;
  for (int i = 0; i < 4; ++i) {
    CHECK_EQ(sessions_lookup(copy, copy.slots[i].token), i);
  }

  // Lookup miss / wrong length -> -1 (fast path), including prefix and 1-char-off.
  CHECK_EQ(sessions_lookup(s, "000102030405060708090a0b0c0d0e0"), -1);   // 31 chars
  CHECK_EQ(sessions_lookup(s, "000102030405060708090a0b0c0d0e0f0"), -1); // 33 chars
  CHECK_EQ(sessions_lookup(s, "000102030405060708090a0b0c0d0e0g"), -1);  // last char differs
  CHECK_EQ(sessions_lookup(s, "g00102030405060708090a0b0c0d0e0f"), -1);  // first char differs
  CHECK_EQ(sessions_lookup(s, ""), -1);

  // 5th issue evicts the OLDEST (slot 0, issued 1000).
  for (int j = 0; j < 16; ++j) r[j] = (uint8_t)0xFF;
  char out5[33];
  CHECK(sessions_issue(s, r, 9999, out5));
  CHECK_EQ(sessions_count(s), 4);
  CHECK_EQ(sessions_lookup(s, out5), 0);              // new token took the evicted slot
  CHECK_STR(s.slots[0].token, "ffffffffffffffffffffffffffffffff");
  CHECK_EQ(s.slots[0].issued_ms, 9999u);
  // The evicted original token is gone.
  Sessions chk = s;
  CHECK_EQ(sessions_lookup(chk, "000102030405060708090a0b0c0d0e0f"), -1);

  // Eviction tie -> lowest index evicted.
  Sessions t{};
  char a[33], b[33], c[33], d[33], e[33];
  uint8_t ra[16], rb[16], rc[16], rd[16], re[16];
  memset(ra, 0x11, 16); memset(rb, 0x22, 16); memset(rc, 0x33, 16);
  memset(rd, 0x44, 16); memset(re, 0x55, 16);
  sessions_issue(t, ra, 1000, a);  // slot 0 @1000
  sessions_issue(t, rb, 1000, b);  // slot 1 @1000 (tie)
  sessions_issue(t, rc, 2000, c);  // slot 2
  sessions_issue(t, rd, 3000, d);  // slot 3
  sessions_issue(t, re, 4000, e);  // evicts lowest-index oldest -> slot 0
  CHECK_EQ(sessions_lookup(t, a), -1);   // slot 0 evicted
  CHECK_EQ(sessions_lookup(t, b), 1);    // slot 1 kept (higher index of the tie)
  CHECK_EQ(sessions_lookup(t, e), 0);

  // revoke_all empties the table.
  sessions_revoke_all(s);
  CHECK_EQ(sessions_count(s), 0);
  CHECK_EQ(sessions_lookup(s, out5), -1);
  for (int i = 0; i < 4; ++i) CHECK_EQ(s.slots[i].token[0], '\0');
}

// ------------------------------------------------------------------ cookie

static void test_cookie() {
  // Single cookie.
  CHECK_STR(parse_cookie("session=abc123", "session"), "abc123");
  // Multiple cookies, various order and spacing.
  CHECK_STR(parse_cookie("a=1; session=xyz; b=2", "session"), "xyz");
  CHECK_STR(parse_cookie("session=xyz; a=1", "session"), "xyz");
  CHECK_STR(parse_cookie("  session =  xyz  ; a=1", "session"), "xyz");
  CHECK_STR(parse_cookie("a=1;b=2;session=last", "session"), "last");
  // Missing name.
  CHECK_STR(parse_cookie("a=1; b=2", "session"), "");
  CHECK_STR(parse_cookie("", "session"), "");
  // Malformed: no '='.
  CHECK_STR(parse_cookie("session", "session"), "");
  CHECK_STR(parse_cookie("nosep; session", "session"), "");
  // Empty value.
  CHECK_STR(parse_cookie("session=", "session"), "");
  CHECK_STR(parse_cookie("session=; a=1", "session"), "");
  // Name-prefix collision: "session" must NOT match "xsession".
  CHECK_STR(parse_cookie("xsession=NO; session=YES", "session"), "YES");
  CHECK_STR(parse_cookie("xsession=NO", "session"), "");
  CHECK_STR(parse_cookie("my.session=NO", "session"), "");
  // Value containing '=' is split on the first '=' only.
  CHECK_STR(parse_cookie("session=ab=cd", "session"), "ab=cd");
}

// -------------------------------------------------------------------- json

static void test_json_escape() {
  CHECK_STR(json_escape(""), "");
  CHECK_STR(json_escape("plain"), "plain");
  CHECK_STR(json_escape("quote\"here"), "quote\\\"here");
  CHECK_STR(json_escape("back\\slash"), "back\\\\slash");
  // Control chars -> \u00xx (lowercase hex).
  CHECK_STR(json_escape("\n"), "\\u000a");
  CHECK_STR(json_escape("\t"), "\\u0009");
  CHECK_STR(json_escape("\r"), "\\u000d");
  CHECK_STR(json_escape("\b"), "\\u0008");
  CHECK_STR(json_escape("\f"), "\\u000c");
  CHECK_STR(json_escape(std::string(1, '\x00')), "\\u0000");
  CHECK_STR(json_escape(std::string(1, '\x1f')), "\\u001f");
  // Printable ASCII and UTF-8 pass through.
  CHECK_STR(json_escape("a b!\"c"), "a b!\\\"c");
  CHECK_STR(json_escape("caf\xC3\xA9"), "caf\xC3\xA9");
  // Mixed.
  CHECK_STR(json_escape("a\"b\\c\nd"), "a\\\"b\\\\c\\u000ad");
}

static void test_json_builders() {
  CHECK_STR(json_ok(), "{\"ok\":true}");
  CHECK_STR(json_err("bad_request"), "{\"ok\":false,\"error\":\"bad_request\"}");
  CHECK_STR(json_err_tries_left("bad_credentials", 3),
            "{\"ok\":false,\"error\":\"bad_credentials\",\"tries_left\":3}");
  CHECK_STR(json_err_tries_left("bad_credentials", 0),
            "{\"ok\":false,\"error\":\"bad_credentials\",\"tries_left\":0}");
  CHECK_STR(json_err_retry_after("locked", 60),
            "{\"ok\":false,\"error\":\"locked\",\"retry_after_s\":60}");
  CHECK_STR(json_err_retry_after("rate_limited", 7),
            "{\"ok\":false,\"error\":\"rate_limited\",\"retry_after_s\":7}");
  CHECK_STR(json_err_field("bad_value", "bg"),
            "{\"ok\":false,\"error\":\"bad_value\",\"field\":\"bg\"}");
  CHECK_STR(json_err_field("bad_value", "night.from_min"),
            "{\"ok\":false,\"error\":\"bad_value\",\"field\":\"night.from_min\"}");
  CHECK_STR(json_ok_host("admin:pw@192.168.1.5"),
            "{\"ok\":true,\"host\":\"admin:pw@192.168.1.5\"}");
  // host is escaped (password may contain quote/backslash).
  CHECK_STR(json_ok_host("ad\"min\\x@1.2.3.4"),
            "{\"ok\":true,\"host\":\"ad\\\"min\\\\x@1.2.3.4\"}");
  CHECK_STR(json_ok_changed({"bg", "fps"}),
            "{\"ok\":true,\"changed\":[\"bg\",\"fps\"]}");
  CHECK_STR(json_ok_changed({"night.from_min"}),
            "{\"ok\":true,\"changed\":[\"night.from_min\"]}");
  CHECK_STR(json_ok_changed({}), "{\"ok\":true,\"changed\":[]}");
  CHECK_STR(json_ok_restarting(), "{\"ok\":true,\"restarting\":true}");
}

// ----------------------------------------------------------------- settings

static void test_validate_setting() {
  // Range fields: min, max, just-below, just-above.
  struct Rng { const char *f; long lo, hi; };
  const Rng rngs[] = {
    {"face", 0, 4}, {"bg", 0, 9}, {"no_data_fun", 0, 7}, {"wlayout", 0, 2},
    {"design", 0, 5}, {"around", 0, 1}, {"brightness", 0, kBrightnessCap},
    {"hour12", 0, 1}, {"fahrenheit", 0, 1}, {"night_rate", 0, 1},
    {"pause_dim", 0, 1}, {"icon_white", 0, 1},
    {"night.on", 0, 1}, {"night.from_min", 0, 1439}, {"night.to_min", 0, 1439},
    {"night.brightness", 0, kBrightnessCap}, {"cycle.show_for", 0, 3},
    {"cycle.faces.0", 0, 1}, {"cycle.faces.1", 0, 1},
    {"cycle.faces.2", 0, 1}, {"cycle.faces.3", 0, 1},
  };
  for (const Rng &r : rngs) {
    CHECK(validate_setting(r.f, r.lo));
    CHECK(validate_setting(r.f, r.hi));
    CHECK(!validate_setting(r.f, r.lo - 1));
    CHECK(!validate_setting(r.f, r.hi + 1));
  }

  // The owner cap is 80 (ruling 2026-12-15): pinned so changing it is a
  // deliberate act (the page sliders + the loop's enforcement key off it too).
  CHECK(kBrightnessCap == 80);

  // cycle.interval_s is an enum {5,10,15,30,60}.
  const long ok_intervals[] = {5, 10, 15, 30, 60};
  for (long v : ok_intervals) CHECK(validate_setting("cycle.interval_s", v));
  const long bad_intervals[] = {0, 1, 4, 6, 29, 31, 59, 61, 100, -5};
  for (long v : bad_intervals) CHECK(!validate_setting("cycle.interval_s", v));

  // fps is an enum {1,2,3,4,8} (the Animation select's options).
  const long ok_fps[] = {1, 2, 3, 4, 8};
  for (long v : ok_fps) CHECK(validate_setting("fps", v));
  const long bad_fps[] = {0, 5, 6, 7, 9, 10, 16, 24, -1, -8};
  for (long v : bad_fps) CHECK(!validate_setting("fps", v));

  // Unknown fields -> false.
  CHECK(!validate_setting("", 0));
  CHECK(!validate_setting("bogus", 1));
  CHECK(!validate_setting("Face", 0));       // case-sensitive
  CHECK(!validate_setting("cycle", 0));
  CHECK(!validate_setting("night", 0));
  CHECK(!validate_setting("cycle.faces.4", 0));  // out of range index
  CHECK(!validate_setting("cycle.faces", 0));
}

// The Animation select (sel_fps): option index <-> contract fps.
static void test_fps_mapping() {
  CHECK_EQ(kFpsCount, (size_t) 5);
  CHECK_EQ(kFpsDefault, 8);
  // restore_value compatibility: stored indexes 0..3 still mean 1..4 fps.
  CHECK_EQ(fps_from_index(0), 1);
  CHECK_EQ(fps_from_index(1), 2);
  CHECK_EQ(fps_from_index(2), 3);
  CHECK_EQ(fps_from_index(3), 4);
  CHECK_EQ(fps_from_index(4), 8);  // the appended option
  CHECK_EQ(fps_from_index(5), kFpsDefault);    // out of range -> default
  CHECK_EQ(fps_from_index((size_t) -1), kFpsDefault);
  CHECK_EQ(fps_to_index(1), 0);
  CHECK_EQ(fps_to_index(2), 1);
  CHECK_EQ(fps_to_index(3), 2);
  CHECK_EQ(fps_to_index(4), 3);
  CHECK_EQ(fps_to_index(8), 4);
  CHECK_EQ(fps_to_index(kFpsDefault), 4);  // default = the last option
  const long not_options[] = {0, 5, 6, 7, 9, -1};
  for (long v : not_options) CHECK_EQ(fps_to_index(v), -1);
  // round trip over every option, and validate_setting agrees with the table
  for (size_t i = 0; i < kFpsCount; i++) {
    CHECK_EQ(fps_to_index(fps_from_index(i)), (int) i);
    CHECK(validate_setting("fps", fps_from_index(i)));
  }
}

// ------------------------------------------------- json body parsing (task 3a)

static void test_json_get_number() {
  long v = 12345;
  // Accept: positive, negative, zero, whitespace around value and around body.
  CHECK(json_get_number("{\"bg\":42}", "bg", v));
  CHECK_EQ(v, 42L);
  CHECK(json_get_number("{\"bg\":-5}", "bg", v));
  CHECK_EQ(v, -5L);
  CHECK(json_get_number("{\"bg\":0}", "bg", v));
  CHECK_EQ(v, 0L);
  CHECK(json_get_number("{\"bg\": 42 }", "bg", v));
  CHECK_EQ(v, 42L);
  CHECK(json_get_number("  {\"bg\":42}\n", "bg", v));
  CHECK_EQ(v, 42L);
  // int64 boundaries (host long is 64-bit; LONG_MIN via the -2^63 edge).
  CHECK(json_get_number("{\"bg\":9223372036854775807}", "bg", v));
  CHECK_EQ(v, 9223372036854775807L);
  CHECK(json_get_number("{\"bg\":-9223372036854775808}", "bg", v));
  CHECK_EQ(v, (-9223372036854775807L - 1));
  // Reject: non-integers, quoted, overflow, malformed.
  CHECK(!json_get_number("{\"bg\":12.5}", "bg", v));
  CHECK(!json_get_number("{\"bg\":1e3}", "bg", v));
  CHECK(!json_get_number("{\"bg\":12.0}", "bg", v));
  CHECK(!json_get_number("{\"bg\":\"12\"}", "bg", v));
  CHECK(!json_get_number("{\"bg\":+1}", "bg", v));
  CHECK(!json_get_number("{\"bg\":007}", "bg", v));  // leading zero: not valid JSON
  CHECK(!json_get_number("{\"bg\":9223372036854775808}", "bg", v));  // overflow
  CHECK(!json_get_number("{\"bg\":-9223372036854775809}", "bg", v));
  CHECK(!json_get_number("{\"bg\":99999999999999999999}", "bg", v));
  CHECK(!json_get_number("{\"bg\":}", "bg", v));     // empty value
  CHECK(!json_get_number("{\"bg\":-}", "bg", v));
  CHECK(!json_get_number("{\"other\":1}", "bg", v));  // key absent
  CHECK(!json_get_number("[]", "bg", v));             // non-object top level
  CHECK(!json_get_number("42", "bg", v));
  CHECK(!json_get_number("{\"bg\":42", "bg", v));     // truncated
  CHECK(!json_get_number("{\"bg\":42} x", "bg", v));  // trailing garbage
  CHECK(!json_get_number("{\"bg\":1,}", "bg", v));    // trailing comma
  CHECK(!json_get_number("{\"bg\"1}", "bg", v));      // missing colon
  // Duplicate keys: first wins.
  CHECK(json_get_number("{\"bg\":1,\"bg\":2}", "bg", v));
  CHECK_EQ(v, 1L);
  // Exact key match (case, prefix).
  CHECK(!json_get_number("{\"BG\":1}", "bg", v));
  CHECK(!json_get_number("{\"xbg\":1}", "bg", v));
}

static void test_json_get_bool() {
  bool v = true;
  // Accept: only true/false literals, whitespace-tolerant.
  CHECK(json_get_bool("{\"x\":true}", "x", v));
  CHECK(v);
  CHECK(json_get_bool("{\"x\":false}", "x", v));
  CHECK(!v);
  CHECK(json_get_bool("{\"x\": true }", "x", v));
  CHECK(v);
  // Reject: 1/0, quoted, wrong case, malformed.
  CHECK(!json_get_bool("{\"x\":1}", "x", v));
  CHECK(!json_get_bool("{\"x\":0}", "x", v));
  CHECK(!json_get_bool("{\"x\":\"true\"}", "x", v));
  CHECK(!json_get_bool("{\"x\":\"TRUE\"}", "x", v));
  CHECK(!json_get_bool("{\"x\":True}", "x", v));
  CHECK(!json_get_bool("{\"x\":tru}", "x", v));
  CHECK(!json_get_bool("{\"x\":truex}", "x", v));
  CHECK(!json_get_bool("{\"y\":true}", "x", v));            // key absent
  CHECK(!json_get_bool("[true]", "x", v));                  // non-object top level
  CHECK(!json_get_bool("{\"x\":true", "x", v));             // truncated
  CHECK(!json_get_bool("{\"x\":true} junk", "x", v));       // trailing garbage
  // Duplicate keys: first wins.
  CHECK(json_get_bool("{\"x\":true,\"x\":false}", "x", v));
  CHECK(v);
}

static void test_json_get_string() {
  std::string v = "x";
  CHECK(json_get_string("{\"ssid\":\"net\"}", "ssid", v));
  CHECK_STR(v, "net");
  CHECK(json_get_string("{\"ssid\": \"a b\"}", "ssid", v));
  CHECK_STR(v, "a b");
  // Full escape decoding: \" \\ \/ \n \r \t (webui.h semantics, copied).
  CHECK(json_get_string("{\"s\":\"a\\\"b\\\\c\\/d\\ne\\rf\\tg\"}", "s", v));
  CHECK_STR(v, "a\"b\\c/d\ne\rf\tg");
  // \uXXXX decoding (BMP -> UTF-8).
  CHECK(json_get_string("{\"s\":\"\\u0041\\u00e9\"}", "s", v));
  CHECK_STR(v, "A\xC3\xA9");
  // Bad escape / unterminated string -> false.
  CHECK(!json_get_string("{\"s\":\"\\q\"}", "s", v));
  CHECK(!json_get_string("{\"s\":\"\\u00zz\"}", "s", v));
  CHECK(!json_get_string("{\"s\":\"unterminated}", "s", v));
  // Value must be a JSON string.
  CHECK(!json_get_string("{\"s\":1}", "s", v));
  CHECK(!json_get_string("{\"s\":true}", "s", v));
  CHECK(!json_get_string("{\"s\":null}", "s", v));
  CHECK(!json_get_string("{\"s\":{\"a\":1}}", "s", v));
  CHECK(!json_get_string("{\"t\":1}", "s", v));   // key absent
  CHECK(!json_get_string("[\"s\"]", "s", v));     // non-object top level
  // Duplicate keys: first wins.
  CHECK(json_get_string("{\"s\":\"a\",\"s\":\"b\"}", "s", v));
  CHECK_STR(v, "a");
  // Escaped keys decode before comparison.
  CHECK(json_get_string("{\"a\\\"b\":\"x\"}", "a\"b", v));
  CHECK_STR(v, "x");
  // Malformed bodies.
  CHECK(!json_get_string("{\"s\":}", "s", v));
  CHECK(!json_get_string("{\"s\":\"x\"}]", "s", v));   // trailing garbage
  CHECK(!json_get_string("{\"s\":\"x\",}", "s", v));  // trailing comma
}

static void test_json_get_object() {
  std::string v;
  // Raw source substring of the member value (for the restore route).
  CHECK(json_get_object("{\"version\":1,\"settings\":{\"bg\":3,\"night\":{\"on\":true}}}",
                        "settings", v));
  CHECK_STR(v, "{\"bg\":3,\"night\":{\"on\":true}}");
  // Inner whitespace preserved; whitespace outside the value excluded.
  CHECK(json_get_object("{\"settings\" : {\"bg\": 3} }", "settings", v));
  CHECK_STR(v, "{\"bg\": 3}");
  // Structural skip: brackets/braces inside strings do not confuse the walk.
  CHECK(json_get_object("{\"o\":{\"s\":\"}\"},\"x\":1}", "o", v));
  CHECK_STR(v, "{\"s\":\"}\"}");
  CHECK(json_get_object("{\"o\":{}}", "o", v));
  CHECK_STR(v, "{}");
  // Value must be an object.
  CHECK(!json_get_object("{\"o\":1}", "o", v));
  CHECK(!json_get_object("{\"o\":[1]}", "o", v));
  CHECK(!json_get_object("{\"o\":\"s\"}", "o", v));
  CHECK(!json_get_object("{\"t\":1}", "o", v));   // key absent
  CHECK(!json_get_object("[]", "o", v));          // non-object top level
  CHECK(!json_get_object("{\"o\":{\"a\":}", "o", v));       // truncated
  CHECK(!json_get_object("{\"o\":{\"a\":1}} x", "o", v));   // trailing garbage
  // Duplicate keys: FIRST occurrence decides (its type wins).
  CHECK(!json_get_object("{\"o\":1,\"o\":{\"a\":2}}", "o", v));
}

static void test_json_get_dotted() {
  long n = 0;
  bool b = false;
  const std::string night_body =
      "{\"night\":{\"on\":true,\"from_min\":1320,\"to_min\":360,\"brightness\":10}}";
  CHECK(json_get_dotted(night_body, "night.from_min", n));
  CHECK_EQ(n, 1320L);
  CHECK(json_get_dotted(night_body, "night.to_min", n));
  CHECK_EQ(n, 360L);
  CHECK(json_get_dotted(night_body, "night.brightness", n));
  CHECK_EQ(n, 10L);
  CHECK(json_get_dotted(night_body, "night.on", b));
  CHECK(b);
  // Arrays: access by numeric index.
  const std::string cyc =
      "{\"cycle\":{\"interval_s\":10,\"faces\":[true,false,true,true],\"show_for\":0}}";
  CHECK(json_get_dotted(cyc, "cycle.interval_s", n));
  CHECK_EQ(n, 10L);
  CHECK(json_get_dotted(cyc, "cycle.show_for", n));
  CHECK_EQ(n, 0L);
  CHECK(json_get_dotted(cyc, "cycle.faces.0", b));
  CHECK(b);
  CHECK(json_get_dotted(cyc, "cycle.faces.1", b));
  CHECK(!b);
  CHECK(json_get_dotted(cyc, "cycle.faces.3", b));
  CHECK(b);
  CHECK(!json_get_dotted(cyc, "cycle.faces.0", n));  // bool where int expected
  // Missing key / intermediate / one-level-too-deep.
  CHECK(!json_get_dotted(night_body, "night.x", n));
  CHECK(!json_get_dotted(night_body, "cycle.from_min", n));
  CHECK(!json_get_dotted(night_body, "night.on.deeper", n));
  CHECK(!json_get_dotted(night_body, "night.from_min.x", n));
  CHECK(!json_get_dotted(cyc, "cycle.faces.4", b));   // index out of range
  CHECK(!json_get_dotted(cyc, "cycle.faces.01", b));  // leading-zero index
  CHECK(!json_get_dotted(cyc, "cycle.faces.x", b));   // non-numeric index
  CHECK(!json_get_dotted(night_body, "night.on", n));   // bool where int expected
  CHECK(!json_get_dotted("{\"bg\":1}", "bg", b));        // int where bool expected
  // Malformed dotted paths.
  CHECK(!json_get_dotted(night_body, "", n));
  CHECK(!json_get_dotted(night_body, ".from_min", n));
  CHECK(!json_get_dotted(night_body, "night.", n));
  CHECK(!json_get_dotted(night_body, "night..on", n));
  // Malformed body / trailing garbage / non-object top level.
  CHECK(!json_get_dotted("{\"night\":{\"on\":true", "night.on", b));
  CHECK(!json_get_dotted("{\"night\":{\"on\":true}} junk", "night.on", b));
  CHECK(!json_get_dotted("[{\"on\":true}]", "night.on", b));
  // Duplicate keys: first wins (even across repeated containers).
  CHECK(json_get_dotted("{\"night\":{\"from_min\":1},\"night\":{\"from_min\":2}}",
                        "night.from_min", n));
  CHECK_EQ(n, 1L);
  // Object members are matched by exact key (even numeric-looking ones).
  CHECK(json_get_dotted("{\"0\":7}", "0", n));
  CHECK_EQ(n, 7L);
  // Whitespace tolerance.
  CHECK(json_get_dotted(" {\"night\" : {\"on\" : true}} ", "night.on", b));
  CHECK(b);
}

// json_settings_leaves checkers: order-insensitive leaf comparison, and an
// integration check that every leaf of a contract body passes validate_setting.
static void check_leaves(int line, const std::string &body,
                         const std::vector<std::pair<std::string, long>> &want) {
  ++g_checks;
  SettingsLeaves r = json_settings_leaves(body);
  if (!r.ok) {
    ++g_fail;
    std::printf("FAIL line %d: ok=false for \"%s\" (error_field=\"%s\")\n", line,
                body.c_str(), r.error_field.c_str());
    return;
  }
  auto got = r.leaves;
  std::sort(got.begin(), got.end());
  auto want_sorted = want;
  std::sort(want_sorted.begin(), want_sorted.end());
  if (got != want_sorted) {
    ++g_fail;
    std::printf("FAIL line %d: leaves mismatch for \"%s\"\n  got: ", line, body.c_str());
    for (const auto &e : got) std::printf("%s=%ld ", e.first.c_str(), e.second);
    std::printf("\n  want: ");
    for (const auto &e : want_sorted) std::printf("%s=%ld ", e.first.c_str(), e.second);
    std::printf("\n");
  }
}

// ok=true, exactly want_n leaves, and EVERY leaf passes validate_setting.
static void check_leaves_ok(int line, const std::string &body, size_t want_n) {
  ++g_checks;
  SettingsLeaves r = json_settings_leaves(body);
  if (!r.ok) {
    ++g_fail;
    std::printf("FAIL line %d: ok=false for contract body (error_field=\"%s\")\n", line,
                r.error_field.c_str());
    return;
  }
  ++g_checks;
  if (r.leaves.size() != want_n) {
    ++g_fail;
    std::printf("FAIL line %d: contract body has %zu leaves, want %zu\n", line,
                r.leaves.size(), want_n);
    return;
  }
  for (const auto &e : r.leaves) {
    ++g_checks;
    if (!validate_setting(e.first, e.second)) {
      ++g_fail;
      std::printf("FAIL line %d: leaf %s=%ld fails validate_setting\n", line,
                  e.first.c_str(), e.second);
    }
  }
}

// ok=false with error_field == want ("" = generic structural/shape error).
static void check_leaves_err(int line, const std::string &body, const std::string &want) {
  ++g_checks;
  SettingsLeaves r = json_settings_leaves(body);
  if (r.ok || r.error_field != want) {
    ++g_fail;
    std::printf("FAIL line %d: body \"%s\" -> ok=%d error_field=\"%s\", want ok=0 "
                "error_field=\"%s\"\n",
                line, body.c_str(), static_cast<int>(r.ok), r.error_field.c_str(),
                want.c_str());
  }
}

static void test_json_settings_leaves() {
  // Empty object: ok, no leaves.
  SettingsLeaves r = json_settings_leaves("{}");
  CHECK(r.ok);
  CHECK_EQ(r.leaves.size(), 0u);
  CHECK_STR(r.error_field, "");
  // Whitespace padding around the body.
  r = json_settings_leaves("  {\"bg\":1} \n");
  CHECK(r.ok);
  CHECK_EQ(r.leaves.size(), 1u);

  // The four realistic POST bodies from the brief.
  check_leaves(__LINE__, "{\"brightness\":42}", {{"brightness", 42}});
  check_leaves(__LINE__, "{\"fps\":8}", {{"fps", 8}});
  check_leaves(__LINE__, "{\"night\":{\"on\":true,\"from_min\":1320,\"to_min\":360,\"brightness\":10}}",
               {{"night.on", 1}, {"night.from_min", 1320}, {"night.to_min", 360},
                {"night.brightness", 10}});
  check_leaves(__LINE__, "{\"cycle\":{\"interval_s\":10,\"faces\":[true,false,true,true],\"show_for\":0}}",
               {{"cycle.interval_s", 10}, {"cycle.faces.0", 1}, {"cycle.faces.1", 0},
                {"cycle.faces.2", 1}, {"cycle.faces.3", 1}, {"cycle.show_for", 0}});
  check_leaves(__LINE__, "{\"face\":3,\"cycle\":{\"interval_s\":15,\"faces\":[true,true,true,true],"
                "\"show_for\":2}}",
               {{"face", 3}, {"cycle.interval_s", 15}, {"cycle.faces.0", 1},
                {"cycle.faces.1", 1}, {"cycle.faces.2", 1}, {"cycle.faces.3", 1},
                {"cycle.show_for", 2}});
  // Complete GET /api/settings shape as a POST subset: 23 leaves, all contract-valid.
  const std::string full =
      "{\"face\":3,\"cycle\":{\"interval_s\":15,\"faces\":[true,true,true,true],\"show_for\":2},"
      "\"bg\":1,\"no_data_fun\":2,\"icon_white\":false,\"wlayout\":0,\"design\":1,\"around\":0,"
      "\"fps\":3,\"night_rate\":true,\"pause_dim\":true,\"hour12\":false,\"fahrenheit\":false,"
      "\"brightness\":42,\"night\":{\"on\":true,\"from_min\":1320,\"to_min\":360,"
      "\"brightness\":10}}";
  check_leaves_ok(__LINE__, full, 23);

  // "around": the contract value is a JSON number 0/1 (GET emits it as one);
  // POST/restore still take old backups' booleans. Both flatten and validate.
  check_leaves(__LINE__, "{\"around\":1}", {{"around", 1}});
  check_leaves(__LINE__, "{\"around\":true}", {{"around", 1}});
  check_leaves(__LINE__, "{\"around\":false}", {{"around", 0}});
  CHECK(validate_setting("around", 0));
  CHECK(validate_setting("around", 1));
  CHECK(!validate_setting("around", 2));

  // Bool -> 1/0; negatives kept as-is (range rules are validate_setting's job).
  check_leaves(__LINE__, "{\"icon_white\":true,\"hour12\":false,\"bg\":-1}",
               {{"icon_white", 1}, {"hour12", 0}, {"bg", -1}});
  // Escaped keys decode before flattening.
  check_leaves(__LINE__, "{\"ni\\u0067ht\":{\"on\":true}}", {{"night.on", 1}});
  // Duplicate keys: first wins, per leaf name (incl. across repeated containers).
  check_leaves(__LINE__, "{\"bg\":1,\"bg\":2}", {{"bg", 1}});
  check_leaves(__LINE__, "{\"night\":{\"on\":true},\"night\":{\"on\":false,\"from_min\":7}}",
               {{"night.on", 1}, {"night.from_min", 7}});

  // Non-object top level / malformed / trailing garbage -> generic error.
  check_leaves_err(__LINE__, "[]", "");
  check_leaves_err(__LINE__, "42", "");
  check_leaves_err(__LINE__, "\"x\"", "");
  check_leaves_err(__LINE__, "null", "");
  check_leaves_err(__LINE__, "true", "");
  check_leaves_err(__LINE__, "{\"bg\":", "");
  check_leaves_err(__LINE__, "{\"bg\"}", "");
  check_leaves_err(__LINE__, "{\"bg\":1,}", "");
  check_leaves_err(__LINE__, "{\"bg\":1}}", "");
  check_leaves_err(__LINE__, "{\"bg\":1}{\"x\":2}", "");
  check_leaves_err(__LINE__, "{\"b", "");

  // String/null/non-integer values at leaf positions -> error_field = that leaf.
  check_leaves_err(__LINE__, "{\"name\":\"x\"}", "name");
  check_leaves_err(__LINE__, "{\"name\":\"a\\\"b\"}", "name");  // escapes decode, still a string
  check_leaves_err(__LINE__, "{\"bg\":null}", "bg");
  check_leaves_err(__LINE__, "{\"bg\":12.5}", "bg");
  check_leaves_err(__LINE__, "{\"x\":1e3}", "x");
  check_leaves_err(__LINE__, "{\"x\":12.0}", "x");
  check_leaves_err(__LINE__, "{\"night\":{\"on\":\"yes\"}}", "night.on");

  // Shapes beyond the contract -> generic error (error_field stays empty).
  check_leaves_err(__LINE__, "{\"faces\":[true]}", "");                    // array outside cycle.faces
  check_leaves_err(__LINE__, "{\"cycle\":{\"x\":[true]}}", "");
  check_leaves_err(__LINE__, "{\"night\":{\"on\":[true]}}", "");
  check_leaves_err(__LINE__, "{\"x\":{\"y\":1}}", "");                     // object under unknown key
  check_leaves_err(__LINE__, "{\"night\":{\"on\":true,\"z\":{\"y\":1}}}", "");  // >1 nesting level
  check_leaves_err(__LINE__, "{\"cycle\":{\"faces\":[true],\"meta\":{\"a\":1}}}", "");

  // Wrong-typed / malformed elements inside faces.
  check_leaves_err(__LINE__, "{\"cycle\":{\"faces\":[true,1,true,true]}}", "cycle.faces.1");
  check_leaves_err(__LINE__, "{\"cycle\":{\"faces\":[\"a\"]}}", "cycle.faces.0");
  check_leaves_err(__LINE__, "{\"cycle\":{\"faces\":[null]}}", "cycle.faces.0");
  check_leaves_err(__LINE__, "{\"cycle\":{\"faces\":[12.5]}}", "cycle.faces.0");
  check_leaves_err(__LINE__, "{\"cycle\":{\"faces\":[true,]}}", "");       // trailing comma: malformed
  check_leaves_err(__LINE__, "{\"cycle\":{\"faces\":[tru]}}", "");         // malformed literal

  // 5-element faces: flattened mechanically; validate_setting rejects index 4.
  r = json_settings_leaves("{\"cycle\":{\"faces\":[true,true,true,true,true]}}");
  CHECK(r.ok);
  CHECK_EQ(r.leaves.size(), 5u);
  CHECK(!validate_setting("cycle.faces.4", 1));
  // Empty faces array: legal, contributes no leaves.
  check_leaves(__LINE__, "{\"cycle\":{\"faces\":[]}}", {});
}

// ------------------------------------------------------- wifi join guards

static void test_wifi_join_validation() {
  // ---- validate_ssid: boundaries 0/1/32/33 (task 4 brief) ----
  CHECK(!validate_ssid(nullptr, 0));                 // empty is invalid
  CHECK(validate_ssid("a", 1));                      // 1 byte ok
  CHECK(validate_ssid(std::string(32, 'x').c_str(), 32));   // 32 bytes ok
  CHECK(!validate_ssid(std::string(33, 'x').c_str(), 33));  // 33 bytes too long

  // Every control byte, at first / middle / last position (0x00, 0x01, 0x1F,
  // 0x7F — the NUL case stands in for any embedded control byte).
  const unsigned char ctrl[] = {0x00, 0x01, 0x1F, 0x7F};
  for (unsigned char c : ctrl) {
    std::string first(1, (char)c); first += "abcdef";            // 7 bytes
    std::string mid = "abcd"; mid += (char)c; mid += "efgh";     // 9 bytes
    std::string last = std::string("abcdefg") + (char)c;         // 8 bytes
    CHECK(!validate_ssid(first.c_str(), first.size()));
    CHECK(!validate_ssid(mid.c_str(), mid.size()));
    CHECK(!validate_ssid(last.c_str(), last.size()));
  }
  // Embedded NUL via an explicit buffer (a \u0000 JSON escape decodes to this).
  const char nul_ssid[] = {'a', 'b', '\0', 'c', 'd'};
  CHECK(!validate_ssid(nul_ssid, 5));
  // Length is checked BEFORE characters: a 33-byte string with a control byte
  // is still just "too long" (false either way — the order only matters for
  // the distinction the tests pin: no out-of-bounds reads, no crash).
  std::string long_ctrl(33, 'a');
  long_ctrl[20] = '\n';
  CHECK(!validate_ssid(long_ctrl.c_str(), long_ctrl.size()));

  // Printable ASCII incl. space and punctuation passes; UTF-8 passes.
  CHECK(validate_ssid("my wifi", 7));
  CHECK(validate_ssid("net!@#$%^&*()", 13));
  const char utf8[] = {'n', 'e', 't', 'z', (char)0xC3, (char)0xA9, (char)0xE2, (char)0x82, (char)0xAC};
  CHECK(validate_ssid(utf8, 9));
  // 32 bytes of UTF-8 (multi-byte) is still 32 BYTES, not characters.
  std::string u32;
  while (u32.size() < 32) u32 += "\xC3\xA9";   // 16 x 2-byte chars = 32 bytes
  u32.resize(32);
  CHECK(validate_ssid(u32.c_str(), 32));
  u32 += "x";                                   // 33 bytes
  CHECK(!validate_ssid(u32.c_str(), u32.size()));

  // ---- validate_wifi_password: boundaries 7/8/63/64 + empty (task 4 brief) ----
  CHECK(validate_wifi_password(nullptr, 0));               // empty = open network, VALID
  CHECK(!validate_wifi_password("1234567", 7));            // 7 too short
  CHECK(validate_wifi_password("12345678", 8));            // 8 ok
  CHECK(validate_wifi_password(std::string(63, 'p').c_str(), 63));   // 63 ok
  CHECK(!validate_wifi_password(std::string(64, 'p').c_str(), 64));  // 64 too long

  // Control bytes rejected at every position, incl. embedded NUL.
  for (unsigned char c : ctrl) {
    std::string first(1, (char)c); first += "2345678";            // 8 bytes
    std::string mid = "abcd"; mid += (char)c; mid += "efgh";      // 9 bytes
    std::string last = std::string("1234567") + (char)c;          // 8 bytes
    CHECK(!validate_wifi_password(first.c_str(), first.size()));
    CHECK(!validate_wifi_password(mid.c_str(), mid.size()));
    CHECK(!validate_wifi_password(last.c_str(), last.size()));
  }
  const char nul_pw[] = {'a', 'b', 'c', 'd', 'e', 'f', 'g', '\0', 'i'};
  CHECK(!validate_wifi_password(nul_pw, 9));
  // A short string containing a control byte is still just "too short" in
  // effect (false either way); the 8-byte case below pins the char check.
  std::string short_ctrl = "ab\nc";
  CHECK(!validate_wifi_password(short_ctrl.c_str(), short_ctrl.size()));  // 4 bytes: too short
  std::string eight_ctrl = "abcd";
  eight_ctrl += '\t';
  eight_ctrl += "efgh";                                   // 8 bytes with a tab
  CHECK(!validate_wifi_password(eight_ctrl.c_str(), eight_ctrl.size()));

  // Spaces are printable and pass; UTF-8 passes; 63-byte UTF-8 ok.
  CHECK(validate_wifi_password("correct horse battery staple", 28));
  CHECK(validate_wifi_password("p@ss:w/ord!", 11));       // NOT banned here (no host-string role)
  std::string u63;
  while (u63.size() < 63) u63 += "\xC3\xA9";
  u63.resize(62); u63 += "x";                             // exactly 63 bytes
  CHECK_EQ(u63.size(), 63u);
  CHECK(validate_wifi_password(u63.c_str(), u63.size()));
}

// -------------------------------------------------------------------- main

int main() {
  test_password();
  test_lockout();
  test_sessions();
  test_cookie();
  test_json_escape();
  test_json_builders();
  test_validate_setting();
  test_fps_mapping();
  test_json_get_number();
  test_json_get_bool();
  test_json_get_string();
  test_json_get_object();
  test_json_get_dotted();
  test_json_settings_leaves();
  test_wifi_join_validation();

  if (g_fail != 0) {
    std::printf("%d of %d checks FAILED\n", g_fail, g_checks);
    return 1;
  }
  std::printf("%d checks passed\n", g_checks);
  return 0;
}