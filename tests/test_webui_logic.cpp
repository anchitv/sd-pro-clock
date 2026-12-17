// tests/test_webui_logic.cpp — host-side tests for webui_logic.h (stage 5, task 2a).
//
// Pure logic, no ESPHome/IDF. Run it through the project's single test entry
// point, from the project root:
//   tools/run_tests.sh
// or build and run it directly (this host has no g++; zig's bundled clang is
// the compiler — `zig` is on PATH or under ~/.cache/uv/archive-v0/*/ziglang/):
//   zig c++ -std=gnu++20 -Wall -Wextra -fsanitize=undefined -I. -Icomponents/sd_pro_clock \
//       tests/test_webui_logic.cpp -o /tmp/twl && /tmp/twl
// Add `-target x86-linux-musl -static` (drop -fsanitize) for a 32-bit build:
// the target's `long` is 32-bit, which the integer-boundary checks cover.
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

  // Each banned char, at first / last / middle position: the host-string
  // breakers @ : / # ? % and space.
  const std::string banned("@:/ #?%");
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
  CHECK_EQ(validate_password("!$&()*+,;=", 10), 0);
  CHECK_EQ(validate_password("<>[]^_`{|}~-.", 13), 0);
  // Every byte 0x21..0x7E except the six breakers passes; every other byte fails.
  for (int c = 0; c < 256; ++c) {
    const std::string pw = std::string("abcdefg") + (char) c;  // 8 bytes
    const bool breaker = c == '@' || c == ':' || c == '/' || c == '#' || c == '?' || c == '%';
    const bool ok = c >= 0x21 && c <= 0x7E && !breaker;
    CHECK_EQ(validate_password(pw.data(), pw.size()), ok ? 0 : 3);
  }

  // UTF-8 bytes are rejected (Basic auth is latin-1 in aiohttp).
  std::string utf8 = "pass\xC3\xA4word";  // 'ä' as 2 UTF-8 bytes, 10 bytes total
  CHECK_EQ(validate_password(utf8.c_str(), utf8.size()), 3);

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
  // Edges of the allowed range: '!' (0x21) and '~' (0x7E) pass; space (0x20),
  // DEL (0x7F), 0x80 and 0xFF fail.
  CHECK_EQ(validate_password("!abcdefg", 8), 0);
  CHECK_EQ(validate_password("~abcdefg", 8), 0);
  CHECK_EQ(validate_password(" abcdefg", 8), 3);
  CHECK_EQ(validate_password("\x7F" "abcdefg", 8), 3);
  CHECK_EQ(validate_password("\x80" "abcdefg", 8), 3);
  CHECK_EQ(validate_password("\xFF" "abcdefg", 8), 3);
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

  // 64-bit clock: a lock straddling 2^32 ms is exact (no wrap).
  Lockout w{};
  const uint64_t base = 0xFFFFFF00ull;
  for (int i = 0; i < 5; ++i) lockout_on_failure(w, base + (uint64_t) i);  // 5th at base+4
  const uint64_t until = w.lock_until_ms;
  CHECK_EQ(until, 0x10000E964ull);  // base + 4 + 60000, past 2^32
  CHECK(lockout_locked(w, 0xFFFFFFFFull));
  CHECK_EQ(lockout_retry_after_s(w, 0xFFFFFFFFull), 60u);
  CHECK(lockout_locked(w, until - 1));
  CHECK(!lockout_locked(w, until));
  CHECK(!lockout_locked(w, until + 1));
}

// Max number of times in any rolling window [t_i, t_i + win) (ts ascending).
static size_t max_rolling(const std::vector<uint64_t> &ts, uint64_t win) {
  size_t mx = 0;
  for (size_t i = 0, j = 0; i < ts.size(); ++i) {
    while (j < ts.size() && ts[j] < ts[i] + win) ++j;
    if (j - i > mx) mx = j - i;
  }
  return mx;
}

// One attacker step as route_login does it: refused (423) without a password
// check while locked, else a failed check. Returns true when checked.
static bool attempt(LockoutTable &t, uint32_t ip, uint64_t now, std::vector<uint64_t> &checked) {
  if (lockout_locked(t, ip, now)) return false;
  lockout_on_failure(t, ip, now);
  checked.push_back(now);
  return true;
}

