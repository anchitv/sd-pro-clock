// webui_logic.h — pure, host-testable server logic for the stage-5 settings web UI.
//
// NO ESPHome/IDF includes: compiles with a plain host C++ compiler so
// tests/test_webui_logic.cpp exercises it off-device. webui.h (task 2b) includes
// this header and adds the IDF wiring (NVS, sockets, routes). Header-only, C++17,
// everything `inline` inside namespace webui_logic.
//
// Host tests: see the build/run comment at the top of tests/test_webui_logic.cpp.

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
  kPasswordBadChar = 3,  // contains a byte outside the allowed set below
};

// Validates a NEW web password (stored passwords are never re-validated):
// 8–64 bytes, every byte printable ASCII without space (0x21..0x7E) and not
// one of '@' ':' '/' '#' '?' '%' — those break the GeekMagic host string
// `admin:<pw>@<ip>` (URL userinfo). So: no space, no control bytes (a NUL
// from a \u0000 escape would truncate the NVS copy while S.auth keeps the
// full string) and no bytes >= 0x80 (aiohttp encodes Basic auth as latin-1,
// so UTF-8 passwords would not authenticate). Quotes and backslashes pass.
// The settings page mirrors this rule byte for byte.
// Length is checked BEFORE characters (a 7-char string with '@' is too_short,
// not bad_char). `s` must point to n readable bytes; n may be 0 (s may be null).
// Returns a PasswordResult value (plain int-compatible).
inline int validate_password(const char *s, size_t n) {
  if (n < 8) return kPasswordTooShort;
  if (n > 64) return kPasswordTooLong;
  for (size_t i = 0; i < n; ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x21 || c > 0x7E) return kPasswordBadChar;
    if (c == '@' || c == ':' || c == '/' || c == '#' || c == '?' || c == '%') return kPasswordBadChar;
  }
  return kPasswordOk;
}

// =====================================================================
// 2. Login lockout state machine (plan D1: 5 consecutive failures -> 60 s lock)
//
// Pure struct + functions; the caller keeps one Lockout per client IP (the
// LockoutTable below) and passes the time in. Times are 64-bit milliseconds
// since boot (webui.h passes esp_timer_get_time() / 1000, the same clock as
// the session table), so they never wrap and a lock that expired stays
// expired however long ago that was.
// =====================================================================

struct Lockout {
  int fails{0};               // consecutive failed attempts, clamped to [0, 5]
  uint64_t lock_until_ms{0};  // ms since boot when the lock expires (meaningless unless fails == 5)
};

// True while the lock is ACTIVE: fails has reached 5 AND `now` is before
// lock_until_ms. The fails gate makes the "never locked" state (lock_until_ms
// == 0) unambiguous.
inline bool lockout_locked(const Lockout &l, uint64_t now) {
  return l.fails >= 5 && l.lock_until_ms > now;
}

// Whole seconds still left on the lock, ROUNDED UP (so a locked-out client
// always sees >= 1 while locked, never 0); 0 when not locked.
inline uint32_t lockout_retry_after_s(const Lockout &l, uint64_t now) {
  if (!lockout_locked(l, now)) return 0;
  const uint64_t remaining_ms = l.lock_until_ms - now;  // in (0, 60000]
  return (uint32_t) ((remaining_ms + 999) / 1000);
}

