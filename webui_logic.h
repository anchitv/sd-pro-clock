// webui_logic.h — pure, host-testable server logic for the stage-5 settings web UI.
//
// NO ESPHome/IDF includes: compiles with a plain host g++ so
// tests/test_webui_logic.cpp exercises it off-device. webui.h (task 2b) includes
// this header and adds the IDF wiring (NVS, sockets, routes). Header-only, C++17,
// everything `inline` inside namespace webui_logic.
//
// Host tests:  g++ -std=c++17 -I. tests/test_webui_logic.cpp -o /tmp/twl && /tmp/twl

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace webui_logic {

// =====================================================================
// 0. Device policy constants
// =====================================================================

// Owner ruling 2026-12-15: the user-settable backlight domain is 0..kBrightnessCap
// (not the full 0..99). The backlight domain maps value/99.0f to the light's
// 0..1 brightness, so 99 == 100% and the cap 80 == ~80.8%. The web page sliders,
// validate_setting, the settings GET clamp and the loop's enforcement points all
// key off this one number. The boot default lives with Look (clockface.h:
// user_brightness = 70).
constexpr int kBrightnessCap = 80;

// The "Animation" select (sel_fps in sd-pro-clock.yaml): option index -> fps.
// The order must match the yaml options [1 fps, 2 fps, 3 fps, 4 fps, 8 fps];
// 8 was appended last so stored indexes 0..3 (restore_value) keep meaning 1..4.
// The settings contract value is the fps itself (exactly 1, 2, 3, 4 or 8).
constexpr int kFpsOptions[] = {1, 2, 3, 4, 8};
constexpr size_t kFpsCount = sizeof(kFpsOptions) / sizeof(kFpsOptions[0]);
constexpr int kFpsDefault = 8;  // yaml initial_option, reset default

// Select index -> fps; an out-of-range index gives the default.
inline int fps_from_index(size_t i) { return i < kFpsCount ? kFpsOptions[i] : kFpsDefault; }
// fps -> select index; -1 when fps is not one of the options.
inline int fps_to_index(long fps) {
  for (size_t i = 0; i < kFpsCount; i++)
    if (kFpsOptions[i] == fps) return (int) i;
  return -1;
}

// =====================================================================
// 1. Password rules (plan D2 / spec 8.1.6)
// =====================================================================

// Result codes of validate_password().
enum PasswordResult : int {
  kPasswordOk = 0,       // acceptable
  kPasswordTooShort = 1, // n < 8
  kPasswordTooLong = 2,  // n > 64
  kPasswordBadChar = 3,  // contains a banned byte (the four below or a control byte)
};

// Validates a NEW web password: 8–64 bytes; the banned bytes are '@', ':',
// '/' and ' ' (they would break the GeekMagic host string `admin:<pw>@<ip>`)
// and the control bytes 0x00..0x1F + 0x7F (a NUL from a \u0000 escape would
// truncate the NVS copy while S.auth keeps the full string; same control-byte
// policy as validate_ssid/validate_wifi_password, section 9). Every other
// byte passes: quotes, backslashes and UTF-8 (>= 0x80) included.
// Length is checked BEFORE characters (a 7-char string with '@' is too_short,
// not bad_char). `s` must point to n readable bytes; n may be 0 (s may be null).
// Returns a PasswordResult value (plain int-compatible).
inline int validate_password(const char *s, size_t n) {
  if (n < 8) return kPasswordTooShort;
  if (n > 64) return kPasswordTooLong;
  for (size_t i = 0; i < n; ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c == '@' || c == ':' || c == '/' || c == ' ') return kPasswordBadChar;
    if (c < 0x20 || c == 0x7F) return kPasswordBadChar;
  }
  return kPasswordOk;
}

// =====================================================================
// 2. Login lockout state machine (plan D1: 5 consecutive failures -> 60 s lock)
//
// Pure struct + functions; the caller owns the single global Lockout and passes
// millis() in. ALL time arithmetic is unsigned uint32_t, so a millis() wrap is
// safe: "is `deadline` in the future of `now`" is tested as
// (int32_t)(deadline - now) > 0, which is exact for gaps < 2^31 ms (~24.8 days);
// the only lock gap is 60 s.
// =====================================================================

struct Lockout {
  int fails{0};               // consecutive failed attempts, clamped to [0, 5]
  uint32_t lock_until_ms{0};  // millis() when the lock expires (meaningless unless fails == 5)
};

// True while the lock is ACTIVE: fails has reached 5 AND `now` is before
// lock_until_ms. The fails gate makes the "never locked" state (lock_until_ms
// == 0) unambiguous at any millis() value.
inline bool lockout_locked(const Lockout &l, uint32_t now) {
  return l.fails >= 5 && static_cast<int32_t>(l.lock_until_ms - now) > 0;
}

// Whole seconds still left on the lock, ROUNDED UP (so a locked-out client
// always sees >= 1 while locked, never 0); 0 when not locked.
inline uint32_t lockout_retry_after_s(const Lockout &l, uint32_t now) {
  if (!lockout_locked(l, now)) return 0;
  const uint32_t remaining_ms = l.lock_until_ms - now;  // in (0, 60000]
  return (remaining_ms + 999) / 1000;
}

// Registers one FAILED login attempt at time `now`.
//  - fails increments, clamped at 5 ("fails stays 5"; it never exceeds 5).
//  - The 5th CONSECUTIVE failure sets lock_until_ms = now + 60000 (wrap-safe).
//  - If called while the lock is STILL active: no-op (the route answers 423
//    before calling this; calling it anyway never extends the lock).
//  - If called after the lock EXPIRED (fails == 5 but `now` is past
//    lock_until_ms): a fresh streak starts — fails becomes 1, so the owner
//    gets 5 new attempts per lockout period instead of an instant re-lock.
inline void lockout_on_failure(Lockout &l, uint32_t now) {
  if (lockout_locked(l, now)) return;             // still locked: no-op
  if (l.fails >= 5) {                             // stale lock expired: fresh streak
    l.fails = 0;
    l.lock_until_ms = 0;
  }
  ++l.fails;                                      // now in [1, 5]
  if (l.fails >= 5) l.lock_until_ms = now + 60000;
}