// Per-client lockout table: 5 failures -> 60 s per IP, 8 slots (never evicting
// a locked or recently failing entry), global ceiling 20 per rolling 60 s.
static void test_lockout_table() {
  const uint64_t day = 86400000ull;
  LockoutTable t{};
  const uint32_t A = 0x0A00000Au, B = 0x0B00000Bu;
  // Unknown clients: never locked, 5 tries, no slot taken by a lookup.
  CHECK(!lockout_locked(t, A, 0));
  CHECK_EQ(lockout_tries_left(t, A), 5);
  CHECK_EQ(lockout_retry_after_s(t, A, 0), 0u);
  CHECK(lockout_find(t, A) == nullptr);

  // A fails 5 times: A is locked, B is not (the global-lockout bug).
  for (uint32_t i = 0; i < 4; ++i) lockout_on_failure(t, A, 1000 + i);
  CHECK_EQ(lockout_tries_left(t, A), 1);
  CHECK(!lockout_locked(t, A, 1004));
  lockout_on_failure(t, A, 1004);
  CHECK(lockout_locked(t, A, 1004));
  CHECK_EQ(lockout_retry_after_s(t, A, 1004), 60u);
  CHECK_EQ(lockout_tries_left(t, A), 0);
  CHECK(!lockout_locked(t, B, 1004));
  CHECK_EQ(lockout_tries_left(t, B), 5);
  // B fails once while A is locked: B has its own streak.
  lockout_on_failure(t, B, 2000);
  CHECK_EQ(lockout_tries_left(t, B), 4);
  CHECK(lockout_locked(t, A, 2000));
  // A failing while locked does not extend the lock.
  lockout_on_failure(t, A, 30000);
  CHECK_EQ(lockout_retry_after_s(t, A, 30000), 32u);  // until 61004
  // B succeeds: its entry is freed (fresh 5 tries); A is untouched.
  lockout_on_success(t, B);
  CHECK(lockout_find(t, B) == nullptr);
  CHECK_EQ(lockout_tries_left(t, B), 5);
  CHECK(lockout_locked(t, A, 61003));
  // IP 0 ("unknown") is an ordinary key.
  lockout_on_failure(t, 0, 61003);
  CHECK_EQ(lockout_tries_left(t, 0), 4);
  CHECK_EQ(lockout_tries_left(t, A), 0);
  // A's lock expires at 61004; the expired entry is freed lazily on the read.
  CHECK(!lockout_locked(t, A, 61004));
  CHECK(lockout_find(t, A) == nullptr);
  CHECK_EQ(lockout_tries_left(t, A), 5);

  // Full table of IDLE entries: 8 clients fail once each; 60 s later a 9th
  // failing client evicts the least recently used one; a lookup never evicts.
  LockoutTable f{};
  for (uint32_t ip = 1; ip <= 8; ++ip) lockout_on_failure(f, ip, 100 * ip);
  for (uint32_t ip = 1; ip <= 8; ++ip) CHECK(lockout_find(f, ip) != nullptr);
  CHECK(lockout_locked(f, 9, 1000));    // no slot free or idle yet: refused...
  CHECK_EQ(lockout_retry_after_s(f, 9, 1000), 60u);  // ...until client 1 idles (60100)
  lockout_on_failure(f, 9, 1000);       // refused: nothing recorded
  CHECK(lockout_find(f, 9) == nullptr);
  CHECK(lockout_find(f, 1) != nullptr);
  lockout_on_failure(f, 1, 900 + 60000);   // client 1 fails again: most recent
  CHECK(!lockout_locked(f, 9, 61000));      // clients 2..8 are idle now
  lockout_on_failure(f, 9, 61000);          // evicts client 2 (the LRU idle entry)
  CHECK(lockout_find(f, 2) == nullptr);
  CHECK(lockout_find(f, 1) != nullptr);
  CHECK(lockout_find(f, 9) != nullptr);
  CHECK_EQ(lockout_tries_left(f, 9), 4);   // the new client starts fresh
  CHECK_EQ(lockout_tries_left(f, 1), 3);   // client 1 kept its streak (2 failures)
  lockout_on_failure(f, 10, 61100);        // evicts client 3
  CHECK(lockout_find(f, 3) == nullptr);
  CHECK(lockout_find(f, 10) != nullptr);

  // Idle boundary: an unlocked entry is evictable exactly kLockoutIdleMs
  // after its client's last failure — not at +59999, yes at +60000.
  CHECK_EQ(kLockoutIdleMs, 60000ull);
  {
    LockoutTable ib{};
    for (uint32_t ip = 1; ip <= 8; ++ip) lockout_on_failure(ib, ip, 1000);  // all last failed at 1000
    CHECK(lockout_locked(ib, 9, 1000 + 59999));
    CHECK_EQ(lockout_retry_after_s(ib, 9, 1000 + 59999), 1u);  // 1 ms left -> 1 s
    lockout_on_failure(ib, 9, 1000 + 59999);                    // refused: nothing evicted
    for (uint32_t ip = 1; ip <= 8; ++ip) CHECK(lockout_find(ib, ip) != nullptr);
    CHECK(!lockout_locked(ib, 9, 1000 + 60000));
    lockout_on_failure(ib, 9, 1000 + 60000);  // evicts client 1 (lowest use counter)
    CHECK(lockout_find(ib, 9) != nullptr);
    CHECK(lockout_find(ib, 1) == nullptr);
  }

  // A LOCKED entry is never evicted, nor a recently failing one: the victim
  // is the least recently used IDLE entry, even when a busy one is older.
  LockoutTable g{};
  for (int i = 0; i < 5; ++i) lockout_on_failure(g, A, 10 + i);   // A locked until 60014, oldest
  for (uint32_t ip = 1; ip <= 6; ++ip) lockout_on_failure(g, ip, 20 + ip);  // idle at ~60020+
  lockout_on_failure(g, B, 50000);                                // B recent (idle at 110000)
  CHECK(lockout_locked(g, 77, 50001));     // full, nothing idle: refused
  CHECK(!lockout_locked(g, 77, 60030));    // A expired (freed lazily) and 1..6 idle
  CHECK(lockout_find(g, A) == nullptr);    // the expired lock freed A's slot
  lockout_on_failure(g, 77, 60030);        // takes A's freed slot
  lockout_on_failure(g, 88, 60031);        // full again: evicts client 1 (LRU idle), not B
  CHECK(lockout_find(g, 77) != nullptr);
  CHECK(lockout_find(g, 88) != nullptr);
  CHECK(lockout_find(g, 1) == nullptr);
  CHECK(lockout_find(g, B) != nullptr);
  // A success frees exactly the caller's slot, so the next new client takes it.
  lockout_on_success(g, 77);
  CHECK(lockout_find(g, 77) == nullptr);
  lockout_on_failure(g, 99, 60040);
  CHECK(lockout_find(g, 99) != nullptr);
  CHECK(lockout_find(g, 88) != nullptr);
  CHECK(lockout_find(g, B) != nullptr);

  // All 8 slots LOCKED: a client without an entry is refused before its
  // password is checked, retry_after = the soonest expiry; its failure is not
  // recorded. (Built directly: 40 failures would trip the global ceiling.)
  LockoutTable full{};
  for (int i = 0; i < kLockoutSlots; ++i) {
    full.e[i].used = true;
    full.e[i].ip = 100 + (uint32_t) i;
    full.e[i].last_use = (uint32_t) i + 1;
    full.e[i].last_ms = 1000;
    full.e[i].l.fails = 5;
    full.e[i].l.lock_until_ms = 50000 + 1000 * (uint64_t) i;  // soonest: slot 0 at 50000
  }
  full.tick = kLockoutSlots;
  CHECK(lockout_locked(full, 7, 10000));
  CHECK_EQ(lockout_retry_after_s(full, 7, 10000), 40u);
  CHECK_EQ(lockout_retry_after_s(full, 107, 10000), 47u);  // a locked client: its own lock
  lockout_on_failure(full, 7, 10000);                      // refused: nothing recorded
  CHECK(lockout_find(full, 7) == nullptr);
  CHECK_EQ(full.fail_n, 0);
  for (int i = 0; i < kLockoutSlots; ++i) CHECK_EQ(full.e[i].ip, 100 + (uint32_t) i);
  // When slot 0's lock expires the new client may try again and takes that slot.
  CHECK(!lockout_locked(full, 7, 50000));
  lockout_on_failure(full, 7, 50000);
  CHECK_EQ(full.e[0].ip, 7u);
  CHECK(lockout_locked(full, 101, 50000));  // the others stay locked

  // Global ceiling: 20 failures across clients within a rolling 60 s lock
  // everyone for 60 s.
  CHECK_EQ(kGlobalMaxFails, 20);
  CHECK_EQ(kGlobalWindowMs, 60000ull);
  LockoutTable c{};
  for (int k = 0; k < 19; ++k) lockout_on_failure(c, 1 + (uint32_t) (k % 4), 1000 + 1000 * (uint64_t) k);
  CHECK(!lockout_global_locked(c, 19000));
  CHECK(!lockout_locked(c, 55, 19000));          // a fresh client may still try
  lockout_on_failure(c, 55, 20000);              // the 20th failure within 60 s
  CHECK(lockout_global_locked(c, 20000));
  CHECK(lockout_locked(c, 56, 20000));           // even a client that never failed
  CHECK_EQ(lockout_retry_after_s(c, 56, 20000), 60u);
  CHECK_EQ(lockout_tries_left(c, 56), 5);        // per-IP counters are separate
  lockout_on_failure(c, 56, 30000);              // refused: no-op
  CHECK(lockout_find(c, 56) == nullptr);
  CHECK_EQ(lockout_retry_after_s(c, 56, 30000), 50u);  // not extended
  lockout_on_success(c, 4);                      // a success does not lift the global lock
  CHECK(lockout_global_locked(c, 30000));
  CHECK(lockout_locked(c, 56, 79999));
  CHECK(!lockout_locked(c, 56, 80000));          // expired, and cleared lazily
  CHECK(!c.global_on);
  // retry_after is the LONGER of the global and the client's own lock.
  LockoutTable c2{};
  for (int k = 0; k < 15; ++k) lockout_on_failure(c2, 1 + (uint32_t) (k / 5), 1000 + (uint64_t) k);  // 3 IPs locked
  for (int k = 0; k < 5; ++k) lockout_on_failure(c2, 9, 30000 + (uint64_t) k);  // 20th at 30004
  CHECK(lockout_global_locked(c2, 30004));
  CHECK_EQ(lockout_retry_after_s(c2, 9, 30004), 60u);   // own lock == global (both from 30004)
  CHECK_EQ(lockout_retry_after_s(c2, 1, 30004), 60u);   // own lock ends 61004, global 90004
  CHECK(!lockout_locked(c2, 1, 90004));
  // 20 failures spread just over 60 s: no lock (the 20th-most-recent is 60 s old).
  // (5 clients, <= 4 failures each: no per-IP lock, no slot pressure.)
  LockoutTable c3{};
  for (int k = 0; k < 19; ++k) lockout_on_failure(c3, 10 + (uint32_t) (k % 5), (uint64_t) k);
  lockout_on_failure(c3, 6, 60000);
  CHECK(!lockout_global_locked(c3, 60000));
  lockout_on_failure(c3, 7, 60000);  // now failures 1..18 + 2 within 60 s: 20 -> lock
  CHECK(lockout_global_locked(c3, 60000));

  // Boundary burst (what a fixed window let through: 19 at the end of one
  // window + 20 at the start of the next): one failure at 0, 18 at 59900,
  // then a burst from 60000 — at most 20 checks in any rolling 60 s. (8
  // rotating clients, <= 3 checks each: neither per-IP rule interferes.)
  {
    LockoutTable bb{};
    std::vector<uint64_t> checked;
    uint32_t n = 0;
    attempt(bb, 1000 + n++ % 8, 0, checked);
    for (int k = 0; k < 18; ++k) attempt(bb, 1000 + n++ % 8, 59900 + (uint64_t) k, checked);
    for (int k = 0; k < 30; ++k) attempt(bb, 1000 + n++ % 8, 60000 + (uint64_t) k, checked);
    CHECK_EQ(max_rolling(checked, 60000), (size_t) 20);
    CHECK_EQ(checked.size(), (size_t) 21);  // 0 + 18 + 2 (60000 does not trip; 60001 does)
  }

  // Stale locks far past expiry, with times beyond 2^32 ms (+25 and +50 days:
  // where a 32-bit compare would read an expired lock as active again).
  {
    const uint64_t T = 5000000000ull;
    LockoutTable s{};
    for (int i = 0; i < 5; ++i) lockout_on_failure(s, A, T + (uint64_t) i);            // A locked
    for (int k = 0; k < 15; ++k) lockout_on_failure(s, 1 + (uint32_t) (k / 5), T + 10 + (uint64_t) k);
    CHECK(lockout_global_locked(s, T + 30));
    CHECK(lockout_locked(s, A, T + 30));
    LockoutTable s50 = s;  // the same state, first read 50 days later
    CHECK(!lockout_locked(s, 77, T + 25 * day));
    CHECK(!lockout_locked(s, A, T + 25 * day));
    CHECK(!s.global_on);                     // cleared
    CHECK(lockout_find(s, A) == nullptr);    // expired entries freed
    CHECK(!lockout_locked(s, 77, T + 50 * day));
    CHECK(!lockout_locked(s50, A, T + 50 * day));
    CHECK(!lockout_locked(s50, 77, T + 50 * day));
    CHECK_EQ(lockout_retry_after_s(s50, 1, T + 50 * day), 0u);
    // ...and logins work normally again: one failure is just one failure.
    lockout_on_failure(s50, A, T + 50 * day);
    CHECK_EQ(lockout_tries_left(s50, A), 4);
    CHECK(!lockout_locked(s50, A, T + 50 * day));
    // Eight stale locked entries do not refuse a new client weeks later.
    LockoutTable s8 = full;  // locks ended at 50000..57000
    CHECK(!lockout_locked(s8, 7, T + 25 * day));
    lockout_on_failure(s8, 7, T + 25 * day);
    CHECK(lockout_find(s8, 7) != nullptr);
    // A single Lockout far past expiry, beyond 2^32.
    Lockout one{};
    for (int i = 0; i < 5; ++i) lockout_on_failure(one, T + (uint64_t) i);
    CHECK(lockout_locked(one, T + 59999));
    CHECK(!lockout_locked(one, T + 25 * day));
    CHECK(!lockout_locked(one, T + 50 * day));
  }

  // Table times straddling a multiple of 2^32 ms: exact only with a 64-bit
  // `now` all the way through (a uint32-narrowed now would read 30004 ms past
  // the boundary as ~4 ms and keep both locks on for ~49.7 days).
  {
    const uint64_t W = 3ull << 32;  // a multiple of 2^32 ms (~149 days of uptime)
    const uint64_t T = W - 30000;
    LockoutTable x{};
    for (int i = 0; i < 5; ++i) lockout_on_failure(x, A, T + (uint64_t) i);  // locked until W + 30004
    CHECK(lockout_locked(x, A, W - 1));
    CHECK(lockout_locked(x, A, W + 1));
    CHECK_EQ(lockout_retry_after_s(x, A, W), 31u);  // 30004 ms left
    CHECK(lockout_locked(x, A, W + 30003));
    CHECK(!lockout_locked(x, A, W + 30004));
    CHECK(lockout_find(x, A) == nullptr);           // expired entry freed
    // Global ceiling across the boundary: 10 failures before W, 10 after.
    LockoutTable y{};
    for (int k = 0; k < 10; ++k) lockout_on_failure(y, 1 + (uint32_t) (k % 4), W - 10000 + (uint64_t) k);
    CHECK(!lockout_global_locked(y, W));
    for (int k = 0; k < 10; ++k) lockout_on_failure(y, 5 + (uint32_t) (k % 4), W + (uint64_t) k);
    CHECK(lockout_global_locked(y, W + 9));         // 20th failure at W + 9
    CHECK_EQ(lockout_retry_after_s(y, 77, W + 9), 60u);
    CHECK(lockout_locked(y, 77, W + 60008));
    CHECK(!lockout_locked(y, 77, W + 60009));
    CHECK(!y.global_on);
  }

  // The audit's bypass: an attacker cycling 9 source IPs, one guess every
  // 100 ms for 10 minutes. With the global ceiling: exactly 20 checks in the
  // first minute and never more than 20 in ANY rolling 60 s.
  {
    LockoutTable atk{};
    std::vector<uint64_t> checked;
    for (uint32_t k = 0; k < 6000; ++k) attempt(atk, 1 + k % 9, 1000 + 100 * (uint64_t) k, checked);
    size_t first_min = 0;
    for (uint64_t tm : checked)
      if (tm < 61000) ++first_min;
    CHECK_EQ(first_min, (size_t) 20);
    CHECK(max_rolling(checked, 60000) <= 20);
    CHECK(checked.size() >= 20);
  }
  // The same attack with the global ceiling switched off guards the slot rule
  // on its own: locked and recently failing entries are never evicted, so
  // the 8 slots allow at most 8 x 5 = 40 checks per rolling 60 s (plain LRU
  // eviction let all 6000 through).
  {
    LockoutTable atk{};
    atk.ceiling_on = false;
    std::vector<uint64_t> checked;
    for (uint32_t k = 0; k < 6000; ++k) attempt(atk, 1 + k % 9, 1000 + 100 * (uint64_t) k, checked);
    CHECK(max_rolling(checked, 60000) <= 40);
    CHECK(checked.size() <= 40 * 10);
    // ...and with 20 cycling IPs.
    LockoutTable atk20{};
    atk20.ceiling_on = false;
    std::vector<uint64_t> checked20;
    for (uint32_t k = 0; k < 6000; ++k) attempt(atk20, 1 + k % 20, 1000 + 100 * (uint64_t) k, checked20);
    CHECK(max_rolling(checked20, 60000) <= 40);
  }
}