// Registers one FAILED login attempt at time `now`.
//  - fails increments, clamped at 5 ("fails stays 5"; it never exceeds 5).
//  - The 5th CONSECUTIVE failure sets lock_until_ms = now + 60000.
//  - If called while the lock is STILL active: no-op (the route answers 423
//    before calling this; calling it anyway never extends the lock).
//  - If called after the lock EXPIRED (fails == 5 but `now` is past
//    lock_until_ms): a fresh streak starts — fails becomes 1, so the owner
//    gets 5 new attempts per lockout period instead of an instant re-lock.
inline void lockout_on_failure(Lockout &l, uint64_t now) {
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

// Per-client lockout table: one Lockout per client IPv4 address (the caller
// passes the peer address as an opaque uint32_t; 0 is a valid key and stands
// for "address unknown"), so one LAN host failing logins locks out only
// itself, not the owner — plus a GLOBAL ceiling across all clients.
//  - Per IP: 5 consecutive failures -> that IP is locked for 60 s; a success
//    frees the IP's entry. A client takes a slot on its first FAILED attempt
//    only (a lookup never allocates).
//  - Slot choice for a new failing client: a free slot, else the least
//    recently used entry that is IDLE — unlocked and without a failure in
//    the last kLockoutIdleMs (60 s). A locked or recently failing entry is
//    never evicted: with plain LRU, an attacker cycling 9+ source IPs through
//    the 8 slots would evict every streak before it reached 5. If no slot is
//    free or idle, a client without an entry is refused (locked, with
//    retry_after = the soonest time a slot frees up) before its password is
//    checked. So the per-IP rules alone allow at most 8 x 5 = 40 failed
//    password checks per rolling 60 s; the global ceiling below lowers that
//    to 20.
//  - Global ceiling: when kGlobalMaxFails failures across ALL clients fall
//    within any rolling 60 s (the 20th-most-recent failure is less than 60 s
//    old), login is locked for everyone for 60 s.
//  - Expired state is cleared lazily wherever the table is read or updated
//    (lockout_expire): an entry whose lock has expired is freed, an expired
//    global lock is cleared.
// Trade-off (documented, accepted): at most 20 failed password checks per
// rolling 60 s in total, however many addresses the attacker uses; in
// exchange a LAN attacker can keep the owner locked out for as long as the
// attack runs — by burning the global budget, or more cheaply by keeping
// every slot busy: 8 source IPs failing once per 60 s each (~8 attempts per
// minute, well under the global ceiling) leave no slot free or idle, so an
// owner IP without an entry gets 423 before any password check. Cross-site
// web pages cannot do either: login requires a Content-Type:
// application/json body, which a foreign page can only send after a CORS
// preflight the clock never grants.
inline constexpr int kLockoutSlots = 8;
inline constexpr int kGlobalMaxFails = 20;          // failures per rolling window, all clients together
inline constexpr uint64_t kGlobalWindowMs = 60000;  // the rolling window, and the global lock length
inline constexpr uint64_t kLockoutIdleMs = 60000;   // an unlocked entry is evictable this long after
                                                    // its client's last failure

struct LockoutEntry {
  bool used{false};
  uint32_t ip{0};
  uint32_t last_use{0};  // LockoutTable::tick at this client's latest failure (LRU order)
  uint64_t last_ms{0};   // ms since boot of this client's latest failure (idle test)
  Lockout l;
};

struct LockoutTable {
  LockoutEntry e[kLockoutSlots];
  uint32_t tick{0};                     // incremented per recorded failure (LRU order; at <= 20
                                        // failures/min it cannot wrap in any device lifetime)
  uint64_t fail_ms[kGlobalMaxFails]{};  // ring: times of the latest kGlobalMaxFails failures
  int fail_n{0};                        // ring entries in use (<= kGlobalMaxFails)
  int fail_head{0};                     // next ring slot to write (= the oldest once full)
  bool global_on{false};                // a global lock is set (until global_until_ms)
  uint64_t global_until_ms{0};          // ms since boot when the global lock expires
  bool ceiling_on{true};                // TESTS ONLY switch it off to exercise the per-IP rules alone
};
// Static RAM budget (webui.h's G holds one): 520 B on RV32 and x86-64 (uint64
// 8-byte aligned; no pointers inside), less where uint64 is 4-byte aligned.
static_assert(sizeof(LockoutTable) <= 520, "LockoutTable grew: update webui.h's RAM note");

// The entry for `ip`, or nullptr when the client has no recorded failures.
// (Does not clear expired state; lockout_tries_left uses it right after
// lockout_on_failure, which has.)
inline const LockoutEntry *lockout_find(const LockoutTable &t, uint32_t ip) {
  for (int i = 0; i < kLockoutSlots; ++i)
    if (t.e[i].used && t.e[i].ip == ip) return &t.e[i];
  return nullptr;
}

// Lazy cleanup: frees every entry whose lock has expired (a fresh streak
// would start anyway) and clears an expired global lock.
inline void lockout_expire(LockoutTable &t, uint64_t now) {
  for (int i = 0; i < kLockoutSlots; ++i)
    if (t.e[i].used && t.e[i].l.fails >= 5 && !lockout_locked(t.e[i].l, now)) t.e[i] = LockoutEntry();
  if (t.global_on && t.global_until_ms <= now) {
    t.global_on = false;
    t.global_until_ms = 0;
  }
}

// True while the global ceiling's lock is active.
inline bool lockout_global_locked(const LockoutTable &t, uint64_t now) {
  return t.global_on && t.global_until_ms > now;
}

// Milliseconds until slot `en` may be reused by another client: 0 when it is
// free or idle (unlocked, last failure >= kLockoutIdleMs ago); else the time
// until its lock expires or until it goes idle, whichever applies.
inline uint64_t lockout_slot_busy_ms(const LockoutEntry &en, uint64_t now) {
  if (!en.used) return 0;
  if (lockout_locked(en.l, now)) return en.l.lock_until_ms - now;
  const uint64_t idle_at = en.last_ms + kLockoutIdleMs;
  return idle_at > now ? idle_at - now : 0;
}

// True when no slot is free or idle (no room for a new client);
// `soonest_ms` then receives the shortest wait until one is.
inline bool lockout_table_full(const LockoutTable &t, uint64_t now, uint64_t &soonest_ms) {
  soonest_ms = 0;
  for (int i = 0; i < kLockoutSlots; ++i) {
    const uint64_t busy = lockout_slot_busy_ms(t.e[i], now);
    if (busy == 0) return false;
    if (i == 0 || busy < soonest_ms) soonest_ms = busy;
  }
  return true;
}

// Whole seconds (rounded up) the client `ip` must wait before a login
// attempt is even considered; 0 = it may try now. The longest of: the global
// lock, the client's own lock, and — for a client without an entry while no
// slot is free or idle — the soonest a slot frees up. Clears expired state first.
inline uint32_t lockout_retry_after_s(LockoutTable &t, uint32_t ip, uint64_t now) {
  lockout_expire(t, now);
  uint64_t ms = 0;
  if (lockout_global_locked(t, now)) ms = t.global_until_ms - now;
  const LockoutEntry *p = lockout_find(t, ip);
  if (p != nullptr) {
    if (lockout_locked(p->l, now) && p->l.lock_until_ms - now > ms) ms = p->l.lock_until_ms - now;
  } else {
    uint64_t soonest = 0;
    if (lockout_table_full(t, now, soonest) && soonest > ms) ms = soonest;
  }
  return (uint32_t) ((ms + 999) / 1000);  // <= 60
}

// True when the client `ip` is refused right now (any of the three locks).
inline bool lockout_locked(LockoutTable &t, uint32_t ip, uint64_t now) {
  return lockout_retry_after_s(t, ip, now) > 0;
}

inline int lockout_tries_left(const LockoutTable &t, uint32_t ip) {
  const LockoutEntry *p = lockout_find(t, ip);
  return p != nullptr ? lockout_tries_left(p->l) : 5;
}

// Registers a failed login from `ip` at `now`. No-op while the client is
// refused (lockout_locked — the route answers 423 before checking the
// password, so this never happens there). Otherwise: records the failure in
// the global ring and sets the 60 s global lock when the kGlobalMaxFails-th
// most recent failure is under 60 s old; then finds the client's entry, else
// takes a free slot, else evicts the least recently used IDLE entry (lowest
// last_use), and applies lockout_on_failure to it.
inline void lockout_on_failure(LockoutTable &t, uint32_t ip, uint64_t now) {
  if (lockout_locked(t, ip, now)) return;  // also clears expired state
  t.fail_ms[t.fail_head] = now;
  t.fail_head = (t.fail_head + 1) % kGlobalMaxFails;
  if (t.fail_n < kGlobalMaxFails) ++t.fail_n;
  if (t.ceiling_on && t.fail_n == kGlobalMaxFails && now - t.fail_ms[t.fail_head] < kGlobalWindowMs) {
    t.global_on = true;  // fail_ms[fail_head] is the oldest of the last kGlobalMaxFails
    t.global_until_ms = now + kGlobalWindowMs;
  }
  int slot = -1;
  for (int i = 0; i < kLockoutSlots && slot < 0; ++i)
    if (t.e[i].used && t.e[i].ip == ip) slot = i;
  for (int i = 0; i < kLockoutSlots && slot < 0; ++i)
    if (!t.e[i].used) slot = i;
  if (slot < 0) {  // full: the least recently used IDLE entry
    for (int i = 0; i < kLockoutSlots; ++i) {
      if (lockout_slot_busy_ms(t.e[i], now) != 0) continue;
      if (slot < 0 || t.e[i].last_use < t.e[slot].last_use) slot = i;
    }
  }
  if (slot < 0) return;  // no free/idle slot (unreachable: lockout_locked refused above)
  LockoutEntry &en = t.e[slot];
  if (!en.used || en.ip != ip) {
    en = LockoutEntry();
    en.used = true;
    en.ip = ip;
  }
  en.last_use = ++t.tick;
  en.last_ms = now;
  lockout_on_failure(en.l, now);
}

// Registers a successful login from `ip`: frees the client's entry (the
// global ring is left as it is).
inline void lockout_on_success(LockoutTable &t, uint32_t ip) {
  for (int i = 0; i < kLockoutSlots; ++i)
    if (t.e[i].used && t.e[i].ip == ip) t.e[i] = LockoutEntry();
}

// =====================================================================
// 3. Session table (plan D1: up to 4 tokens, oldest evicted, constant-time lookup)
//
// Times are 64-bit milliseconds since boot (webui.h passes esp_timer_get_time()
// / 1000), so session ages never wrap. A session dies after kSessionIdleMs
// without a gated request, or kSessionMaxMs after sign-in, whichever is first
// (sessions_check); the page returns to sign-in on the resulting 401.
// =====================================================================

inline constexpr int kSessionSlots = 4;
inline constexpr uint64_t kSessionIdleMs = 60ULL * 60 * 1000;      // 1 h idle timeout
inline constexpr uint64_t kSessionMaxMs = 24ULL * 60 * 60 * 1000;  // 24 h absolute lifetime

struct SessionSlot {
  char token[33];      // 32 lowercase hex chars + NUL; token[0] == '\0' means EMPTY
  uint64_t issued_ms;  // ms since boot at issue time
  uint64_t last_ms;    // ms since boot of the latest accepted request (sessions_check)

  SessionSlot() {
    std::memset(token, 0, sizeof(token));
    issued_ms = 0;
    last_ms = 0;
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

// True when an occupied slot has passed its idle timeout or absolute lifetime
// at `now` (a clock that reads earlier than the slot's times counts as age 0).
inline bool sessions_slot_expired(const SessionSlot &sl, uint64_t now) {
  const uint64_t idle = now > sl.last_ms ? now - sl.last_ms : 0;
  const uint64_t age = now > sl.issued_ms ? now - sl.issued_ms : 0;
  return idle >= kSessionIdleMs || age >= kSessionMaxMs;
}

// Empties every occupied slot that has expired at `now`.
inline void sessions_expire(Sessions &s, uint64_t now) {
  for (int i = 0; i < kSessionSlots; ++i) {
    if (s.slots[i].token[0] != '\0' && sessions_slot_expired(s.slots[i], now))
      s.slots[i] = SessionSlot();
  }
}

// Issues a new session token:
//  - hex-encodes rand16 (16 bytes of caller-provided randomness, e.g. from
//    esp_random()/esp_fill_random) lowercase into out (32 chars + NUL) — the
//    caller puts it in the Set-Cookie header;
//  - frees expired slots first (sessions_expire), then stores it in a free
//    slot, or, when the table is full, evicts the OLDEST slot (smallest
//    issued_ms; ties broken by lowest index);
//  - records issued_ms = last_ms = now in the used slot.
// Returns the index of the slot used.
inline int sessions_issue(Sessions &s, const uint8_t rand16[16], uint64_t now, char out[33]) {
  sessions_hex_encode(rand16, out);
  sessions_expire(s, now);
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
  s.slots[victim].last_ms = now;
  return victim;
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

// The session gate: frees every expired slot (sessions_expire), then looks
// `token` up (sessions_lookup). On a hit the slot's last_ms becomes `now`
// (the idle timer restarts) and its index is returned; -1 otherwise.
inline int sessions_check(Sessions &s, const char *token, uint64_t now) {
  sessions_expire(s, now);
  const int i = sessions_lookup(s, token);
  if (i >= 0) s.slots[i].last_ms = now;
  return i;
}

// Kills every session except the one holding `keep` (password change: the
// caller stays signed in, every other browser must sign in again). A `keep`
// that matches no slot revokes everything.
inline void sessions_revoke_except(Sessions &s, const char *keep) {
  const int k = sessions_lookup(s, keep);
  for (int i = 0; i < kSessionSlots; ++i)
    if (i != k) s.slots[i] = SessionSlot();
}

// Kills every session (logout_all). Also the way to re-initialize a table.
inline void sessions_revoke_all(Sessions &s) {
  for (int i = 0; i < kSessionSlots; ++i) s.slots[i] = SessionSlot();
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
inline constexpr const char *kBadSsid = "bad_ssid";                  // wifi/join 400
inline constexpr const char *kUnavailable = "unavailable";           // wifi/join 503 (defensive)
inline constexpr const char *kUpdateFailed = "update_failed";        // firmware 503
inline constexpr const char *kBadHost = "bad_host";                  // any web route 403 (Host)
inline constexpr const char *kBadOrigin = "bad_origin";              // POST routes 403 (Origin)
inline constexpr const char *kBadContentType = "bad_content_type";   // login/recover 415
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
  if (field == "cycle.show_for") return in_range(0, 2);  // 0 Digital / 1 Analog / 2 Weather
  return false;  // unknown field
}

// Every leaf name validate_setting knows, in the frozen GET /api/settings key
// order (23 leaves). json_settings_leaves rejects any other name on sight.
inline constexpr const char *kSettingNames[] = {
    "face",          "cycle.interval_s", "cycle.faces.0", "cycle.faces.1",  "cycle.faces.2",
    "cycle.faces.3", "cycle.show_for",   "bg",            "no_data_fun",    "icon_white",
    "wlayout",       "design",           "around",        "fps",            "night_rate",
    "pause_dim",     "hour12",           "fahrenheit",    "brightness",     "night.on",
    "night.from_min", "night.to_min",    "night.brightness"};
inline constexpr size_t kSettingCount = sizeof(kSettingNames) / sizeof(kSettingNames[0]);

// True when `field` is one of kSettingNames (exact, case-sensitive).
inline bool setting_name_known(const std::string &field) {
  for (const char *nm : kSettingNames)
    if (field == nm) return true;
  return false;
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
// \" \\ \/ \b \f \n \r \t and \uXXXX -> UTF-8; a high surrogate escape
// (\uD800-\uDBFF) must be followed directly by a low one (\uDC00-\uDFFF) and
// the pair decodes to one 4-byte UTF-8 sequence. Returns false on bad escape,
// bad \u digits, a lone or reversed surrogate (it would decode to invalid
// UTF-8), a raw control byte (< 0x20 — JSON requires those escaped), or an
// unterminated string. Raw bytes >= 0x80 pass through unvalidated.
// (Semantics copied from webui.h's extractor — task 2b report §6.)
inline bool parse_hex4(const std::string &b, size_t &i, unsigned &cp) {
  if (i + 4 > b.size()) return false;
  cp = 0;
  for (int k = 0; k < 4; ++k) {
    const char h = b[i++];
    cp <<= 4;
    if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
    else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
    else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
    else return false;
  }
  return true;
}

inline bool parse_string(const std::string &b, size_t &i, std::string &out) {
  const size_t n = b.size();
  out.clear();
  if (i >= n || b[i] != '"') return false;
  ++i;
  while (i < n) {
    const char c = b[i++];
    if (c == '"') return true;
    if (static_cast<unsigned char>(c) < 0x20) return false;  // raw control byte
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
        unsigned cp = 0;
        if (!parse_hex4(b, i, cp)) return false;
        if (cp >= 0xDC00 && cp <= 0xDFFF) return false;  // lone low surrogate
        if (cp >= 0xD800 && cp <= 0xDBFF) {              // high: a low must follow
          unsigned lo = 0;
          if (i + 2 > n || b[i] != '\\' || b[i + 1] != 'u') return false;
          i += 2;
          if (!parse_hex4(b, i, lo)) return false;
          if (lo < 0xDC00 || lo > 0xDFFF) return false;
          cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
        }
        if (cp < 0x80) {
          out += (char)cp;
        } else if (cp < 0x800) {
          out += (char)(0xC0 | (cp >> 6));
          out += (char)(0x80 | (cp & 0x3F));
        } else if (cp >= 0x10000) {
          out += (char)(0xF0 | (cp >> 18));
          out += (char)(0x80 | ((cp >> 12) & 0x3F));
          out += (char)(0x80 | ((cp >> 6) & 0x3F));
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
// validation is validate_setting's job (T3b feeds the leaves through it);
// the NAME is checked here, so a body full of unknown keys stops at the first
// one instead of being flattened whole.
// Rules (task-3a brief + tests):
//  - a leaf name outside kSettingNames (incl. "cycle.faces.4" and up) →
//    ok=false, error_field = that name, at the first such leaf.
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
    if (!setting_name_known(name)) { r.error_field = name; return kLeafType; }  // abort at once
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
  // A repeated faces array (inside one cycle object or across repeated cycle
  // objects) follows the same per-leaf first-wins rule as every other leaf.
  auto flatten_faces = [&](size_t a, size_t z) -> Res {
    Res res = kAppended;
    size_t idx = 0;
    detail::walk_array(b, a, z, [&](size_t ea, size_t) {
      const std::string name = "cycle.faces." + std::to_string(idx);
      ++idx;
      if (!setting_name_known(name)) { r.error_field = name; res = kLeafType; return false; }
      for (const auto &sn : seen)
        if (sn == name) return true;  // duplicate: the first faces array won
      const char c = b[ea];
      if (c == 't' || c == 'f') {
        bool v;
        size_t i = ea;
        if (!detail::parse_bool(b, i, v)) { r.error_field = name; res = kLeafType; return false; }
        seen.push_back(name);
        r.leaves.emplace_back(name, v ? 1L : 0L);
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
// json_escape (section 5); validate_password (section 1) is stricter
// (printable ASCII only) because of the host string and Basic auth.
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

// =====================================================================
// 10. Request gate (DNS-rebinding / cross-site defence for every web route)
//
// A web page on another site can make the browser send requests to the
// clock: through DNS rebinding (an attacker name that resolves to the
// clock, so the Host header carries the attacker's name) or as plain
// cross-site "simple" POSTs (no preflight, Origin = the other site).
// webui.h answers 403 bad_host unless host_allowed(Host), 403 bad_origin on
// a POST whose Origin is present and !origin_matches_host(Origin, Host), and
// 415 bad_content_type on POST /api/login and /api/recover unless
// content_type_is_json (a cross-site application/json POST needs a CORS
// preflight, which the clock never grants).
// =====================================================================

namespace detail {

// ASCII case-insensitive equality.
inline bool ascii_ieq(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    char x = a[i], y = b[i];
    if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
    if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
    if (x != y) return false;
  }
  return true;
}

}  // namespace detail

// Dotted-quad IPv4 literal: exactly four parts of 1-3 decimal digits, each
// 0..255, no leading zeros ("01.2.3.4" is rejected: some parsers read it as
// octal; browsers always send the canonical form). "1.2.3", "1.2.3.4.5",
// "256.1.1.1" and a trailing dot are rejected.
inline bool is_ipv4_literal(std::string_view h) {
  int parts = 0;
  size_t i = 0;
  const size_t n = h.size();
  while (true) {
    size_t digits = 0;
    unsigned v = 0;
    while (i < n && h[i] >= '0' && h[i] <= '9' && digits < 4) {
      v = v * 10 + (unsigned)(h[i] - '0');
      ++i;
      ++digits;
    }
    if (digits == 0 || digits > 3 || v > 255) return false;
    if (digits > 1 && h[i - digits] == '0') return false;  // leading zero
    ++parts;
    if (i == n) return parts == 4;
    if (h[i] != '.' || parts == 4) return false;
    ++i;
  }
}

// True when the request's Host header value is acceptable: missing/empty
// (HTTP/1.0 clients), an IPv4 literal, `app_name` or `app_name`.local (ASCII
// case-insensitive), each optionally followed by ":<1-5 digits>". IPv6
// literals ("[...]"), a trailing dot and anything else are rejected.
inline bool host_allowed(const std::string &host_header, std::string_view app_name) {
  const std::string hv = trim_ws(host_header);
  if (hv.empty()) return true;
  std::string_view h(hv);
  const size_t colon = h.find(':');
  if (colon != std::string_view::npos) {
    const std::string_view port = h.substr(colon + 1);
    if (port.empty() || port.size() > 5) return false;
    for (const char c : port)
      if (c < '0' || c > '9') return false;
    h = h.substr(0, colon);
  }
  if (h.empty()) return false;
  if (is_ipv4_literal(h)) return true;
  if (app_name.empty()) return false;
  if (detail::ascii_ieq(h, app_name)) return true;
  return h.size() == app_name.size() + 6 && detail::ascii_ieq(h.substr(0, app_name.size()), app_name) &&
         detail::ascii_ieq(h.substr(app_name.size()), ".local");
}

// True when an Origin header value names the same authority as the request's
// Host header: "http://" or "https://" + exactly the Host value (ASCII
// case-insensitive, port included), no path. "null", other schemes and an
// empty Host never match.
inline bool origin_matches_host(const std::string &origin, const std::string &host_header) {
  const std::string o = trim_ws(origin);
  const std::string h = trim_ws(host_header);
  if (h.empty()) return false;
  std::string_view rest(o);
  if (rest.size() > 7 && detail::ascii_ieq(rest.substr(0, 7), "http://")) rest.remove_prefix(7);
  else if (rest.size() > 8 && detail::ascii_ieq(rest.substr(0, 8), "https://")) rest.remove_prefix(8);
  else return false;
  return detail::ascii_ieq(rest, h);
}

// True when a Content-Type header value's media type is application/json
// (ASCII case-insensitive; parameters after ';' such as charset ignored).
inline bool content_type_is_json(const std::string &ctype) {
  const size_t semi = ctype.find(';');
  return detail::ascii_ieq(trim_ws(ctype.substr(0, semi)), "application/json");
}

// =====================================================================
// 11. Firmware upload stream (POST /api/firmware)
//
// The multipart -> OTA state machine of webui.h's route_firmware, moved here
// unchanged so the host tests can drive it; the IDF calls come in through
// `io` and every outcome comes back as an OtaResult, which route_firmware
// turns into the response (see the ABORT-PATH MAP there).
// =====================================================================

enum OtaResult : int {
  kOtaOk = 0,        // the file is complete and io.end() accepted it (caller selects + reboots)
  kOtaBadRequest,    // part headers oversized/truncated or not field "file"; OTA never opened
  kOtaBadImage,      // first byte not 0xE9, empty/truncated file, or io.end() rejected the image
  kOtaTooLarge,      // the file is larger than part_size
  kOtaUpdateFailed,  // io.begin() or io.write() failed
  kOtaDisconnected,  // io.read() returned <= 0: the client is gone, no reply possible
};

// Streams one multipart upload (the request body, `remaining` = its
// Content-Length) into the OTA target; `boundary` is the closing-delimiter
// search string "\r\n--<boundary parameter>". IO:
//   int  read(uint8_t *dst, size_t cap)    > 0 bytes read, <= 0 client gone
//   bool begin()                           open the OTA update
//   bool write(const uint8_t *p, size_t n) append file bytes
//   bool end()                             validate; the handle is gone either way
//   void abort()                           drop the OTA update
// Guarantees: begin() only after the first file byte is known to be 0xE9 or
// not yet received; after a successful begin() exactly one of end()/abort()
// is called; nothing is written past part_size + chunk_size bytes.
// chunk/tail are caller buffers of chunk_size/tail_size bytes; tail_size must
// be >= boundary.size() - 1 and < chunk_size (webui.h: 1024/256).
template <typename IO>
inline int ota_stream(IO &io, const std::string &boundary, size_t remaining, size_t part_size,
                      uint8_t *chunk, size_t chunk_size, uint8_t *tail, size_t tail_size) {
  // ---- Phase 1: part headers (mirror handle_upload step 1) — read until
  // the blank line; file bytes may already be in the buffer.
  size_t have = 0;
  const uint8_t *data = nullptr;  // first file byte
  while (data == nullptr) {
    if (have == chunk_size || remaining == 0) return kOtaBadRequest;  // headers oversized / truncated
    const size_t want = (chunk_size - have < remaining) ? (chunk_size - have) : remaining;
    const int n = io.read(chunk + have, want);
    if (n <= 0) return kOtaDisconnected;  // client gone before the headers: nothing opened
    have += (size_t) n;
    remaining -= (size_t) n;
    const auto *e = (const uint8_t *) memmem(chunk, have, "\r\n\r\n", 4);
    if (e != nullptr) data = e + 4;
  }

  // The part must be the "file" field (the page's FormData: name="file").
  if (memmem(chunk, (size_t) (data - chunk), "name=\"file\"", 11) == nullptr) return kOtaBadRequest;

  // ---- Phase 2: image magic BEFORE opening the OTA — the first file byte
  // must be 0xE9 (ESP image magic), so a bad file never touches the partition.
  size_t count = have - (size_t) (data - chunk);  // file bytes already buffered
  if (count > 0 && chunk[data - chunk] != 0xE9) return kOtaBadImage;
  memmove(chunk, data, count);  // file bytes to chunk[0..count)

  // ---- Phase 3: open the OTA update.
  if (!io.begin()) return kOtaUpdateFailed;

  // ---- Phase 4: stream. Invariant: chunk[0..m) holds the UNPROCESSED
  // bytes (the sliding tail copied to the front + the fresh read);
  // committed counts the file bytes already written to OTA; the closing
  // boundary can only straddle the processed/unprocessed edge if it starts
  // within the last (boundary size - 1) bytes of the stream so far, and the
  // tail keeps the last min(m, tail_size) >= boundary size - 1 bytes — so a
  // boundary is never missed, and committing chunk[0..m-keep) is safe
  // whenever the search over the whole unprocessed region found none.
  size_t committed = 0;
  size_t m = count;
  size_t tlen = 0;
  bool magic_checked = (count > 0);  // phase 2 checked the first byte
  for (;;) {
    // a) closing boundary in the unprocessed region? ("\r\n--<boundary>"
    //    matches the closing delimiter's prefix; the trailing "--" + CRLF
    //    after the match is delimiter overhead, not file data. A false
    //    positive inside image data is astronomically unlikely (browser-
    //    random boundary) AND safe: it truncates the file, io.end()
    //    rejects the truncated image -> kOtaBadImage.)
    const auto *b = (m > 0) ? (const uint8_t *) memmem(chunk, m, boundary.data(), boundary.size())
                            : nullptr;
    if (b != nullptr) {
      const size_t take = (size_t) (b - chunk);
      if (take > 0) {
        if (!io.write(chunk, take)) {
          io.abort();
          return kOtaUpdateFailed;
        }
        committed += take;
      }
      // b) the file is complete: committed == the exact file length.
      if (committed == 0) {
        io.abort();
        return kOtaBadImage;  // empty file
      }
      if (committed > part_size) {  // a file within the caller's Content-Length slack
        io.abort();
        return kOtaTooLarge;
      }
      // c) validate the image. io.end() consumes the handle whatever its
      //    result — a failed end needs NO abort.
      if (!io.end()) return kOtaBadImage;
      return kOtaOk;
    }
    // e) no boundary: commit the safe prefix, keep the sliding tail.
    const size_t keep = (m < tail_size) ? m : tail_size;
    const size_t commit = m - keep;
    if (commit > 0) {
      if (!io.write(chunk, commit)) {
        io.abort();
        return kOtaUpdateFailed;
      }
      committed += commit;
      if (committed > part_size) {  // defensive (see above)
        io.abort();
        return kOtaTooLarge;
      }
    }
    memcpy(tail, chunk + commit, keep);
    tlen = keep;
    m = 0;
    // f) read the next chunk: tail to the chunk front, then fresh bytes.
    if (remaining == 0) {
      io.abort();  // body exhausted without a closing boundary: truncated/malformed
      return kOtaBadImage;
    }
    if (tlen > 0) memcpy(chunk, tail, tlen);
    const size_t cap = (chunk_size - tlen < remaining) ? (chunk_size - tlen) : remaining;
    const int n = io.read(chunk + tlen, cap);
    if (n <= 0) {
      io.abort();  // interrupted upload: NEVER commit
      return kOtaDisconnected;
    }
    remaining -= (size_t) n;
    m = tlen + (size_t) n;
    // g) magic check for the phase-1-ended-exactly-at-the-header case:
    //    chunk[0] is the first file byte (the tail was empty).
    if (!magic_checked) {
      magic_checked = true;
      if (chunk[0] != 0xE9) {
        io.abort();
        return kOtaBadImage;
      }
    }
    // loop: process the new chunk[0..m) at (a)
  }
}

}  // namespace webui_logic