// Registers a SUCCESSFUL login: clears the streak and any lock unconditionally.
inline void lockout_on_success(Lockout &l) {
  l.fails = 0;
  l.lock_until_ms = 0;
}

// Attempts left before the NEXT lock: 5 - fails. Because fails is clamped to 5,
// this is 0 exactly while fails == 5 — i.e. while locked, AND in the window
// between lock expiry and the next failed attempt (which starts a fresh streak).
// T2b renders it on 401 bad_credentials responses (values 4,3,2,1 there).
inline int lockout_tries_left(const Lockout &l) {
  return 5 - l.fails;
}

// =====================================================================
// 3. Session table (plan D1: up to 4 tokens, oldest evicted, constant-time lookup)
// =====================================================================

inline constexpr int kSessionSlots = 4;

struct SessionSlot {
  char token[33];      // 32 lowercase hex chars + NUL; token[0] == '\0' means EMPTY
  uint32_t issued_ms;  // millis() at issue time

  SessionSlot() {
    std::memset(token, 0, sizeof(token));
    issued_ms = 0;
  }
};

struct Sessions {
  SessionSlot slots[kSessionSlots];  // default-constructed (and globals): all slots empty
};

// Lowercase-hex-encodes 16 bytes into out (32 chars + NUL); out must hold 33 bytes.
inline void sessions_hex_encode(const uint8_t src[16], char out[33]) {
  static const char kHex[] = "0123456789abcdef";
  for (int i = 0; i < 16; ++i) {
    out[2 * i] = kHex[(src[i] >> 4) & 0xF];
    out[2 * i + 1] = kHex[src[i] & 0xF];
  }
  out[32] = '\0';
}

// Issues a new session token:
//  - hex-encodes rand16 (16 bytes of caller-provided randomness, e.g. from
//    esp_random()/esp_fill_random) lowercase into out (32 chars + NUL) — the
//    caller puts it in the Set-Cookie header;
//  - stores it in a free slot, or, when the table is full, evicts the OLDEST
//    slot (smallest issued_ms; ties broken by lowest index);
//  - records issued_ms = now in the used slot.
// Always returns true (bool kept for interface stability).
// Note: across a millis() wrap the "oldest" choice may be momentarily off —
// harmless: it only picks WHICH session to drop, never more than one.
inline bool sessions_issue(Sessions &s, const uint8_t rand16[16], uint32_t now, char out[33]) {
  sessions_hex_encode(rand16, out);
  int victim = -1;
  for (int i = 0; i < kSessionSlots; ++i) {
    if (s.slots[i].token[0] == '\0') { victim = i; break; }
  }
  if (victim < 0) {  // full: evict oldest (smallest issued_ms, ties -> lowest index)
    victim = 0;
    for (int i = 1; i < kSessionSlots; ++i) {
      if (s.slots[i].issued_ms < s.slots[victim].issued_ms) victim = i;
    }
  }
  std::memcpy(s.slots[victim].token, out, 33);
  s.slots[victim].issued_ms = now;
  return true;
}

// Returns the index of the slot holding `token`, or -1.
// Constant-time: every slot is compared in full (XOR-accumulate over all 32
// bytes) even after a match, and the scan never breaks early; the FIRST matching
// (lowest-index) slot is returned. A token whose length != 32 (or null) returns
// -1 fast. Empty slots (all NULs) can never match a 32-char token, so they are
// covered by the same comparison.
inline int sessions_lookup(const Sessions &s, const char *token) {
  if (token == nullptr) return -1;
  size_t len = 0;
  while (len < 33 && token[len] != '\0') ++len;
  if (len != 32) return -1;  // fast path: wrong length
  int found = -1;
  for (int i = kSessionSlots - 1; i >= 0; --i) {
    unsigned char d = 0;
    for (size_t j = 0; j < 32; ++j) {
      d |= static_cast<unsigned char>(static_cast<unsigned char>(s.slots[i].token[j]) ^
                                      static_cast<unsigned char>(token[j]));
    }
    if (d == 0) found = i;  // no break: keep timing uniform; lowest index wins
  }
  return found;
}

// Kills every session (logout_all). Also the way to re-initialize a table.
inline void sessions_revoke_all(Sessions &s) {
  for (int i = 0; i < kSessionSlots; ++i) {
    std::memset(s.slots[i].token, 0, sizeof(s.slots[i].token));
    s.slots[i].issued_ms = 0;
  }
}

// Number of occupied slots (0..4).
inline int sessions_count(const Sessions &s) {
  int n = 0;
  for (int i = 0; i < kSessionSlots; ++i) {
    if (s.slots[i].token[0] != '\0') ++n;
  }
  return n;
}

// =====================================================================
// 4. Cookie parsing (request "Cookie:" header)
// =====================================================================

inline std::string trim_ws(const std::string &s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
  return s.substr(b, e - b);
}

// Finds `name=<value>` among ';'-separated cookies. Whitespace around a cookie
// pair and around the name/value is trimmed (HTTP OWS: SP/HTAB). A pair is
// split on its FIRST '='. Returns "" when the name is absent, when the matching
// pair is malformed (no '=' anywhere in it — such pairs are skipped), or when
// the matched value is empty. The FIRST pair whose trimmed key equals `name`
// wins (exact match — "session" never matches "xsession").
inline std::string parse_cookie(const std::string &header, const std::string &name) {
  size_t pos = 0;
  while (pos < header.size()) {
    size_t semi = header.find(';', pos);
    std::string pair = (semi == std::string::npos)
                           ? header.substr(pos)
                           : header.substr(pos, semi - pos);
    pos = (semi == std::string::npos) ? header.size() : semi + 1;
    pair = trim_ws(pair);
    size_t eq = pair.find('=');
    if (eq == std::string::npos) continue;  // malformed pair: skip
    if (trim_ws(pair.substr(0, eq)) != name) continue;
    return trim_ws(pair.substr(eq + 1));  // may be "" (empty value) — first match wins
  }
  return "";
}