// ---------------------------------------------------------------- sessions

static void test_sessions() {
  Sessions s{};
  CHECK_EQ(sessions_count(s), 0);

  // Hex encoding is lowercase, 32 chars + NUL.
  uint8_t r[16];
  for (int i = 0; i < 16; ++i) r[i] = (uint8_t)i;  // 00 01 ... 0f
  char out[33];
  CHECK_EQ(sessions_issue(s, r, 1000, out), 0);  // returns the slot used
  CHECK_STR(out, "000102030405060708090a0b0c0d0e0f");
  CHECK_EQ(out[32], '\0');
  CHECK_EQ(sessions_count(s), 1);
  CHECK_EQ(s.slots[0].issued_ms, 1000u);
  CHECK_EQ(s.slots[0].last_ms, 1000u);

  // Fill the remaining slots.
  for (int i = 1; i < 4; ++i) {
    for (int j = 0; j < 16; ++j) r[j] = (uint8_t)(i * 16 + j);
    CHECK_EQ(sessions_issue(s, r, 1000 + i, out), i);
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
  CHECK_EQ(sessions_issue(s, r, 9999, out5), 0);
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
  CHECK_EQ(sessions_issue(t, re, 4000, e), 0);  // evicts lowest-index oldest -> slot 0
  CHECK_EQ(sessions_lookup(t, a), -1);   // slot 0 evicted
  CHECK_EQ(sessions_lookup(t, b), 1);    // slot 1 kept (higher index of the tie)
  CHECK_EQ(sessions_lookup(t, e), 0);

  // revoke_all empties the table.
  sessions_revoke_all(s);
  CHECK_EQ(sessions_count(s), 0);
  CHECK_EQ(sessions_lookup(s, out5), -1);
  for (int i = 0; i < 4; ++i) CHECK_EQ(s.slots[i].token[0], '\0');

  // ---- expiry (C10): 1 h idle, 24 h absolute; 64-bit ms clock.
  CHECK_EQ(kSessionIdleMs, 3600000ull);
  CHECK_EQ(kSessionMaxMs, 86400000ull);
  Sessions x{};
  char tk[33];
  const uint64_t t0 = 5000000000ull;  // past 2^32 ms: no 32-bit wrap anywhere
  memset(ra, 0x61, 16);
  CHECK_EQ(sessions_issue(x, ra, t0, tk), 0);
  CHECK_EQ(sessions_check(x, tk, t0 + kSessionIdleMs - 1), 0);  // just inside idle
  CHECK_EQ(x.slots[0].last_ms, t0 + kSessionIdleMs - 1);       // the hit restarted the idle timer
  CHECK_EQ(sessions_check(x, "nope", t0 + kSessionIdleMs), -1);  // a miss touches nothing
  CHECK_EQ(sessions_check(x, tk, 2 * kSessionIdleMs + t0 - 2), 0);  // idle 1 h - 1 ms again
  // idle timeout: one full hour after the last hit -> gone, slot freed
  CHECK_EQ(sessions_check(x, tk, 3 * kSessionIdleMs + t0 - 2), -1);
  CHECK_EQ(sessions_count(x), 0);
  CHECK_EQ(sessions_check(x, tk, 3 * kSessionIdleMs + t0 - 2), -1);  // stays dead
  // absolute lifetime: kept busy every 30 min, still dies at issue + 24 h
  CHECK_EQ(sessions_issue(x, ra, t0, tk), 0);
  uint64_t now = t0;
  bool alive = true;
  while (now + 1800000ull < t0 + kSessionMaxMs) {
    now += 1800000ull;
    alive = alive && sessions_check(x, tk, now) == 0;
  }
  CHECK(alive);
  CHECK_EQ(sessions_check(x, tk, t0 + kSessionMaxMs - 1), 0);
  CHECK_EQ(sessions_check(x, tk, t0 + kSessionMaxMs), -1);
  CHECK_EQ(sessions_count(x), 0);
  // A clock reading earlier than the slot (cannot happen with the 64-bit
  // clock; defensive) counts as age 0, not as a huge unsigned age.
  CHECK_EQ(sessions_issue(x, ra, t0, tk), 0);
  CHECK_EQ(sessions_check(x, tk, t0 - 10), 0);
  // issue frees expired slots first: an expired session is not "the oldest
  // live one" to evict — a fresh table fills free slots, then evicts.
  Sessions y{};
  char y0[33], y1[33], y2[33], y3[33], y4[33];
  memset(ra, 1, 16); sessions_issue(y, ra, 0, y0);
  memset(ra, 2, 16); sessions_issue(y, ra, kSessionIdleMs - 1, y1);  // slot 0 still alive
  memset(ra, 3, 16); sessions_issue(y, ra, kSessionIdleMs - 1, y2);
  memset(ra, 4, 16); sessions_issue(y, ra, kSessionIdleMs - 1, y3);
  CHECK_EQ(sessions_count(y), 4);
  memset(ra, 5, 16);
  CHECK_EQ(sessions_issue(y, ra, kSessionIdleMs + 5, y4), 0);  // slot 0 expired -> reused
  CHECK_EQ(sessions_lookup(y, y1), 1);
  CHECK_EQ(sessions_lookup(y, y2), 2);
  CHECK_EQ(sessions_lookup(y, y3), 3);
  CHECK_EQ(sessions_lookup(y, y4), 0);

  // ---- revoke all but the caller (password change).
  CHECK_EQ(sessions_count(y), 4);
  sessions_revoke_except(y, y2);
  CHECK_EQ(sessions_count(y), 1);
  CHECK_EQ(sessions_lookup(y, y2), 2);
  CHECK_EQ(sessions_lookup(y, y1), -1);
  CHECK_EQ(sessions_lookup(y, y4), -1);
  sessions_revoke_except(y, "not-a-token");  // unknown caller: everything goes
  CHECK_EQ(sessions_count(y), 0);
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
    {"night.brightness", 0, kBrightnessCap}, {"cycle.show_for", 0, 2},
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

  // kSettingNames: exactly the 23 contract leaves, each known to
  // validate_setting (accepts some value), and nothing else is known.
  CHECK_EQ(kSettingCount, (size_t) 23);
  for (const char *nm : kSettingNames) {
    CHECK(setting_name_known(nm));
    CHECK(validate_setting(nm, 0) || validate_setting(nm, 1) || validate_setting(nm, 5));
  }
  CHECK(!setting_name_known(""));
  CHECK(!setting_name_known("Face"));
  CHECK(!setting_name_known("night"));
  CHECK(!setting_name_known("cycle.faces"));
  CHECK(!setting_name_known("cycle.faces.4"));
  CHECK(!setting_name_known("cycle.faces.00"));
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
  // `long` boundaries, width-correct: 32-bit on the target, 64-bit on 64-bit
  // hosts. +-2^31 edges hold for both widths; the 2^63 edges run only where
  // long is 64-bit and must be rejected where it is 32-bit.
  CHECK(json_get_number("{\"bg\":2147483647}", "bg", v));
  CHECK_EQ(v, 2147483647L);
  CHECK(json_get_number("{\"bg\":-2147483648}", "bg", v));
  CHECK_EQ(v, (-2147483647L - 1));
  if (sizeof(long) == 4) {
    CHECK(!json_get_number("{\"bg\":2147483648}", "bg", v));    // 2^31: overflow
    CHECK(!json_get_number("{\"bg\":-2147483649}", "bg", v));   // -2^31 - 1
    CHECK(!json_get_number("{\"bg\":4294967296}", "bg", v));    // 2^32 would wrap to 0
    CHECK(!json_get_number("{\"bg\":9223372036854775807}", "bg", v));
  } else {
    CHECK(json_get_number("{\"bg\":2147483648}", "bg", v));
    CHECK_EQ(v, (long) 2147483648LL);
    CHECK(json_get_number("{\"bg\":-2147483649}", "bg", v));
    CHECK_EQ(v, (long) -2147483649LL);
    CHECK(json_get_number("{\"bg\":9223372036854775807}", "bg", v));
    CHECK_EQ(v, (long) 9223372036854775807LL);
    CHECK(json_get_number("{\"bg\":-9223372036854775808}", "bg", v));
    CHECK_EQ(v, (long) (-9223372036854775807LL - 1));
  }
  // Reject: non-integers, quoted, overflow, malformed.
  CHECK(!json_get_number("{\"bg\":12.5}", "bg", v));
  CHECK(!json_get_number("{\"bg\":1e3}", "bg", v));
  CHECK(!json_get_number("{\"bg\":12.0}", "bg", v));
  CHECK(!json_get_number("{\"bg\":\"12\"}", "bg", v));
  CHECK(!json_get_number("{\"bg\":+1}", "bg", v));
  CHECK(!json_get_number("{\"bg\":007}", "bg", v));  // leading zero: not valid JSON
  CHECK(!json_get_number("{\"bg\":9223372036854775808}", "bg", v));  // overflow at either width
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
  // Surrogate pairs -> one 4-byte UTF-8 sequence (U+1F600, U+10000, U+10FFFF).
  CHECK(json_get_string("{\"s\":\"\\ud83d\\ude00\"}", "s", v));
  CHECK_STR(v, "\xF0\x9F\x98\x80");
  CHECK(json_get_string("{\"s\":\"\\uD800\\uDC00x\"}", "s", v));
  CHECK_STR(v, "\xF0\x90\x80\x80x");
  CHECK(json_get_string("{\"s\":\"\\udbff\\udfff\"}", "s", v));
  CHECK_STR(v, "\xF4\x8F\xBF\xBF");
  // BMP neighbours of the surrogate range still decode (3-byte UTF-8).
  CHECK(json_get_string("{\"s\":\"\\ud7ff\\ue000\"}", "s", v));
  CHECK_STR(v, "\xED\x9F\xBF\xEE\x80\x80");
  // Lone / reversed / broken surrogates -> false (they would be invalid UTF-8).
  CHECK(!json_get_string("{\"s\":\"\\ud800\"}", "s", v));             // lone high at end
  CHECK(!json_get_string("{\"s\":\"\\ud800abcdefgh\"}", "s", v));     // lone high + text
  CHECK(!json_get_string("{\"s\":\"\\udc00\"}", "s", v));             // lone low
  CHECK(!json_get_string("{\"s\":\"\\udfff\\ud800\"}", "s", v));     // reversed
  CHECK(!json_get_string("{\"s\":\"\\ud800\\ud800\"}", "s", v));     // high + high
  CHECK(!json_get_string("{\"s\":\"\\ud800\\u0041\"}", "s", v));     // high + BMP
  CHECK(!json_get_string("{\"s\":\"\\ud800\\n\"}", "s", v));         // high + other escape
  CHECK(!json_get_string("{\"s\":\"\\ud800\\udc0\"}", "s", v));      // truncated low
  CHECK(!json_get_string("{\"s\":\"\\ud800\\udczz\"}", "s", v));     // bad low digits
  // Raw control bytes inside a string -> false (JSON requires them escaped);
  // the escaped forms decode. DEL and bytes >= 0x80 stay allowed raw.
  CHECK(!json_get_string(std::string("{\"s\":\"a\nb\"}"), "s", v));
  CHECK(!json_get_string(std::string("{\"s\":\"a\tb\"}"), "s", v));
  CHECK(!json_get_string(std::string("{\"s\":\"a\x1f" "b\"}"), "s", v));
  CHECK(!json_get_string(std::string("{\"s\":\"a\0b\"}", 11), "s", v));
  CHECK(!json_get_string(std::string("{\"s\x01\":\"x\"}"), "s\x01", v));  // in a key too
  CHECK(json_get_string("{\"s\":\"a\\u0000b\"}", "s", v));
  CHECK_EQ(v, std::string("a\0b", 3));
  CHECK(json_get_string(std::string("{\"s\":\"a\x7f\xc3\xa9\"}"), "s", v));
  CHECK_STR(v, "a\x7f\xc3\xa9");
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
  check_leaves_err(__LINE__, "{\"bg\":\"3\"}", "bg");

  // Unknown leaf names abort at the FIRST one (no full flattening), even when
  // the value is a valid integer/bool; known leaves before it do not matter.
  check_leaves_err(__LINE__, "{\"x\":1}", "x");
  check_leaves_err(__LINE__, "{\"bg\":1,\"zz\":true,\"yy\":2}", "zz");
  check_leaves_err(__LINE__, "{\"night\":{\"on\":true,\"dim\":1}}", "night.dim");
  check_leaves_err(__LINE__, "{\"cycle\":{\"show\":1}}", "cycle.show");
  check_leaves_err(__LINE__, "{\"Bg\":1}", "Bg");  // case-sensitive
  {
    // The audit's 1 KB body of 2-letter keys: stops at the first key with
    // no leaves collected (it used to flatten ~145 leaves).
    std::string big = "{";
    int n = 0;
    for (char c1 = 'a'; c1 <= 'z'; c1++)
      for (char c2 = 'a'; c2 <= 'z'; c2++) {
        if (big.size() > 1010) break;
        if (n++) big += ",";
        big += "\"";
        big += c1;
        big += c2;
        big += "\":1";
      }
    big += "}";
    SettingsLeaves bl = json_settings_leaves(big);
    CHECK(!bl.ok);
    CHECK_STR(bl.error_field, "aa");
    CHECK_EQ(bl.leaves.size(), 0u);
    // Unknown names after valid leaves: the leaves so far are dropped with ok=false.
    bl = json_settings_leaves("{\"bg\":1,\"fps\":8,\"qq\":1}");
    CHECK(!bl.ok);
    CHECK_STR(bl.error_field, "qq");
  }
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

  // 5-element faces: index 4 is an unknown leaf name -> aborts there.
  check_leaves_err(__LINE__, "{\"cycle\":{\"faces\":[true,true,true,true,true]}}", "cycle.faces.4");
  check_leaves_err(__LINE__, "{\"cycle\":{\"faces\":[true,true,true,true,1]}}", "cycle.faces.4");
  // Empty faces array: legal, contributes no leaves.
  check_leaves(__LINE__, "{\"cycle\":{\"faces\":[]}}", {});

  // Repeated faces arrays: FIRST wins per leaf, no duplicate leaves (so no
  // duplicate names in changed[]), across repeated cycle objects and within one.
  check_leaves(__LINE__, "{\"cycle\":{\"faces\":[true]},\"cycle\":{\"faces\":[false]}}",
               {{"cycle.faces.0", 1}});
  check_leaves(__LINE__, "{\"cycle\":{\"faces\":[true],\"faces\":[false]}}", {{"cycle.faces.0", 1}});
  check_leaves(__LINE__,
               "{\"cycle\":{\"faces\":[true,true,true,true]},\"cycle\":{\"faces\":[false,false,false,false]}}",
               {{"cycle.faces.0", 1}, {"cycle.faces.1", 1}, {"cycle.faces.2", 1}, {"cycle.faces.3", 1}});
  // A longer second array only adds the indices the first did not set.
  check_leaves(__LINE__, "{\"cycle\":{\"faces\":[false],\"faces\":[true,true]}}",
               {{"cycle.faces.0", 0}, {"cycle.faces.1", 1}});
  // A duplicate element is skipped before its type matters (like any duplicate leaf).
  check_leaves(__LINE__, "{\"cycle\":{\"faces\":[true],\"faces\":[1]}}", {{"cycle.faces.0", 1}});
  // The second faces must still be an array (shape), and order is preserved.
  check_leaves_err(__LINE__, "{\"cycle\":{\"faces\":[true],\"faces\":1}}", "");
  r = json_settings_leaves("{\"cycle\":{\"faces\":[true,false]},\"cycle\":{\"faces\":[false,true,true]}}");
  CHECK(r.ok);
  CHECK_EQ(r.leaves.size(), 3u);
  if (r.leaves.size() == 3u) {
    CHECK_STR(r.leaves[0].first, "cycle.faces.0");
    CHECK_EQ(r.leaves[0].second, 1L);
    CHECK_STR(r.leaves[1].first, "cycle.faces.1");
    CHECK_EQ(r.leaves[1].second, 0L);
    CHECK_STR(r.leaves[2].first, "cycle.faces.2");
    CHECK_EQ(r.leaves[2].second, 1L);
  }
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

// ----------------------------------------------------- request gate (C9)

static void test_request_gate() {
  const char *app = "sd-pro-clock";
  // Missing Host (HTTP/1.0) is allowed.
  CHECK(host_allowed("", app));
  CHECK(host_allowed("  ", app));
  // IPv4 literals, with and without a port.
  CHECK(host_allowed("192.168.1.5", app));
  CHECK(host_allowed("192.168.1.5:80", app));
  CHECK(host_allowed("192.168.4.1:8080", app));
  CHECK(host_allowed("0.0.0.0", app));
  CHECK(host_allowed("255.255.255.255", app));
  CHECK(host_allowed(" 10.0.0.2 ", app));  // OWS trimmed
  CHECK(host_allowed("1.2.3.4:65535", app));
  // IPv4 edge cases rejected.
  CHECK(!host_allowed("1.2.3", app));
  CHECK(!host_allowed("256.1.1.1", app));
  CHECK(!host_allowed("1.2.3.256", app));
  CHECK(!host_allowed("1.2.3.4.5", app));
  CHECK(!host_allowed("1.2.3.4.", app));     // trailing dot
  CHECK(!host_allowed(".1.2.3.4", app));
  CHECK(!host_allowed("1..2.3", app));
  CHECK(!host_allowed("01.2.3.4", app));     // leading zero
  CHECK(!host_allowed("1.2.3.04", app));
  CHECK(!host_allowed("1234.1.1.1", app));
  CHECK(!host_allowed("1.2.3.-4", app));
  CHECK(!host_allowed("1.2.3.4x", app));
  CHECK(!host_allowed("0x7f.0.0.1", app));
  CHECK(!host_allowed("2130706433", app));   // integer form of 127.0.0.1
  // Ports: digits only, 1-5 of them.
  CHECK(!host_allowed("1.2.3.4:", app));
  CHECK(!host_allowed("1.2.3.4:abc", app));
  CHECK(!host_allowed("1.2.3.4:123456", app));
  CHECK(!host_allowed("1.2.3.4:80:80", app));
  CHECK(!host_allowed(":80", app));
  // IPv6 literals rejected.
  CHECK(!host_allowed("[::1]", app));
  CHECK(!host_allowed("[::1]:80", app));
  CHECK(!host_allowed("[fe80::1%25wlan0]", app));
  CHECK(!host_allowed("::1", app));
  // The device names, case-insensitive, optional port.
  CHECK(host_allowed("sd-pro-clock", app));
  CHECK(host_allowed("SD-PRO-CLOCK", app));
  CHECK(host_allowed("sd-pro-clock.local", app));
  CHECK(host_allowed("SD-Pro-Clock.LOCAL:80", app));
  CHECK(host_allowed("sd-pro-clock:80", app));
  // Rebinding names and near misses rejected.
  CHECK(!host_allowed("evil.com", app));
  CHECK(!host_allowed("sd-pro-clock.evil.com", app));
  CHECK(!host_allowed("sd-pro-clock.local.", app));  // trailing dot
  CHECK(!host_allowed("sd-pro-clock.", app));
  CHECK(!host_allowed("sd-pro-clock.localx", app));
  CHECK(!host_allowed("sd-pro-clock.local.evil.com", app));
  CHECK(!host_allowed("xsd-pro-clock", app));
  CHECK(!host_allowed("sd-pro-clo", app));
  CHECK(!host_allowed(".local", app));
  CHECK(!host_allowed("localhost", app));
  CHECK(!host_allowed("1.2.3.4.nip.io", app));
  // No app name known: only IPv4 literals (and a missing Host) pass.
  CHECK(!host_allowed("sd-pro-clock", ""));
  CHECK(!host_allowed(".local", ""));
  CHECK(host_allowed("192.168.1.5", ""));
  CHECK(host_allowed("", ""));

  // Origin vs Host: same authority (scheme http/https, case-insensitive).
  CHECK(origin_matches_host("http://192.168.1.5", "192.168.1.5"));
  CHECK(origin_matches_host("http://192.168.1.5:8080", "192.168.1.5:8080"));
  CHECK(origin_matches_host("HTTP://SD-PRO-CLOCK.local", "sd-pro-clock.LOCAL"));
  CHECK(origin_matches_host("https://sd-pro-clock.local", "sd-pro-clock.local"));
  CHECK(origin_matches_host(" http://10.0.0.2 ", "10.0.0.2 "));
  CHECK(!origin_matches_host("http://evil.com", "192.168.1.5"));
  CHECK(!origin_matches_host("null", "192.168.1.5"));
  CHECK(!origin_matches_host("http://192.168.1.5", ""));          // Host missing
  CHECK(!origin_matches_host("http://192.168.1.5:80", "192.168.1.5"));
  CHECK(!origin_matches_host("http://192.168.1.5", "192.168.1.5:80"));
  CHECK(!origin_matches_host("http://192.168.1.5/", "192.168.1.5"));
  CHECK(!origin_matches_host("ftp://192.168.1.5", "192.168.1.5"));
  CHECK(!origin_matches_host("192.168.1.5", "192.168.1.5"));
  CHECK(!origin_matches_host("http://", ""));
  CHECK(!origin_matches_host("http://192.168.1.50", "192.168.1.5"));

  // Content-Type: application/json media type only.
  CHECK(content_type_is_json("application/json"));
  CHECK(content_type_is_json("application/json; charset=utf-8"));
  CHECK(content_type_is_json("Application/JSON"));
  CHECK(content_type_is_json(" application/json ;charset=UTF-8"));
  CHECK(!content_type_is_json(""));
  CHECK(!content_type_is_json("text/plain"));
  CHECK(!content_type_is_json("text/plain;charset=UTF-8"));
  CHECK(!content_type_is_json("application/x-www-form-urlencoded"));
  CHECK(!content_type_is_json("multipart/form-data; boundary=x"));
  CHECK(!content_type_is_json("application/json5"));
  CHECK(!content_type_is_json("text/plain; application/json"));
}

// ------------------------------------------- firmware upload stream (task 4)

// Fake IO for ota_stream: serves `src` (the request body) with reads that
// never cross a cut position and never exceed max_read; records every call
// and flags any order violation.
struct FakeOtaIo {
  std::string src;
  size_t pos = 0;
  std::vector<size_t> cuts;
  size_t max_read = (size_t) -1;
  size_t disconnect_at = (size_t) -1;  // read returns 0 once pos reaches it
  bool begin_ok = true, end_ok = true;
  size_t write_fail_at = (size_t) -1;  // write fails once written would exceed it
  int begins = 0, ends = 0, aborts = 0, writes = 0;
  bool violation = false;
  std::string written;
  int read(uint8_t *dst, size_t cap) {
    if (pos >= src.size() || pos >= disconnect_at) return 0;
    size_t lim = std::min(cap, src.size() - pos);
    lim = std::min(lim, max_read);
    if (disconnect_at != (size_t) -1) lim = std::min(lim, disconnect_at - pos);
    for (size_t c : cuts)
      if (c > pos && c < pos + lim) lim = c - pos;
    std::memcpy(dst, src.data() + pos, lim);
    pos += lim;
    return (int) lim;
  }
  bool begin() {
    if (begins++) violation = true;
    return begin_ok;
  }
  bool write(const uint8_t *p, size_t n) {
    ++writes;
    if (begins != 1 || !begin_ok || ends || aborts || n == 0) violation = true;
    if (written.size() + n > write_fail_at) return false;
    written.append((const char *) p, n);
    return true;
  }
  bool end() {
    if (begins != 1 || ends++ || aborts) violation = true;
    return end_ok;
  }
  void abort() {
    if (begins != 1 || ends || aborts++) violation = true;
  }
};

static int run_ota(FakeOtaIo &io, const std::string &boundary, size_t part_size, size_t chunk_size,
                   size_t tail_size, size_t remaining = (size_t) -1) {
  std::vector<uint8_t> chunk(chunk_size), tail(tail_size);
  if (remaining == (size_t) -1) remaining = io.src.size();
  const int res =
      ota_stream(io, boundary, remaining, part_size, chunk.data(), chunk_size, tail.data(), tail_size);
  // Universal invariants: begin at most once; a successful begin is closed by
  // exactly one end() or abort(); a failed begin by neither.
  if (io.begins > 1) io.violation = true;
  if (io.begins == 1 && io.begin_ok && io.ends + io.aborts != 1) io.violation = true;
  if ((io.begins == 0 || !io.begin_ok) && io.ends + io.aborts != 0) io.violation = true;
  if (res == kOtaOk && (io.ends != 1 || io.aborts != 0)) io.violation = true;
  return res;
}

// Deterministic test image: 0xE9 magic, then pseudo-random bytes salted with
// near-miss delimiters (the boundary minus its last byte, and "\r\n--") so
// partial matches straddle every chunk/tail edge as the cut sweeps.
static std::string test_image(size_t n, const std::string &boundary) {
  std::string img(n, '\0');
  uint32_t x = 12345;
  for (size_t i = 0; i < n; ++i) {
    x = x * 1103515245u + 12345u;
    img[i] = (char) (x >> 16);
  }
  img[0] = (char) 0xE9;
  const std::string near1 = boundary.substr(0, boundary.size() - 1);
  for (size_t at = 7; at + near1.size() < n; at += 97) img.replace(at, near1.size(), near1);
  for (size_t at = 50; at + 4 < n; at += 131) img.replace(at, 4, "\r\n--");
  // the boundary itself must not occur inside the image
  if (img.find(boundary) != std::string::npos) img[img.find(boundary) + 2] = 'X';
  return img;
}

static void test_ota_stream() {
  // ---- small buffers (chunk 64 / tail 16) + a short part header, so the
  // sliding tail and every straddle case are exercised by a small sample.
  const std::string bnd = "XyZ123";
  const std::string delim = "\r\n--" + bnd;  // 10 bytes: tail >= 9 required
  const std::string shdr = "--" + bnd + "\r\nname=\"file\"\r\n\r\n";
  const std::string simg = test_image(300, delim);
  const std::string sbody = shdr + simg + delim + "--\r\n";
  const size_t P = 1 << 20;  // part size: plenty

  // Baseline: one read per buffer refill.
  {
    FakeOtaIo io;
    io.src = sbody;
    CHECK_EQ(run_ota(io, delim, P, 64, 16), (int) kOtaOk);
    CHECK(io.written == simg);
    CHECK(!io.violation);
  }
  // Every single cut position, and every pair of cut positions.
  int bad1 = 0, bad2 = 0;
  for (size_t c = 1; c < sbody.size(); ++c) {
    FakeOtaIo io;
    io.src = sbody;
    io.cuts = {c};
    if (run_ota(io, delim, P, 64, 16) != kOtaOk || io.written != simg || io.violation) ++bad1;
  }
  CHECK_EQ(bad1, 0);
  for (size_t c1 = 1; c1 < sbody.size(); ++c1)
    for (size_t c2 = c1 + 1; c2 < sbody.size(); ++c2) {
      FakeOtaIo io;
      io.src = sbody;
      io.cuts = {c1, c2};
      if (run_ota(io, delim, P, 64, 16) != kOtaOk || io.written != simg || io.violation) ++bad2;
    }
  CHECK_EQ(bad2, 0);
  // Fixed read sizes 1..40 bytes (1 = every byte its own read).
  int badr = 0;
  for (size_t r = 1; r <= 40; ++r) {
    FakeOtaIo io;
    io.src = sbody;
    io.max_read = r;
    if (run_ota(io, delim, P, 64, 16) != kOtaOk || io.written != simg || io.violation) ++badr;
  }
  CHECK_EQ(badr, 0);
  // The minimum legal tail (boundary size - 1 = 9) still never misses it.
  int badt = 0;
  for (size_t c = 1; c < sbody.size(); ++c) {
    FakeOtaIo io;
    io.src = sbody;
    io.cuts = {c};
    if (run_ota(io, delim, P, 64, 9) != kOtaOk || io.written != simg || io.violation) ++badt;
  }
  CHECK_EQ(badt, 0);

  // ---- production buffers (1024 / 256) + a browser-style part header.
  const std::string wbnd = "----WebKitFormBoundary7MA4YWxkTrZu0gW";
  const std::string wdelim = "\r\n--" + wbnd;
  const std::string whdr = "--" + wbnd +
                           "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"fw.ota.bin\"\r\n"
                           "Content-Type: application/octet-stream\r\n\r\n";
  const std::string wimg = test_image(3000, wdelim);
  const std::string wbody = whdr + wimg + wdelim + "--\r\n";
  int badw = 0;
  for (size_t c = 1; c < wbody.size(); ++c) {
    FakeOtaIo io;
    io.src = wbody;
    io.cuts = {c};
    if (run_ota(io, wdelim, P, 1024, 256) != kOtaOk || io.written != wimg || io.violation) ++badw;
  }
  CHECK_EQ(badw, 0);
  // Cuts around every chunk-refill edge combined with TCP-like 1460-byte reads.
  for (size_t r : {(size_t) 1, (size_t) 536, (size_t) 1460}) {
    FakeOtaIo io;
    io.src = wbody;
    io.max_read = r;
    CHECK_EQ(run_ota(io, wdelim, P, 1024, 256), (int) kOtaOk);
    CHECK(io.written == wimg);
    CHECK(!io.violation);
  }

  // ---- magic check (first file byte must be 0xE9).
  std::string bimg = simg;
  bimg[0] = 0x00;
  const std::string bbody = shdr + bimg + delim + "--\r\n";
  const size_t hdr = shdr.size();
  for (size_t c = 1; c < bbody.size(); ++c) {
    FakeOtaIo io;
    io.src = bbody;
    io.cuts = {c};
    const int res = run_ota(io, delim, P, 64, 16);
    CHECK_EQ(res, (int) kOtaBadImage);
    CHECK(io.written.empty());
    CHECK(!io.violation);
    // The header read ends EXACTLY at the first file byte only when the cut is
    // there: then the OTA is already open and gets aborted; otherwise the bad
    // byte is seen before begin() and the partition is never touched.
    CHECK_EQ(io.begins, c == hdr ? 1 : 0);
    CHECK_EQ(io.aborts, c == hdr ? 1 : 0);
  }
  {
    FakeOtaIo io;  // byte-by-byte: phase 1 always ends at the header edge
    io.src = bbody;
    io.max_read = 1;
    CHECK_EQ(run_ota(io, delim, P, 64, 16), (int) kOtaBadImage);
    CHECK_EQ(io.begins, 1);
    CHECK_EQ(io.aborts, 1);
    CHECK(!io.violation);
  }
  {
    FakeOtaIo io;  // good magic with the cut exactly at the header edge
    io.src = sbody;
    io.cuts = {hdr};
    CHECK_EQ(run_ota(io, delim, P, 64, 16), (int) kOtaOk);
    CHECK(io.written == simg);
  }

  // ---- empty file: bad_image whichever way it arrives.
  for (size_t c : {(size_t) 0, hdr, hdr + 1}) {
    FakeOtaIo io;
    io.src = shdr + delim + "--\r\n";
    if (c) io.cuts = {c};
    CHECK_EQ(run_ota(io, delim, P, 64, 16), (int) kOtaBadImage);
    CHECK(io.written.empty());
    CHECK(!io.violation);
  }

  // ---- truncated: the body ends without a closing boundary.
  {
    FakeOtaIo io;
    io.src = shdr + simg;
    CHECK_EQ(run_ota(io, delim, P, 64, 16), (int) kOtaBadImage);
    CHECK_EQ(io.aborts, 1);
    CHECK_EQ(io.ends, 0);
    CHECK(!io.violation);
  }
  {
    FakeOtaIo io;  // Content-Length shorter than the body: the same
    io.src = sbody;
    CHECK_EQ(run_ota(io, delim, P, 64, 16, sbody.size() - 8), (int) kOtaBadImage);
    CHECK_EQ(io.aborts, 1);
  }

  // ---- client gone: mid-stream -> abort, no reply; during headers -> nothing opened.
  {
    FakeOtaIo io;
    io.src = sbody;
    io.disconnect_at = hdr + 150;
    CHECK_EQ(run_ota(io, delim, P, 64, 16), (int) kOtaDisconnected);
    CHECK_EQ(io.begins, 1);
    CHECK_EQ(io.aborts, 1);
    CHECK_EQ(io.ends, 0);
    CHECK(!io.violation);
  }
  {
    FakeOtaIo io;
    io.src = sbody;
    io.disconnect_at = 10;
    CHECK_EQ(run_ota(io, delim, P, 64, 16), (int) kOtaDisconnected);
    CHECK_EQ(io.begins, 0);
  }

  // ---- size limit: exactly part_size is fine, one byte more is too_large
  // (found at the boundary), far more is caught while streaming.
  {
    FakeOtaIo io;
    io.src = sbody;
    CHECK_EQ(run_ota(io, delim, simg.size(), 64, 16), (int) kOtaOk);
  }
  {
    FakeOtaIo io;
    io.src = sbody;
    CHECK_EQ(run_ota(io, delim, simg.size() - 1, 64, 16), (int) kOtaTooLarge);
    CHECK_EQ(io.aborts, 1);
    CHECK_EQ(io.ends, 0);
    CHECK(!io.violation);
  }
  {
    FakeOtaIo io;
    io.src = wbody;
    CHECK_EQ(run_ota(io, wdelim, 100, 1024, 256), (int) kOtaTooLarge);
    CHECK_EQ(io.aborts, 1);
    CHECK(io.written.size() <= 100 + 1024);
    CHECK(!io.violation);
  }

  // ---- device-side failures.
  {
    FakeOtaIo io;
    io.src = sbody;
    io.begin_ok = false;
    CHECK_EQ(run_ota(io, delim, P, 64, 16), (int) kOtaUpdateFailed);
    CHECK_EQ(io.writes, 0);
    CHECK_EQ(io.aborts + io.ends, 0);
    CHECK(!io.violation);
  }
  for (size_t at : {(size_t) 0, (size_t) 40, (size_t) 299}) {
    FakeOtaIo io;
    io.src = sbody;
    io.write_fail_at = at;
    CHECK_EQ(run_ota(io, delim, P, 64, 16), (int) kOtaUpdateFailed);
    CHECK_EQ(io.aborts, 1);
    CHECK(!io.violation);
  }
  {
    FakeOtaIo io;  // image validation fails: bad_image, end() consumed the handle
    io.src = sbody;
    io.end_ok = false;
    CHECK_EQ(run_ota(io, delim, P, 64, 16), (int) kOtaBadImage);
    CHECK_EQ(io.ends, 1);
    CHECK_EQ(io.aborts, 0);
    CHECK(!io.violation);
  }

  // ---- part headers: oversized, wrong field, truncated by Content-Length.
  {
    FakeOtaIo io;
    io.src = "--" + bnd + "\r\nname=\"file\"; " + std::string(80, 'x') + "\r\n\r\n" + simg + delim + "--\r\n";
    CHECK_EQ(run_ota(io, delim, P, 64, 16), (int) kOtaBadRequest);
    CHECK_EQ(io.begins, 0);
  }
  {
    FakeOtaIo io;
    io.src = "--" + bnd + "\r\nname=\"other\"\r\n\r\n" + simg + delim + "--\r\n";
    CHECK_EQ(run_ota(io, delim, P, 64, 16), (int) kOtaBadRequest);
    CHECK_EQ(io.begins, 0);
  }
  {
    FakeOtaIo io;
    io.src = sbody;
    CHECK_EQ(run_ota(io, delim, P, 64, 16, 10), (int) kOtaBadRequest);
    CHECK_EQ(io.begins, 0);
  }
}

// -------------------------------------------------------------------- main

int main() {
  test_password();
  test_lockout();
  test_lockout_table();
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
  test_request_gate();
  test_ota_stream();

  if (g_fail != 0) {
    std::printf("%d of %d checks FAILED\n", g_fail, g_checks);
    return 1;
  }
  std::printf("%d checks passed\n", g_checks);
  return 0;
}