// =====================================================================
// 5. JSON helpers + exact contract response builders (FROZEN API CONTRACT)
// =====================================================================

// Escapes a string for inclusion in a JSON string value (without the quotes):
//  - a double-quote byte becomes backslash + quote; a backslash byte becomes
//    two backslashes
//  - every control byte 0x00..0x1F -> \u00xx with LOWERCASE hex digits
//    (uniform \u00XX form; no short \n/\t escapes — documented decision)
//  - everything else passes through byte-for-byte: printable ASCII 0x20..0x7E
//    (incl. DEL 0x7F, which JSON allows unescaped) and bytes >= 0x80.
// Bytes >= 0x80 are NOT validated as UTF-8 — callers pass valid UTF-8 (the
// page's charset); invalid input would pass through as-is.
inline std::string json_escape(const std::string &in) {
  static const char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(in.size() + 8);
  for (const char ch : in) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c == '"') {
      out += "\\\"";
    } else if (c == '\\') {
      out += "\\\\";
    } else if (c < 0x20) {
      out += "\\u00";
      out += kHex[(c >> 4) & 0xF];
      out += kHex[c & 0xF];
    } else {
      out += ch;
    }
  }
  return out;
}

// Frozen error slugs (FROZEN API CONTRACT). The builders accept any string;
// these constants exist so callers cannot typo a slug.
// (The contract also uses "bad_ssid" on POST /api/wifi/join — T4 can pass it
// as a literal; it is not in task 2a's brief list.)
namespace slug {
inline constexpr const char *kBadCredentials = "bad_credentials";
inline constexpr const char *kLocked = "locked";
inline constexpr const char *kBadRequest = "bad_request";
inline constexpr const char *kRateLimited = "rate_limited";
inline constexpr const char *kBadValue = "bad_value";
inline constexpr const char *kBadCurrent = "bad_current";
inline constexpr const char *kBadPassword = "bad_password";
inline constexpr const char *kConfirmMismatch = "confirm_mismatch";
inline constexpr const char *kBadBackup = "bad_backup";
inline constexpr const char *kBadImage = "bad_image";
inline constexpr const char *kTooLarge = "too_large";
inline constexpr const char *kBusy = "busy";
inline constexpr const char *kPageNotBuilt = "page_not_built";
}  // namespace slug

// Exact response bodies (snapshot-tested in tests/test_webui_logic.cpp).
// Key order is part of the contract: "ok" first, then "error", then extras.

inline std::string json_ok() { return "{\"ok\":true}"; }

// {"ok":false,"error":"<slug>"}
inline std::string json_err(const std::string &slug) {
  return "{\"ok\":false,\"error\":\"" + json_escape(slug) + "\"}";
}

// {"ok":false,"error":"<slug>","tries_left":N}   (login 401)
inline std::string json_err_tries_left(const std::string &slug, long tries_left) {
  return "{\"ok\":false,\"error\":\"" + json_escape(slug) + "\",\"tries_left\":" +
         std::to_string(tries_left) + "}";
}

// {"ok":false,"error":"<slug>","retry_after_s":N}   (login 423, recover 429)
inline std::string json_err_retry_after(const std::string &slug, long retry_after_s) {
  return "{\"ok\":false,\"error\":\"" + json_escape(slug) + "\",\"retry_after_s\":" +
         std::to_string(retry_after_s) + "}";
}

// {"ok":false,"error":"<slug>","field":"<field>"}   (settings/restore 400)
inline std::string json_err_field(const std::string &slug, const std::string &field) {
  return "{\"ok\":false,\"error\":\"" + json_escape(slug) + "\",\"field\":\"" +
         json_escape(field) + "\"}";
}

// {"ok":true,"host":"<escaped>"}   (security/password 200; host is escaped
// because the password may contain JSON-special bytes like " and \)
inline std::string json_ok_host(const std::string &host) {
  return "{\"ok\":true,\"host\":\"" + json_escape(host) + "\"}";
}

// {"ok":true,"changed":["<f>",...]}   (settings/restore 200; empty -> [])
inline std::string json_ok_changed(const std::vector<std::string> &changed) {
  std::string out = "{\"ok\":true,\"changed\":[";
  for (size_t i = 0; i < changed.size(); ++i) {
    if (i) out += ',';
    out += '"';
    out += json_escape(changed[i]);
    out += '"';
  }
  out += "]}";
  return out;
}

// {"ok":true,"restarting":true}   (wifi/join + firmware 200 — in the frozen
// contract though not in task 2a's brief extra-list; provided for T4)
inline std::string json_ok_restarting() { return "{\"ok\":true,\"restarting\":true}"; }

// =====================================================================
// 6. Settings validation (T3: POST /api/settings and restore)
// =====================================================================

// Range check for EVERY leaf field of the frozen GET /api/settings shape.
// Nested fields use dotted names: "night.on", "night.from_min", "night.to_min",
// "night.brightness", "cycle.interval_s", "cycle.faces.0".."cycle.faces.3",
// "cycle.show_for". Booleans are 0/1 only. cycle.interval_s must be one of
// {5,10,15,30,60}, fps one of {1,2,3,4,8} (kFpsOptions). Unknown field names
// (including "night"/"cycle" themselves and out-of-range indices like
// "cycle.faces.4") return false.
inline bool validate_setting(const std::string &field, long v) {
  auto in_range = [v](long lo, long hi) { return v >= lo && v <= hi; };
  if (field == "face") return in_range(0, 4);
  if (field == "bg") return in_range(0, 9);
  if (field == "no_data_fun") return in_range(0, 7);
  if (field == "wlayout") return in_range(0, 2);
  if (field == "design") return in_range(0, 5);
  if (field == "around") return in_range(0, 1);
  if (field == "fps") return fps_to_index(v) >= 0;  // exactly 1, 2, 3, 4 or 8
  if (field == "brightness") return in_range(0, kBrightnessCap);
  if (field == "hour12") return in_range(0, 1);
  if (field == "fahrenheit") return in_range(0, 1);
  if (field == "night_rate") return in_range(0, 1);
  if (field == "pause_dim") return in_range(0, 1);
  if (field == "icon_white") return in_range(0, 1);
  if (field == "night.on") return in_range(0, 1);
  if (field == "night.from_min") return in_range(0, 1439);
  if (field == "night.to_min") return in_range(0, 1439);
  if (field == "night.brightness") return in_range(0, kBrightnessCap);
  if (field == "cycle.interval_s") return v == 5 || v == 10 || v == 15 || v == 30 || v == 60;
  if (field == "cycle.faces.0") return in_range(0, 1);
  if (field == "cycle.faces.1") return in_range(0, 1);
  if (field == "cycle.faces.2") return in_range(0, 1);
  if (field == "cycle.faces.3") return in_range(0, 1);
  if (field == "cycle.show_for") return in_range(0, 3);
  return false;  // unknown field
}

// =====================================================================
// 7. JSON request-body parsing (task 3a) — strict, host-tested
//
// Pure structural JSON support for the settings/restore routes and the
// existing string routes. Contract (same for every entry point): the WHOLE
// body must parse cleanly — malformed JSON, trailing garbage, oversized
// nesting or trailing commas are rejected; duplicate keys: FIRST wins.
// Not a general-purpose JSON library: it validates and extracts what the
// frozen API contract needs (top-level string/int/bool/object members,
// dotted nested access, and the settings-leaf flattening), nothing else.
// =====================================================================

namespace detail {

// Maximum container nesting the iterative skipper tracks (fixed 8-slot
// stack — bounded stack use on adversarial input; settings bodies never
// nest deeper than 2 levels).
inline constexpr int kSkipMaxDepth = 8;

// Container states for skip_value()'s fixed stack.
enum : unsigned char {
  kStObjOpen = 0,  // just after '{': key string, or '}' (empty object)
  kStColon,        // just after a key string: ':'
  kStArrOpen,      // just after '[': value, or ']' (empty array)
  kStAfter,        // just after a value: ',' or this level's closer
  kStObjComma,     // after ',' inside an object: key string only
  kStValComma,     // after ',' inside an array: value only
  kStValColon,     // after ':': value only
};

// Skips JSON whitespace (space/tab/CR/LF) at b[i].
inline void ws(const std::string &b, size_t &i) {
  const size_t n = b.size();
  while (i < n) {
    const char c = b[i];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      ++i;
    } else {
      break;
    }
  }
}

// True when b[j] (or end-of-input) may legally follow a value token.
inline bool term_ok(const std::string &b, size_t j) {
  if (j >= b.size()) return true;
  const char c = b[j];
  return c == ',' || c == '}' || c == ']' || c == ' ' || c == '\t' || c == '\r' ||
         c == '\n';
}

// Decodes the JSON string starting at b[i] ('"') into out (a raw byte copy
// when no escape is present is not special-cased — out is built byte by
// byte). Advances i past the closing quote. Full escape handling:
// \" \\ \/ \b \f \n \r \t and \uXXXX -> UTF-8 (the page's JSON.stringify
// only emits \u for control chars, so surrogate pairs cannot occur).
// Returns false on bad escape, bad \u digits, or unterminated string.
// (Semantics copied from webui.h's extractor — task 2b report §6.)
inline bool parse_string(const std::string &b, size_t &i, std::string &out) {
  const size_t n = b.size();
  out.clear();
  if (i >= n || b[i] != '"') return false;
  ++i;
  while (i < n) {
    const char c = b[i++];
    if (c == '"') return true;
    if (c != '\\') {
      out += c;  // raw byte, incl. >=0x80 (the page sends UTF-8)
      continue;
    }
    if (i >= n) return false;
    const char e = b[i++];
    switch (e) {
      case '"': out += '"'; break;
      case '\\': out += '\\'; break;
      case '/': out += '/'; break;
      case 'b': out += '\b'; break;
      case 'f': out += '\f'; break;
      case 'n': out += '\n'; break;
      case 'r': out += '\r'; break;
      case 't': out += '\t'; break;
      case 'u': {
        if (i + 4 > n) return false;
        unsigned cp = 0;
        for (int k = 0; k < 4; ++k) {
          const char h = b[i++];
          cp <<= 4;
          if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
          else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
          else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
          else return false;
        }
        if (cp < 0x80) {
          out += (char)cp;
        } else if (cp < 0x800) {
          out += (char)(0xC0 | (cp >> 6));
          out += (char)(0x80 | (cp & 0x3F));
        } else {
          out += (char)(0xE0 | (cp >> 12));
          out += (char)(0x80 | ((cp >> 6) & 0x3F));
          out += (char)(0x80 | (cp & 0x3F));
        }
        break;
      }
      default: return false;
    }
  }
  return false;  // unterminated string
}

// Strict JSON INTEGER token at b[i]: optional '-', then '0' or [1-9][0-9]*
// (NO leading zeros), no fraction, no exponent. "12.5", "1e3", "12.0",
// "+1", "007" and quoted "12" are all rejected. Advances i ONLY on success.
// The magnitude must fit `long` given the sign: on the ESP32 target long is
// 32-bit and on hosts 64-bit, so this rejects everything that would wrap on
// either (the brief's "> int64 range -> false" is included: int64 is the
// host-long maximum). -0 parses to 0; INT64_MIN/LONG_MIN parse exactly.
inline bool parse_int(const std::string &b, size_t &i, long &out) {
  const size_t n = b.size();
  size_t j = i;
  bool neg = false;
  if (j < n && b[j] == '-') {
    neg = true;
    ++j;
  }
  if (j >= n || b[j] < '0' || b[j] > '9') return false;
  uint64_t mag = 0;
  if (b[j] == '0') {
    ++j;  // a single "0" (also "-0")
  } else {
    while (j < n && b[j] >= '0' && b[j] <= '9') {
      const uint64_t d = (uint64_t)(b[j] - '0');
      if (mag > (UINT64_MAX - d) / 10) return false;  // would overflow uint64
      mag = mag * 10 + d;
      ++j;
    }
  }
  // Range check against `long` (two's complement): |value| <= 2^(bits-1)
  // when negative, <= 2^(bits-1) - 1 when positive.
  const uint64_t kHalf = 1ULL << ((sizeof(long) * 8) - 1);  // 2^63 host / 2^31 target
  if (neg) {
    if (mag > kHalf) return false;
  } else {
    if (mag > kHalf - 1) return false;
  }
  if (!term_ok(b, j)) return false;
  i = j;
  out = (long)(neg ? (0ULL - mag) : mag);  // value now fits long; cast is exact
  return true;
}

// Validates any JSON NUMBER token at b[i] (strict grammar: optional '-',
// integer part without leading zeros, optional fraction with >=1 digits,
// optional exponent with optional sign and >=1 digits). No value is
// extracted. Used to classify well-formed-but-non-integer numbers (12.5,
// 1e3) as wrong-leaf-type rather than malformed, and to skip numbers when
// walking. Advances i only on success.
inline bool parse_number(const std::string &b, size_t &i) {
  const size_t n = b.size();
  size_t j = i;
  auto digit = [&]() { return j < n && b[j] >= '0' && b[j] <= '9'; };
  if (j < n && b[j] == '-') ++j;
  if (!digit()) return false;
  if (b[j] == '0') {
    ++j;
  } else {
    while (digit()) ++j;
  }
  if (j < n && b[j] == '.') {
    ++j;
    if (!digit()) return false;
    while (digit()) ++j;
  }
  if (j < n && (b[j] == 'e' || b[j] == 'E')) {
    ++j;
    if (j < n && (b[j] == '+' || b[j] == '-')) ++j;
    if (!digit()) return false;
    while (digit()) ++j;
  }
  if (!term_ok(b, j)) return false;
  i = j;
  return true;
}

// Parses the true/false literals at b[i] (exact, case-sensitive). 1, 0,
// "true", "TRUE" and "True" are rejected. Advances i only on success.
inline bool parse_bool(const std::string &b, size_t &i, bool &out) {
  const size_t n = b.size();
  size_t j = i;
  if (n - j >= 4 && b[j] == 't' && b[j + 1] == 'r' && b[j + 2] == 'u' && b[j + 3] == 'e') {
    out = true;
    j += 4;
  } else if (n - j >= 5 && b[j] == 'f' && b[j + 1] == 'a' && b[j + 2] == 'l' &&
             b[j + 3] == 's' && b[j + 4] == 'e') {
    out = false;
    j += 5;
  } else {
    return false;
  }
  if (!term_ok(b, j)) return false;
  i = j;
  return true;
}

// Parses the null literal at b[i]. Advances i only on success.
inline bool parse_null(const std::string &b, size_t &i) {
  const size_t n = b.size();
  if (n - i < 4 || b[i] != 'n' || b[i + 1] != 'u' || b[i + 2] != 'l' || b[i + 3] != 'l')
    return false;
  size_t j = i + 4;
  if (!term_ok(b, j)) return false;
  i = j;
  return true;
}

// Fully validates the JSON value at b[i] (strict grammar: strings with
// escapes, integers/fractions/exponents, true/false/null, objects and
// arrays WITHOUT trailing commas) and skips it, leaving i past the value.
// ITERATIVE: open containers live on a fixed 8-slot stack, so stack use is
// bounded regardless of input nesting; deeper nesting is rejected.
inline bool skip_value(const std::string &b, size_t &i) {
  const size_t n = b.size();
  char closer[kSkipMaxDepth];             // expected closer per open container
  unsigned char state[kSkipMaxDepth];     // per-open-container state (above)
  int sp = 0;

  ws(b, i);
  if (i >= n) return false;
  const char c0 = b[i];
  if (c0 == '{' || c0 == '[') {
    closer[0] = (c0 == '{') ? '}' : ']';
    state[0] = (c0 == '{') ? kStObjOpen : kStArrOpen;
    sp = 1;
    ++i;
  } else if (c0 == '"') {
    std::string dummy;
    return parse_string(b, i, dummy);
  } else if (c0 == 't' || c0 == 'f') {
    bool dummy = false;
    return parse_bool(b, i, dummy);
  } else if (c0 == 'n') {
    return parse_null(b, i);
  } else if (c0 == '-' || (c0 >= '0' && c0 <= '9')) {
    return parse_number(b, i);
  } else {
    return false;
  }

  for (;;) {
    ws(b, i);
    if (i >= n) return false;  // unterminated container
    const int lv = sp - 1;
    const char c = b[i];
    const unsigned char st = state[lv];
    if (st == kStAfter) {  // ',' or this level's closer
      if (c == ',') {
        ++i;
        state[lv] = (closer[lv] == '}') ? kStObjComma : kStValComma;
        continue;
      }
      if (c == closer[lv]) {
        ++i;
        --sp;
        if (sp == 0) return true;
        state[sp - 1] = kStAfter;
        continue;
      }
      return false;
    }
    if (st == kStColon) {  // ':'
      if (c == ':') {
        ++i;
        state[lv] = kStValColon;
        continue;
      }
      return false;
    }
    if (st == kStObjOpen || st == kStObjComma) {  // key string (or '}' once)
      if (st == kStObjOpen && c == '}') {  // empty object
        ++i;
        --sp;
        if (sp == 0) return true;
        state[sp - 1] = kStAfter;
        continue;
      }
      if (c == '"') {
        std::string key;
        if (!parse_string(b, i, key)) return false;
        state[lv] = kStColon;
        continue;
      }
      return false;
    }
    // st == kStArrOpen || kStValComma || kStValColon: value position
    if (st == kStArrOpen && c == ']') {  // empty array
      ++i;
      --sp;
      if (sp == 0) return true;
      state[sp - 1] = kStAfter;
      continue;
    }
    if (c == '{' || c == '[') {
      if (sp >= kSkipMaxDepth) return false;
      closer[sp] = (c == '{') ? '}' : ']';
      state[sp] = (c == '{') ? kStObjOpen : kStArrOpen;
      ++sp;
      ++i;
      continue;
    }
    if (c == '"') {
      std::string dummy;
      if (!parse_string(b, i, dummy)) return false;
      state[lv] = kStAfter;
      continue;
    }
    if (c == 't' || c == 'f') {
      bool dummy = false;
      if (!parse_bool(b, i, dummy)) return false;
      state[lv] = kStAfter;
      continue;
    }
    if (c == 'n') {
      if (!parse_null(b, i)) return false;
      state[lv] = kStAfter;
      continue;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
      if (!parse_number(b, i)) return false;
      state[lv] = kStAfter;
      continue;
    }
    return false;
  }
}

}  // namespace detail

// =====================================================================
// 8. JSON request-body parsing — public entry points (task 3a)
// =====================================================================
// Contract shared by every entry point: the WHOLE body must parse cleanly as
// ONE JSON object (malformed JSON, trailing garbage, trailing commas and
// depth overflow are rejected), duplicate keys: the FIRST occurrence wins
// (for json_get_object its type decides too). Member/element value spans
// exclude surrounding whitespace; whitespace INSIDE a value is preserved
// (json_get_object returns the raw source substring).

namespace detail {

// Validates that the whole body is one JSON object and returns its span
// [s, e) (b[s] == '{', e just past '}'; no trailing garbage allowed).
inline bool top_object(const std::string &b, size_t &s, size_t &e) {
  size_t i = 0;
  ws(b, i);
  s = i;
  if (i >= b.size() || b[i] != '{') return false;
  if (!skip_value(b, i)) return false;  // validates the entire object, depth-bounded
  ws(b, i);
  e = i;
  return i == b.size();
}

// Iterates the members of an object span [s, e) (b[s] == '{'), calling
// cb(decoded_key, value_start, value_end); returning false from cb aborts.
// Strict about structure (a pre-validated body never trips it).
template <typename CB>
inline bool walk_object(const std::string &b, size_t s, size_t e, CB cb) {
  size_t i = s + 1;
  bool first = true;
  for (;;) {
    ws(b, i);
    if (i >= e) return false;  // unterminated
    if (b[i] == '}') return true;
    if (!first) {
      if (b[i] != ',') return false;
      ++i;
      ws(b, i);
      if (i < e && b[i] == '}') return false;  // trailing comma
    }
    std::string key;
    if (b[i] != '"') return false;
    if (!parse_string(b, i, key)) return false;
    ws(b, i);
    if (i >= e || b[i] != ':') return false;
    ++i;
    ws(b, i);
    const size_t vs = i;
    if (!skip_value(b, i)) return false;
    first = false;
    if (!cb(key, vs, i)) return false;
  }
}

// Iterates the elements of an array span [s, e) (b[s] == '['), calling
// cb(element_start, element_end); returning false aborts.
template <typename CB>
inline bool walk_array(const std::string &b, size_t s, size_t e, CB cb) {
  size_t i = s + 1;
  bool first = true;
  for (;;) {
    ws(b, i);
    if (i >= e) return false;
    if (b[i] == ']') return true;
    if (!first) {
      if (b[i] != ',') return false;
      ++i;
      ws(b, i);
      if (i < e && b[i] == ']') return false;  // trailing comma
    }
    ws(b, i);
    const size_t vs = i;
    if (!skip_value(b, i)) return false;
    first = false;
    if (!cb(vs, i)) return false;
  }
}

// The FIRST member of object [s, e) whose decoded key equals `key`
// (exact, case-sensitive), and its value span. The walk always runs to the
// end (whole-object validation); later duplicates are ignored.
inline bool find_member(const std::string &b, size_t s, size_t e, const std::string &key,
                        size_t &vs, size_t &vend) {
  bool found = false;
  const bool ok = walk_object(b, s, e, [&](const std::string &k, size_t a, size_t z) {
    if (!found && k == key) {
      vs = a;
      vend = z;
      found = true;
    }
    return true;
  });
  return ok && found;
}

// The element at canonical index `idx` of array [s, e) and its span.
inline bool nth_element(const std::string &b, size_t s, size_t e, size_t idx, size_t &vs,
                        size_t &vend) {
  size_t n = 0;
  bool found = false;
  const bool ok = walk_array(b, s, e, [&](size_t a, size_t z) {
    if (!found && n == idx) {
      vs = a;
      vend = z;
      found = true;
    }
    ++n;
    return true;
  });
  return ok && found;
}

// Canonical JSON array index segment: digits only, no leading zeros unless
// the single "0". A sane magnitude cap keeps absurd paths from looping.
inline bool parse_index(const std::string &seg, size_t &idx) {
  if (seg.empty()) return false;
  if (seg.size() > 1 && seg[0] == '0') return false;
  size_t v = 0;
  for (size_t k = 0; k < seg.size(); ++k) {
    if (seg[k] < '0' || seg[k] > '9') return false;
    v = v * 10 + (size_t)(seg[k] - '0');
    if (v > 1000000) return false;
  }
  idx = v;
  return true;
}

// Splits a dotted path on '.'; false on any empty segment (which covers "",
// ".x", "x.", "x..y" — all malformed paths).
inline bool split_path(const std::string &path, std::vector<std::string> &segs) {
  segs.clear();
  size_t start = 0;
  for (;;) {
    const size_t dot = path.find('.', start);
    if (dot == std::string::npos) {
      segs.push_back(path.substr(start));
      break;
    }
    segs.push_back(path.substr(start, dot - start));
    start = dot + 1;
  }
  for (const auto &sg : segs)
    if (sg.empty()) return false;
  return !segs.empty();
}

// Resolves `path` to a value span and hands it to final(vs, vend) → bool.
// Every non-final segment descends into a container (object member by exact
// key, or array element by canonical index); a non-final segment over a
// scalar fails ("night.on.deeper"). The body is validated once up front.
template <typename FINAL>
inline bool walk_dotted(const std::string &b, const std::string &path, FINAL final) {
  size_t s, e;
  if (!top_object(b, s, e)) return false;
  std::vector<std::string> segs;
  if (!split_path(path, segs)) return false;

  size_t cs = s, ce = e;   // current container span
  bool cur_is_obj = true;  // current container kind
  size_t vs = 0, vend = 0;

  for (size_t k = 0; k + 1 < segs.size(); ++k) {
    bool descended = false;
    if (cur_is_obj) {
      descended = find_member(b, cs, ce, segs[k], vs, vend);
    } else {
      size_t idx;
      descended = parse_index(segs[k], idx) && nth_element(b, cs, ce, idx, vs, vend);
    }
    if (!descended) return false;
    if (b[vs] == '{') {
      cur_is_obj = true;
      cs = vs;
      ce = vend;
    } else if (b[vs] == '[') {
      cur_is_obj = false;
      cs = vs;
      ce = vend;
    } else {
      return false;  // non-final segment over a scalar value
    }
  }
  const std::string &last = segs.back();
  if (cur_is_obj) {
    if (!find_member(b, cs, ce, last, vs, vend)) return false;
  } else {
    size_t idx;
    if (!parse_index(last, idx) || !nth_element(b, cs, ce, idx, vs, vend)) return false;
  }
  return final(vs, vend);
}

}  // namespace detail

// --- single top-level member extraction ------------------------------------

inline bool json_get_number(const std::string &b, const std::string &key, long &out) {
  size_t s, e, vs, vend;
  if (!detail::top_object(b, s, e)) return false;
  if (!detail::find_member(b, s, e, key, vs, vend)) return false;
  size_t i = vs;
  return detail::parse_int(b, i, out);
}

inline bool json_get_bool(const std::string &b, const std::string &key, bool &out) {
  size_t s, e, vs, vend;
  if (!detail::top_object(b, s, e)) return false;
  if (!detail::find_member(b, s, e, key, vs, vend)) return false;
  size_t i = vs;
  return detail::parse_bool(b, i, out);
}

inline bool json_get_string(const std::string &b, const std::string &key, std::string &out) {
  size_t s, e, vs, vend;
  if (!detail::top_object(b, s, e)) return false;
  if (!detail::find_member(b, s, e, key, vs, vend)) return false;
  size_t i = vs;
  return detail::parse_string(b, i, out);
}

// Raw source substring of the member's object value (for the restore route).
// The FIRST occurrence decides: a non-object first value fails even when a
// later duplicate is an object.
inline bool json_get_object(const std::string &b, const std::string &key, std::string &out) {
  size_t s, e, vs, vend;
  if (!detail::top_object(b, s, e)) return false;
  if (!detail::find_member(b, s, e, key, vs, vend)) return false;
  if (b[vs] != '{') return false;
  out.assign(b, vs, vend - vs);
  return true;
}

// --- dotted nested access ----------------------------------------------------

inline bool json_get_dotted(const std::string &b, const std::string &path, long &out) {
  return detail::walk_dotted(b, path, [&](size_t vs, size_t) {
    long v;
    size_t i = vs;
    if (!detail::parse_int(b, i, v)) return false;
    out = v;
    return true;
  });
}

inline bool json_get_dotted(const std::string &b, const std::string &path, bool &out) {
  return detail::walk_dotted(b, path, [&](size_t vs, size_t) {
    bool v;
    size_t i = vs;
    if (!detail::parse_bool(b, i, v)) return false;
    out = v;
    return true;
  });
}

// --- settings-body flattening (POST /api/settings + restore) -----------------

struct SettingsLeaves {
  bool ok{false};
  std::vector<std::pair<std::string, long>> leaves;  // dotted name → int value (bools 1/0)
  std::string error_field;  // leaf name on a wrong-typed value; "" on shape/structural errors
};

// Mechanically flattens every scalar leaf of a settings body to its dotted
// name (bools → 1/0; arrays only under cycle.faces, by index). Range/enum
// validation is validate_setting's job (T3b feeds the leaves through it).
// Rules (task-3a brief + tests):
//  - top level: scalars → "<key>" leaves; "night"/"cycle" must hold objects
//    and flatten one level ("night.on", "cycle.show_for"); "cycle"'s "faces"
//    must hold an array of booleans ("cycle.faces.N"); ANY object/array
//    anywhere else (unknown key, nested container, array outside cycle.faces,
//    non-object under night/cycle) → ok=false, error_field="".
//  - string/null/non-integer-number values at leaf positions →
//    ok=false, error_field = that leaf's dotted name. faces elements must be
//    booleans; anything else → error_field = "cycle.faces.N".
//  - duplicate leaf names: FIRST wins (later duplicates are ignored, even
//    across repeated containers); malformed/non-object bodies → ok=false, "".
inline SettingsLeaves json_settings_leaves(const std::string &b) {
  SettingsLeaves r;
  size_t s, e;
  if (!detail::top_object(b, s, e)) return r;  // malformed or non-object: generic error

  enum Res { kAppended, kDuplicate, kLeafType, kShape };
  std::vector<std::string> seen;

  auto add_leaf = [&](const std::string &name, size_t vs) -> Res {
    for (const auto &sn : seen)
      if (sn == name) return kDuplicate;  // first wins: later duplicates never matter
    const char c = b[vs];
    if (c == 't' || c == 'f') {
      bool v;
      size_t i = vs;
      if (!detail::parse_bool(b, i, v)) { r.error_field = name; return kLeafType; }
      seen.push_back(name);
      r.leaves.emplace_back(name, v ? 1L : 0L);
      return kAppended;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
      long v;
      size_t i = vs;
      if (!detail::parse_int(b, i, v)) { r.error_field = name; return kLeafType; }  // 12.5/1e3/overflow
      seen.push_back(name);
      r.leaves.emplace_back(name, v);
      return kAppended;
    }
    r.error_field = name;  // string, null, or anything else at a leaf position
    return kLeafType;
  };

  // cycle.faces: array of booleans → "cycle.faces.<i>" leaves (bools only).
  auto flatten_faces = [&](size_t a, size_t z) -> Res {
    Res res = kAppended;
    size_t idx = 0;
    detail::walk_array(b, a, z, [&](size_t ea, size_t) {
      const std::string name = "cycle.faces." + std::to_string(idx);
      ++idx;
      const char c = b[ea];
      if (c == 't' || c == 'f') {
        bool v;
        size_t i = ea;
        if (!detail::parse_bool(b, i, v)) { r.error_field = name; res = kLeafType; return false; }
        r.leaves.emplace_back(name, v ? 1L : 0L);  // index makes the name unique
        return true;
      }
      r.error_field = name;  // int/string/null element: wrong type for faces
      res = kLeafType;
      return false;
    });
    return res;
  };

  // One level under night (or a non-faces cycle member): scalars only.
  auto flatten_inner = [&](const std::string &prefix, size_t os, size_t oe) -> Res {
    Res res = kAppended;
    detail::walk_object(b, os, oe, [&](const std::string &k, size_t a, size_t /*z*/) {
      const char c = b[a];
      if (c == '{' || c == '[') { res = kShape; return false; }  // nesting/array under night
      res = add_leaf(prefix + "." + k, a);
      return res == kAppended || res == kDuplicate;
    });
    return res;
  };

  auto flatten_cycle = [&](size_t os, size_t oe) -> Res {
    Res res = kAppended;
    detail::walk_object(b, os, oe, [&](const std::string &k, size_t a, size_t z) {
      if (k == "faces") {
        if (b[a] != '[') { res = kShape; return false; }
        res = flatten_faces(a, z);
        return res == kAppended;
      }
      const char c = b[a];
      if (c == '{' || c == '[') { res = kShape; return false; }
      res = add_leaf("cycle." + k, a);
      return res == kAppended || res == kDuplicate;
    });
    return res;
  };

  Res top_res = kAppended;
  detail::walk_object(b, s, e, [&](const std::string &k, size_t a, size_t z) {
    const char c = b[a];
    if (k == "night") {
      if (c != '{') { top_res = kShape; return false; }
      top_res = flatten_inner("night", a, z);
      return top_res == kAppended || top_res == kDuplicate;
    }
    if (k == "cycle") {
      if (c != '{') { top_res = kShape; return false; }
      top_res = flatten_cycle(a, z);
      return top_res == kAppended || top_res == kDuplicate;
    }
    if (c == '{' || c == '[') { top_res = kShape; return false; }  // container under unknown key
    top_res = add_leaf(k, a);
    return top_res == kAppended || top_res == kDuplicate;
  });

  r.ok = (top_res == kAppended || top_res == kDuplicate);
  return r;
}

// =====================================================================
// 9. Wi-Fi join validation (task 4; plan D6 / spec 8.1.2)
//
// Pure guards for POST /api/wifi/join. "Control bytes" means 0x00..0x1F and
// 0x7F (DEL): a NUL can arrive from a \u0000 JSON escape and control bytes
// would corrupt the credential hand-off, so both validators reject them.
// Bytes >= 0x80 (UTF-8) are NOT control bytes and pass — the same policy as
// validate_password (section 1) and json_escape (section 5).
// =====================================================================

// Validates an SSID: 1..32 bytes, no control bytes. Boundaries: 0 and 33 are
// invalid, 1 and 32 are valid (the 802.11 SSID length limit). An embedded NUL
// (e.g. from a \u0000 escape) fails via the control-byte check. `s` must point
// to n readable bytes; n == 0 is allowed (s may be null) and is invalid.
inline bool validate_ssid(const char *s, size_t n) {
  if (n < 1 || n > 32) return false;
  for (size_t i = 0; i < n; ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x20 || c == 0x7F) return false;
  }
  return true;
}

// Validates a Wi-Fi password: EMPTY (open network) or 8..63 bytes, no control
// bytes. Boundaries: 7 and 64 are invalid, 8 and 63 are valid (the WPA2-PSK
// passphrase limits); the empty string is valid and means "open network" —
// the page POSTs password:"" for those. UTF-8 passes (>= 0x80 is not a
// control byte); spaces are printable and pass. `s` must point to n readable
// bytes; n == 0 is allowed (s may be null).
inline bool validate_wifi_password(const char *s, size_t n) {
  if (n == 0) return true;             // open network
  if (n < 8 || n > 63) return false;   // WPA2-PSK: 8..63 bytes
  for (size_t i = 0; i < n; ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x20 || c == 0x7F) return false;
  }
  return true;
}

}  // namespace webui_logic