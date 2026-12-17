// Host-side tests for components/sd_pro_repartition/repartition_logic.h, fed the real
// components/sd_pro_repartition/new_ptable.h.
//
// Run all project tests with tools/run_tests.sh. Directly, from the project root (any C++20 compiler;
// `zig c++` works where there is no g++/clang++):
//   c++ -std=gnu++20 -Wall -Wextra -Werror -fsanitize=undefined -I components/sd_pro_repartition tests/test_repartition_logic.cpp -o "$TMPDIR/repartition_test" && "$TMPDIR/repartition_test"

#include "new_ptable.h"
#include "repartition_logic.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace repartition;

// ---------------------------------------------------------------- harness

static int g_failures = 0;       // total failed checks, decides the exit code
static int g_test_failures = 0;  // failed checks in the running test
static const char *g_test = "";

#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::printf("  FAIL %s line %d: %s\n", g_test, __LINE__, #cond);           \
      ++g_test_failures;                                                         \
    }                                                                            \
  } while (0)

#define RUN(fn)                                                                  \
  do {                                                                           \
    g_test = #fn;                                                                \
    g_test_failures = 0;                                                         \
    fn();                                                                        \
    std::printf("%s %s\n", g_test_failures ? "FAIL" : "PASS", #fn);              \
    g_failures += g_test_failures;                                               \
  } while (0)

// ------------------------------------------------------------- fake flash

struct Range {
  uint32_t addr;
  size_t len;
};

// A 4 MB NOR flash: erase sets 0xFF in whole sectors, write can only clear bits.
struct FakeFlash : Flash {
  static constexpr size_t SIZE = 0x400000;

  std::vector<uint8_t> mem = std::vector<uint8_t>(SIZE, 0xFF);
  std::vector<Range> erases, writes;

  // fault switches
  const std::vector<uint8_t> *corrupt_writes_equal_to = nullptr;  // writes of this exact content get one byte flipped
  int corrupt_next_n_writes = 0;                                  // the next n writes get one byte flipped
  bool fail_all = false;                                          // every call returns false, nothing changes
  bool fail_reads = false;
  bool fail_writes = false;
  int fail_read_number = 0;           // the Nth read call (1-based) fails; 0 = none
  int calls_until_dead = -1;          // after this many calls of any kind, behave like fail_all; -1 = never
  bool unstable_ptable_reads = false; // reads of the table sector alternate: 1st has a flipped byte, 2nd is right, ...

  int reads = 0;
  int ptable_reads = 0;
  std::vector<const uint8_t *> write_sources;  // the buffer each write() was given

  void tick() {
    if (calls_until_dead == 0) fail_all = true;
    else if (calls_until_dead > 0) --calls_until_dead;
  }

  bool in_range(uint32_t a, size_t n) const { return size_t(a) <= SIZE && n <= SIZE - a; }

  bool erase(uint32_t a, size_t n) override {
    erases.push_back({a, n});
    tick();
    if (fail_all) return false;
    if (a % SECTOR != 0 || n % SECTOR != 0 || !in_range(a, n)) return false;
    std::memset(mem.data() + a, 0xFF, n);
    return true;
  }

  bool write(uint32_t a, const uint8_t *s, size_t n) override {
    writes.push_back({a, n});
    write_sources.push_back(s);
    tick();
    if (fail_all || fail_writes) return false;
    if (!in_range(a, n)) return false;
    bool corrupt = false;
    if (corrupt_next_n_writes > 0) {
      --corrupt_next_n_writes;
      corrupt = true;
    }
    if (corrupt_writes_equal_to && corrupt_writes_equal_to->size() == n &&
        std::memcmp(corrupt_writes_equal_to->data(), s, n) == 0)
      corrupt = true;
    for (size_t i = 0; i < n; i++) mem[a + i] &= s[i];
    if (corrupt && n > 0) mem[a + n / 2] ^= 0x01;
    return true;
  }

  bool read(uint32_t a, uint8_t *d, size_t n) override {
    ++reads;
    tick();
    if (fail_all || fail_reads || reads == fail_read_number) return false;
    if (!in_range(a, n)) return false;
    std::memcpy(d, mem.data() + a, n);
    if (unstable_ptable_reads && a == PTABLE_ADDR && n > 0 && (ptable_reads++ % 2) == 0) d[n / 2] ^= 0x01;
    return true;
  }
};

static std::vector<uint8_t> make_table(uint8_t seed) {
  std::vector<uint8_t> t(PTABLE_LEN);
  for (size_t i = 0; i < t.size(); i++) t[i] = uint8_t(seed + i * 7);
  t[0] = 0xAA;
  t[1] = 0x50;
  return t;
}

struct Fixture {
  FakeFlash flash;
  std::vector<uint8_t> old_table = make_table(0x11);
  std::vector<uint8_t> new_table = make_table(0x77);
  Fixture() { std::memcpy(flash.mem.data() + PTABLE_ADDR, old_table.data(), PTABLE_LEN); }
};

static bool flash_has(const FakeFlash &f, uint32_t a, const std::vector<uint8_t> &want) {
  return std::memcmp(f.mem.data() + a, want.data(), want.size()) == 0;
}

static bool flash_all(const FakeFlash &f, uint32_t a, size_t n, uint8_t v) {
  for (size_t i = 0; i < n; i++)
    if (f.mem[a + i] != v) return false;
  return true;
}

static bool ranges_within_table_sector(const std::vector<Range> &rs) {
  for (const Range &r : rs)
    if (r.addr < PTABLE_ADDR || uint64_t(r.addr) + r.len > uint64_t(PTABLE_ADDR) + SECTOR) return false;
  return true;
}

static bool unchanged_outside_table_sector(const std::vector<uint8_t> &before, const std::vector<uint8_t> &after) {
  if (before.size() != after.size()) return false;
  for (size_t i = 0; i < before.size(); i++) {
    if (i >= PTABLE_ADDR && i < PTABLE_ADDR + SECTOR) continue;
    if (before[i] != after[i]) return false;
  }
  return true;
}

static std::vector<Part> stock_vec() { return std::vector<Part>(STOCK, STOCK + 5); }

// -------------------------------------------------------- decide() tests

static void decide_stock_from_app0_writes() { CHECK(decide(0x10000, STOCK, 5) == Action::WRITE); }

static void decide_stock_from_app1_is_wrong_slot() { CHECK(decide(0xD0000, STOCK, 5) == Action::WRONG_SLOT); }

static void decide_target_is_done() {
  CHECK(decide(0x10000, TARGET, 5) == Action::ALREADY_DONE);
  CHECK(decide(0x150000, TARGET, 5) == Action::ALREADY_DONE);
}

static void decide_extra_partition_is_unexpected() {
  std::vector<Part> v = stock_vec();
  v.push_back({"coredump", TYPE_DATA, 0x03, 0x3F0000, 0x10000});
  CHECK(decide(0x10000, v.data(), v.size()) == Action::UNEXPECTED_LAYOUT);
}

static void decide_changed_size_is_unexpected() {
  std::vector<Part> v = stock_vec();
  v[4].size = 0x260000;
  CHECK(decide(0x10000, v.data(), v.size()) == Action::UNEXPECTED_LAYOUT);
}

static void decide_reordered_stock_still_matches() {
  std::vector<Part> v = stock_vec();
  std::reverse(v.begin(), v.end());
  CHECK(decide(0x10000, v.data(), v.size()) == Action::WRITE);
}

static void decide_empty_or_null_table_is_unexpected() {
  CHECK(decide(0x10000, nullptr, 0) == Action::UNEXPECTED_LAYOUT);
  CHECK(decide(0x10000, STOCK, 0) == Action::UNEXPECTED_LAYOUT);
  CHECK(decide(0x10000, nullptr, 5) == Action::UNEXPECTED_LAYOUT);
}

static void decide_unexpected_layout_wins_over_slot() {
  std::vector<Part> v = stock_vec();
  v[2].address = 0x20000;  // app0 moved
  CHECK(decide(0xD0000, v.data(), v.size()) == Action::UNEXPECTED_LAYOUT);
  CHECK(decide(0x10000, v.data(), v.size()) == Action::UNEXPECTED_LAYOUT);
}

static void target_keeps_nvs_and_otadata() {
  for (int i = 0; i < 2; i++) {
    CHECK(std::strcmp(TARGET[i].label, STOCK[i].label) == 0);
    CHECK(TARGET[i].address == STOCK[i].address);
    CHECK(TARGET[i].size == STOCK[i].size);
    CHECK(TARGET[i].type == STOCK[i].type);
    CHECK(TARGET[i].subtype == STOCK[i].subtype);
  }
}

// -------------------------------------------------- layout_equals() tests

static void layout_equals_rejects_length_mismatch() {
  CHECK(!layout_equals(STOCK, 4, STOCK, 5));
  CHECK(!layout_equals(STOCK, 5, STOCK, 4));
}

static void layout_equals_rejects_duplicate_standing_in_for_missing() {
  // same count as STOCK, every entry is "in" STOCK, but spiffs is missing and nvs appears twice
  std::vector<Part> v = {STOCK[0], STOCK[0], STOCK[1], STOCK[2], STOCK[3]};
  CHECK(!layout_equals(v.data(), v.size(), STOCK, 5));
  CHECK(!layout_equals(STOCK, 5, v.data(), v.size()));
}

static void layout_equals_rejects_multiset_mismatch() {
  // {A,A,B} vs {A,B,B}: same length, every entry of each list occurs in the other, multiplicities differ
  const Part A = STOCK[0], B = STOCK[1];
  const Part aab[3] = {A, A, B};
  const Part abb[3] = {A, B, B};
  CHECK(!layout_equals(aab, 3, abb, 3));
  CHECK(!layout_equals(abb, 3, aab, 3));
  CHECK(layout_equals(aab, 3, aab, 3));
}

static void layout_equals_rejects_label_or_address_difference() {
  std::vector<Part> v = stock_vec();
  v[2].label = "app2";
  CHECK(!layout_equals(v.data(), v.size(), STOCK, 5));
  v = stock_vec();
  v[3].address = 0xD1000;
  CHECK(!layout_equals(v.data(), v.size(), STOCK, 5));
}

static void layout_equals_compares_label_text_not_pointer() {
  char app0[] = "app0";  // different pointer, same text
  std::vector<Part> v = stock_vec();
  v[2].label = app0;
  CHECK(layout_equals(v.data(), v.size(), STOCK, 5));
}

static void layout_equals_rejects_null_label() {
  std::vector<Part> v = stock_vec();
  v[4].label = nullptr;
  CHECK(!layout_equals(v.data(), v.size(), STOCK, 5));
  CHECK(!layout_equals(STOCK, 5, v.data(), v.size()));
}

// ------------------------------------------------- replace_table() tests

static void replace_happy_path() {
  Fixture fx;
  const std::vector<uint8_t> before = fx.flash.mem;
  WriteResult r = replace_table(fx.flash, fx.new_table.data(), fx.new_table.size());
  CHECK(r == WriteResult::OK);
  CHECK(flash_has(fx.flash, 0x8000, fx.new_table));
  CHECK(flash_all(fx.flash, 0x8C00, 0x400, 0xFF));
  CHECK(!fx.flash.erases.empty());
  CHECK(!fx.flash.writes.empty());
  CHECK(ranges_within_table_sector(fx.flash.erases));
  CHECK(ranges_within_table_sector(fx.flash.writes));
  CHECK(unchanged_outside_table_sector(before, fx.flash.mem));
  CHECK(fx.flash.erases.size() == 1);
  CHECK(fx.flash.writes.size() == 1);
}

static void replace_retries_after_one_bad_write() {
  Fixture fx;
  fx.flash.corrupt_next_n_writes = 1;
  WriteResult r = replace_table(fx.flash, fx.new_table.data(), fx.new_table.size());
  CHECK(r == WriteResult::OK);
  CHECK(flash_has(fx.flash, 0x8000, fx.new_table));
  CHECK(fx.flash.erases.size() == 2);  // second attempt erases again before rewriting
  CHECK(fx.flash.writes.size() == 2);
  CHECK(ranges_within_table_sector(fx.flash.erases));
  CHECK(ranges_within_table_sector(fx.flash.writes));
}

static void replace_restores_old_when_new_never_verifies() {
  Fixture fx;
  const std::vector<uint8_t> before = fx.flash.mem;
  fx.flash.corrupt_writes_equal_to = &fx.new_table;
  WriteResult r = replace_table(fx.flash, fx.new_table.data(), fx.new_table.size());
  CHECK(r == WriteResult::RESTORED_OLD);
  CHECK(flash_has(fx.flash, 0x8000, fx.old_table));
  CHECK(flash_all(fx.flash, 0x8C00, 0x400, 0xFF));
  CHECK(fx.flash.erases.size() == 4);  // 3 attempts with the new table, 1 restore
  CHECK(fx.flash.writes.size() == 4);
  CHECK(ranges_within_table_sector(fx.flash.erases));
  CHECK(ranges_within_table_sector(fx.flash.writes));
  CHECK(unchanged_outside_table_sector(before, fx.flash.mem));
}

static void replace_honours_attempts_argument() {
  Fixture fx;
  fx.flash.corrupt_writes_equal_to = &fx.new_table;
  WriteResult r = replace_table(fx.flash, fx.new_table.data(), fx.new_table.size(), 1);
  CHECK(r == WriteResult::RESTORED_OLD);
  CHECK(flash_has(fx.flash, 0x8000, fx.old_table));
  CHECK(fx.flash.erases.size() == 2);  // 1 attempt with the new table, 1 restore
  CHECK(fx.flash.writes.size() == 2);
}

static void replace_fails_when_flash_dead() {
  // the flash dies right after the two backup reads: erases and writes are attempted, none succeeds
  Fixture fx;
  const std::vector<uint8_t> before = fx.flash.mem;
  fx.flash.calls_until_dead = 2;
  WriteResult r = replace_table(fx.flash, fx.new_table.data(), fx.new_table.size());
  CHECK(r == WriteResult::FAILED);
  CHECK(fx.flash.mem == before);
  CHECK(fx.flash.erases.size() == 6);  // 3 new + 3 restore, all rejected
  CHECK(ranges_within_table_sector(fx.flash.erases));
  CHECK(ranges_within_table_sector(fx.flash.writes));
}

static void replace_backup_read_fails_is_not_started() {
  {  // everything fails from the first call
    Fixture fx;
    const std::vector<uint8_t> before = fx.flash.mem;
    fx.flash.fail_all = true;
    CHECK(replace_table(fx.flash, fx.new_table.data(), fx.new_table.size()) == WriteResult::NOT_STARTED);
    CHECK(fx.flash.mem == before);
    CHECK(fx.flash.erases.empty());
    CHECK(fx.flash.writes.empty());
  }
  {  // reads fail
    Fixture fx;
    fx.flash.fail_reads = true;
    CHECK(replace_table(fx.flash, fx.new_table.data(), fx.new_table.size()) == WriteResult::NOT_STARTED);
    CHECK(fx.flash.erases.empty());
    CHECK(fx.flash.writes.empty());
  }
  {  // the first backup read works, the second (confirming) read fails
    Fixture fx;
    fx.flash.fail_read_number = 2;
    CHECK(replace_table(fx.flash, fx.new_table.data(), fx.new_table.size()) == WriteResult::NOT_STARTED);
    CHECK(fx.flash.erases.empty());
    CHECK(fx.flash.writes.empty());
  }
}

static void replace_backup_without_magic_is_not_started() {
  {  // first byte wrong
    Fixture fx;
    fx.flash.mem[PTABLE_ADDR] = 0x00;
    const std::vector<uint8_t> before = fx.flash.mem;
    CHECK(replace_table(fx.flash, fx.new_table.data(), fx.new_table.size()) == WriteResult::NOT_STARTED);
    CHECK(fx.flash.mem == before);
    CHECK(fx.flash.erases.empty());
    CHECK(fx.flash.writes.empty());
  }
  {  // second byte wrong
    Fixture fx;
    fx.flash.mem[PTABLE_ADDR + 1] = 0x51;
    CHECK(replace_table(fx.flash, fx.new_table.data(), fx.new_table.size()) == WriteResult::NOT_STARTED);
    CHECK(fx.flash.erases.empty());
    CHECK(fx.flash.writes.empty());
  }
  {  // blank sector
    Fixture fx;
    std::memset(fx.flash.mem.data() + PTABLE_ADDR, 0xFF, SECTOR);
    CHECK(replace_table(fx.flash, fx.new_table.data(), fx.new_table.size()) == WriteResult::NOT_STARTED);
    CHECK(fx.flash.erases.empty());
    CHECK(fx.flash.writes.empty());
  }
}

static void replace_unstable_backup_reads_is_not_started() {
  Fixture fx;
  const std::vector<uint8_t> before = fx.flash.mem;
  fx.flash.unstable_ptable_reads = true;
  // new table would also never verify: without the check the garbage backup would be "restored"
  fx.flash.corrupt_writes_equal_to = &fx.new_table;
  CHECK(replace_table(fx.flash, fx.new_table.data(), fx.new_table.size()) == WriteResult::NOT_STARTED);
  CHECK(fx.flash.mem == before);
  CHECK(fx.flash.erases.empty());
  CHECK(fx.flash.writes.empty());
}

static void replace_fails_when_writes_error_out() {
  Fixture fx;
  fx.flash.fail_writes = true;
  WriteResult r = replace_table(fx.flash, fx.new_table.data(), fx.new_table.size());
  CHECK(r == WriteResult::FAILED);  // cannot claim OK or RESTORED_OLD
  CHECK(fx.flash.erases.size() == 6);
  CHECK(fx.flash.writes.size() == 6);
  CHECK(ranges_within_table_sector(fx.flash.erases));
  CHECK(ranges_within_table_sector(fx.flash.writes));
}

static void replace_fails_when_restore_also_corrupts() {
  Fixture fx;
  fx.flash.corrupt_next_n_writes = 100;
  WriteResult r = replace_table(fx.flash, fx.new_table.data(), fx.new_table.size());
  CHECK(r == WriteResult::FAILED);
  CHECK(fx.flash.erases.size() == 6);  // 3 new + 3 restore
  CHECK(fx.flash.writes.size() == 6);
}

static void replace_rejects_bad_input_without_erasing() {
  {
    Fixture fx;
    WriteResult r = replace_table(fx.flash, fx.new_table.data(), 0xB00);
    CHECK(r == WriteResult::BAD_INPUT);
    CHECK(fx.flash.erases.empty());
    CHECK(fx.flash.writes.empty());
  }
  {
    Fixture fx;
    fx.new_table[0] = 0x00;
    WriteResult r = replace_table(fx.flash, fx.new_table.data(), fx.new_table.size());
    CHECK(r == WriteResult::BAD_INPUT);
    CHECK(fx.flash.erases.empty());
    CHECK(fx.flash.writes.empty());
  }
}

static void replace_rejects_other_bad_input_without_touching_flash() {
  {  // second magic byte wrong
    Fixture fx;
    fx.new_table[1] = 0x51;
    CHECK(replace_table(fx.flash, fx.new_table.data(), fx.new_table.size()) == WriteResult::BAD_INPUT);
    CHECK(fx.flash.erases.empty() && fx.flash.writes.empty());
  }
  {  // too long
    Fixture fx;
    std::vector<uint8_t> big = make_table(0x77);
    big.resize(0xC01, 0xFF);
    CHECK(replace_table(fx.flash, big.data(), big.size()) == WriteResult::BAD_INPUT);
    CHECK(fx.flash.erases.empty() && fx.flash.writes.empty());
  }
  {  // null table
    Fixture fx;
    CHECK(replace_table(fx.flash, nullptr, PTABLE_LEN) == WriteResult::BAD_INPUT);
    CHECK(fx.flash.erases.empty() && fx.flash.writes.empty());
  }
  {  // no attempts allowed: never write
    Fixture fx;
    CHECK(replace_table(fx.flash, fx.new_table.data(), fx.new_table.size(), 0) == WriteResult::BAD_INPUT);
    CHECK(replace_table(fx.flash, fx.new_table.data(), fx.new_table.size(), -1) == WriteResult::BAD_INPUT);
    CHECK(fx.flash.erases.empty() && fx.flash.writes.empty());
    CHECK(flash_has(fx.flash, 0x8000, fx.old_table));
  }
}

// ------------------------------------------------------- MD5 (RFC 1321)

static uint32_t rotl(uint32_t x, uint32_t c) { return (x << c) | (x >> (32 - c)); }

static void md5_digest(const uint8_t *msg, size_t len, uint8_t out[16]) {
  static const uint32_t R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                                 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                                 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
  uint32_t K[64];
  for (int i = 0; i < 64; i++) K[i] = uint32_t(std::floor(std::fabs(std::sin(i + 1.0)) * 4294967296.0));
  uint32_t h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
  std::vector<uint8_t> m(msg, msg + len);
  m.push_back(0x80);
  while (m.size() % 64 != 56) m.push_back(0);
  const uint64_t bits = uint64_t(len) * 8;
  for (int i = 0; i < 8; i++) m.push_back(uint8_t(bits >> (8 * i)));
  for (size_t off = 0; off < m.size(); off += 64) {
    uint32_t w[16];
    for (int i = 0; i < 16; i++)
      w[i] = uint32_t(m[off + 4 * i]) | uint32_t(m[off + 4 * i + 1]) << 8 | uint32_t(m[off + 4 * i + 2]) << 16 |
             uint32_t(m[off + 4 * i + 3]) << 24;
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    for (uint32_t i = 0; i < 64; i++) {
      uint32_t f, g;
      if (i < 16) f = (b & c) | (~b & d), g = i;
      else if (i < 32) f = (d & b) | (~d & c), g = (5 * i + 1) % 16;
      else if (i < 48) f = b ^ c ^ d, g = (3 * i + 5) % 16;
      else f = c ^ (b | ~d), g = (7 * i) % 16;
      const uint32_t t = d;
      d = c;
      c = b;
      b = b + rotl(a + f + K[i] + w[g], R[i]);
      a = t;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d;
  }
  for (int i = 0; i < 16; i++) out[i] = uint8_t(h[i / 4] >> (8 * (i % 4)));
}

static std::string hex(const uint8_t *d, size_t n) {
  std::string s;
  char buf[3];
  for (size_t i = 0; i < n; i++) {
    std::snprintf(buf, sizeof buf, "%02x", d[i]);
    s += buf;
  }
  return s;
}

static void md5_known_vectors() {
  uint8_t d[16];
  md5_digest(nullptr, 0, d);
  CHECK(hex(d, 16) == "d41d8cd98f00b204e9800998ecf8427e");
  md5_digest(reinterpret_cast<const uint8_t *>("abc"), 3, d);
  CHECK(hex(d, 16) == "900150983cd24fb0d6963f7d28e17f72");
  std::string q = "The quick brown fox jumps over the lazy dog";
  md5_digest(reinterpret_cast<const uint8_t *>(q.data()), q.size(), d);
  CHECK(hex(d, 16) == "9e107d9d372bb6826bd81d3542a419d6");
}

// ---------------------------------------------- the real NEW_PTABLE vs TARGET

static_assert(NEW_PTABLE_LEN == PTABLE_LEN, "NEW_PTABLE length");
static_assert(ptable_matches(NEW_PTABLE, NEW_PTABLE_LEN, TARGET, TARGET_N), "NEW_PTABLE vs TARGET");

static std::vector<uint8_t> new_ptable_vec() { return std::vector<uint8_t>(NEW_PTABLE, NEW_PTABLE + NEW_PTABLE_LEN); }

static uint32_t rd32(const uint8_t *p) {
  return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

// An independent parse of the bytes (not via ptable_matches) compared with TARGET field by field.
static void new_ptable_entries_equal_target() {
  CHECK(NEW_PTABLE_LEN == 0xC00);
  for (size_t i = 0; i < TARGET_N; i++) {
    const uint8_t *e = NEW_PTABLE + 32 * i;
    CHECK(e[0] == 0xAA && e[1] == 0x50);
    CHECK(e[2] == TARGET[i].type);
    CHECK(e[3] == TARGET[i].subtype);
    CHECK(rd32(e + 4) == TARGET[i].address);
    CHECK(rd32(e + 8) == TARGET[i].size);
    char label[17] = {};
    std::memcpy(label, e + 12, 16);
    CHECK(std::strcmp(label, TARGET[i].label) == 0);
    for (size_t k = std::strlen(label); k < 16; k++) CHECK(e[12 + k] == 0);
    CHECK(rd32(e + 28) == 0);
  }
  // the entry after the last partition is the MD5 record, and nothing else follows
  const uint8_t *m = NEW_PTABLE + 32 * TARGET_N;
  CHECK(m[0] == 0xEB && m[1] == 0xEB);
  for (size_t k = 2; k < 16; k++) CHECK(m[k] == 0xFF);
  for (size_t k = 32 * (TARGET_N + 1); k < 0xC00; k++) CHECK(NEW_PTABLE[k] == 0xFF);
  // app0 starts where the one-shot must run from
  CHECK(TARGET[2].address == APP0_ADDR && std::strcmp(TARGET[2].label, "app0") == 0);
}

static void new_ptable_md5_valid() {
  uint8_t d[16];
  md5_digest(NEW_PTABLE, 32 * TARGET_N, d);
  CHECK(std::memcmp(d, NEW_PTABLE + md5_digest_offset(TARGET_N), 16) == 0);
}

static void ptable_matches_rejects_every_covered_byte_flip() {
  CHECK(ptable_matches(NEW_PTABLE, NEW_PTABLE_LEN, TARGET, TARGET_N));
  const size_t digest = md5_digest_offset(TARGET_N);
  int rejected = 0, flips = 0;
  for (size_t i = 0; i < PTABLE_LEN; i++) {
    if (i >= digest && i < digest + 16) continue;  // the digest is checked by new_table_ok()
    std::vector<uint8_t> t = new_ptable_vec();
    t[i] ^= 0x01;
    ++flips;
    if (!ptable_matches(t.data(), t.size(), TARGET, TARGET_N)) ++rejected;
  }
  CHECK(rejected == flips);
}

static void ptable_matches_rejects_wrong_shape() {
  std::vector<uint8_t> t = new_ptable_vec();
  CHECK(!ptable_matches(t.data(), 0xB00, TARGET, TARGET_N));
  CHECK(!ptable_matches(nullptr, PTABLE_LEN, TARGET, TARGET_N));
  CHECK(!ptable_matches(t.data(), t.size(), TARGET, 4));  // one partition fewer
  CHECK(!ptable_matches(t.data(), t.size(), STOCK, STOCK_N));
  Part swapped[5] = {TARGET[0], TARGET[1], TARGET[3], TARGET[2], TARGET[4]};  // same set, other order
  CHECK(!ptable_matches(t.data(), t.size(), swapped, 5));
  Part long_label[5] = {TARGET[0], TARGET[1], TARGET[2], TARGET[3], TARGET[4]};
  long_label[4].label = "spiffs_but_16chr";
  CHECK(!ptable_matches(t.data(), t.size(), long_label, 5));
  Part sub[5] = {TARGET[0], TARGET[1], TARGET[2], TARGET[3], TARGET[4]};
  std::swap(sub[2].subtype, sub[3].subtype);
  CHECK(!ptable_matches(t.data(), t.size(), sub, 5));
}

static void layouts_compatible_checks() {
  CHECK(layouts_compatible(STOCK, STOCK_N, TARGET, TARGET_N));
  Part t[5] = {TARGET[0], TARGET[1], TARGET[2], TARGET[3], TARGET[4]};
  t[2].size = 0xB0000;  // smaller than the running image's slot
  CHECK(!layouts_compatible(STOCK, STOCK_N, t, 5));
  Part u[5] = {TARGET[0], TARGET[1], TARGET[2], TARGET[3], TARGET[4]};
  u[2].subtype = SUBTYPE_OTA_1;  // otadata would select another slot
  CHECK(!layouts_compatible(STOCK, STOCK_N, u, 5));
  Part v[5] = {TARGET[0], TARGET[1], TARGET[2], TARGET[3], TARGET[4]};
  v[0].address = 0xA000;  // nvs moved
  CHECK(!layouts_compatible(STOCK, STOCK_N, v, 5));
  Part w[5] = {TARGET[0], TARGET[1], TARGET[2], TARGET[3], TARGET[4]};
  w[1].size = 0x1000;  // otadata changed
  CHECK(!layouts_compatible(STOCK, STOCK_N, w, 5));
  Part x[5] = {TARGET[0], TARGET[1], TARGET[2], TARGET[3], TARGET[4]};
  x[2].address = 0x20000;  // nothing at APP0_ADDR
  CHECK(!layouts_compatible(STOCK, STOCK_N, x, 5));
}

// -------------------------------------------------- type / subtype matching

static void decide_swapped_app_subtypes_is_unexpected() {
  std::vector<Part> v = stock_vec();
  std::swap(v[2].subtype, v[3].subtype);  // app0 ota_1, app1 ota_0
  CHECK(decide(APP0_ADDR, v.data(), v.size()) == Action::UNEXPECTED_LAYOUT);
  std::vector<Part> t(TARGET, TARGET + 5);
  std::swap(t[2].subtype, t[3].subtype);
  CHECK(decide(APP0_ADDR, t.data(), t.size()) == Action::UNEXPECTED_LAYOUT);  // not ALREADY_DONE
}

static void decide_changed_type_is_unexpected() {
  std::vector<Part> v = stock_vec();
  v[4].type = TYPE_APP;
  CHECK(decide(APP0_ADDR, v.data(), v.size()) == Action::UNEXPECTED_LAYOUT);
  v = stock_vec();
  v[4].subtype = 0x81;  // fat instead of spiffs
  CHECK(decide(APP0_ADDR, v.data(), v.size()) == Action::UNEXPECTED_LAYOUT);
}

static void decide_extra_custom_type_partition_is_unexpected() {
  std::vector<Part> v = stock_vec();
  v.push_back({"custom", 0x40, 0x00, 0x3FF000, 0x1000});
  CHECK(decide(APP0_ADDR, v.data(), v.size()) == Action::UNEXPECTED_LAYOUT);
  std::vector<Part> t(TARGET, TARGET + 5);
  t.push_back({"custom", 0x40, 0x00, 0x3FF000, 0x1000});
  CHECK(decide(APP0_ADDR, t.data(), t.size()) == Action::UNEXPECTED_LAYOUT);
}

// ---------------------------------------------------------- collect()

static bool collect_n(size_t total, size_t &n) {
  Part out[MAX_LOADED];
  size_t i = 0;
  return collect(out, n, [&](Part &p) {
    if (i == total) return false;
    p = Part{"p", TYPE_DATA, uint8_t(i), uint32_t(0x1000 * i), 0x1000};
    ++i;
    return true;
  });
}

static void collect_counts_and_overflow() {
  size_t n = 99;
  CHECK(collect_n(0, n) && n == 0);
  CHECK(collect_n(5, n) && n == 5);
  CHECK(collect_n(MAX_LOADED, n) && n == MAX_LOADED);  // exactly 16 fit
  CHECK(!collect_n(MAX_LOADED + 1, n) && n == MAX_LOADED);
  CHECK(!collect_n(40, n) && n == MAX_LOADED);
}

// --------------------------------------------- image state, retry gate, texts

static void image_confirmed_mapping() {
  CHECK(image_confirmed(ImageState::VALID));
  CHECK(image_confirmed(ImageState::UNDEFINED));
  CHECK(image_confirmed(ImageState::NO_OTA_STATE));
  CHECK(!image_confirmed(ImageState::NEW));
  CHECK(!image_confirmed(ImageState::PENDING_VERIFY));
  CHECK(!image_confirmed(ImageState::INVALID));
  CHECK(!image_confirmed(ImageState::ABORTED));
  CHECK(!image_confirmed(ImageState::ERROR));
}

static const Status ALL_STATUSES[] = {
    Status::NOT_RUN,      Status::ALREADY_DONE, Status::WRONG_SLOT,  Status::UNEXPECTED_LAYOUT,
    Status::BOOT_MISMATCH, Status::NOT_CONFIRMED, Status::WRITE_OK,  Status::RESTORED_OLD,
    Status::NOT_STARTED,  Status::BAD_INPUT,    Status::FAILED,      Status::NO_RUNNING_PARTITION,
    Status::ATTEMPTED_BEFORE, Status::NVS_ERROR};

static void retry_gate() {
  for (Status s : ALL_STATUSES) {
    RetryKind want = RetryKind::REFUSE;
    if (s == Status::FAILED) want = RetryKind::AFTER_FAILURE;
    if (s == Status::RESTORED_OLD || s == Status::ATTEMPTED_BEFORE || s == Status::NOT_STARTED)
      want = RetryKind::FULL_RUN;
    CHECK(retry_kind(s) == want);
  }
}

static void status_texts_are_distinct() {
  std::vector<std::string> seen;
  for (Status s : ALL_STATUSES) {
    std::string t = status_text(int(s));
    CHECK(!t.empty());
    CHECK(std::find(seen.begin(), seen.end(), t) == seen.end());
    seen.push_back(t);
  }
  CHECK(std::string(status_text(999)) == "NOT_RUN");
}

// -------------------------------------------------- DRAM copy of the table

static void replace_writes_from_dram_buffers() {
  Fixture fx;
  fx.flash.corrupt_writes_equal_to = &fx.new_table;  // forces the restore path too
  CHECK(replace_table(fx.flash, fx.new_table.data(), fx.new_table.size()) == WriteResult::RESTORED_OLD);
  CHECK(fx.flash.write_sources.size() == 4);
  for (size_t i = 0; i < 3; i++) CHECK(fx.flash.write_sources[i] == detail::buffers().table);
  CHECK(fx.flash.write_sources[3] == detail::buffers().backup);
  CHECK(reinterpret_cast<uintptr_t>(detail::buffers().table) % 4 == 0);
  CHECK(reinterpret_cast<uintptr_t>(detail::buffers().backup) % 4 == 0);
}

static void replace_real_new_ptable() {
  Fixture fx;
  const std::vector<uint8_t> before = fx.flash.mem;
  CHECK(replace_table(fx.flash, NEW_PTABLE, NEW_PTABLE_LEN) == WriteResult::OK);
  CHECK(flash_has(fx.flash, PTABLE_ADDR, new_ptable_vec()));
  CHECK(flash_all(fx.flash, PTABLE_ADDR + PTABLE_LEN, SECTOR - PTABLE_LEN, 0xFF));
  CHECK(unchanged_outside_table_sector(before, fx.flash.mem));
}

// ------------------------------------------- run_steps / retry / restore

// The device as run_steps sees it; defaults are the happy path (stock layout, app0, confirmed).
struct FakeDevice : Device {
  FakeFlash fl;
  std::vector<uint8_t> old_table = make_table(0x11);
  std::vector<std::string> events;  // calls, in order
  bool has_running = true, has_boot = true;
  uint32_t running = APP0_ADDR, boot = APP0_ADDR;
  std::vector<Part> parts = stock_vec();
  ImageState image = ImageState::VALID;
  bool marker = false, marker_read_error = false, marker_write_fails = false, marker_clear_fails = false;
  size_t erases_when_marker_set = 999;

  FakeDevice() { std::memcpy(fl.mem.data() + PTABLE_ADDR, old_table.data(), PTABLE_LEN); }

  bool running_address(uint32_t &a) override {
    events.push_back("running");
    a = running;
    return has_running;
  }
  bool boot_address(uint32_t &a) override {
    events.push_back("boot");
    a = boot;
    return has_boot;
  }
  bool gather(Part (&out)[MAX_LOADED], size_t &n) override {
    events.push_back("gather");
    size_t i = 0;
    return collect(out, n, [&](Part &p) {
      if (i == parts.size()) return false;
      p = parts[i++];
      return true;
    });
  }
  ImageState confirm_image() override {
    events.push_back("confirm");
    return image;
  }
  Marker read_marker() override {
    events.push_back("read_marker");
    if (marker_read_error) return Marker::ERROR;
    return marker ? Marker::SET : Marker::NOT_SET;
  }
  bool set_marker() override {
    events.push_back("set_marker");
    if (marker_write_fails) return false;
    marker = true;
    erases_when_marker_set = fl.erases.size();
    return true;
  }
  bool clear_marker() override {
    events.push_back("clear_marker");
    if (marker_clear_fails) return false;
    marker = false;
    return true;
  }
  bool md5(const uint8_t *data, size_t len, uint8_t digest[16]) override {
    md5_digest(data, len, digest);
    return true;
  }
  Flash &flash() override { return fl; }

  bool called(const char *e) const { return std::find(events.begin(), events.end(), e) != events.end(); }
  size_t index_of(const char *e) const { return size_t(std::find(events.begin(), events.end(), e) - events.begin()); }
  bool flash_untouched() const { return fl.erases.empty() && fl.writes.empty(); }
};

static Status run_fake(FakeDevice &d, bool allow_repeat = false) {
  return run_steps(d, NEW_PTABLE, NEW_PTABLE_LEN, allow_repeat);
}

static void run_happy_path_writes_new_ptable() {
  FakeDevice d;
  const std::vector<uint8_t> before = d.fl.mem;
  CHECK(run_fake(d) == Status::WRITE_OK);
  CHECK(flash_has(d.fl, PTABLE_ADDR, new_ptable_vec()));
  CHECK(unchanged_outside_table_sector(before, d.fl.mem));
  CHECK(ranges_within_table_sector(d.fl.erases) && ranges_within_table_sector(d.fl.writes));
  // boot slot checked before the image is confirmed, confirmed before the marker, marker before erasing
  CHECK(d.index_of("read_marker") < d.index_of("boot"));
  CHECK(d.index_of("boot") < d.index_of("confirm"));
  CHECK(d.index_of("confirm") < d.index_of("set_marker"));
  CHECK(d.erases_when_marker_set == 0);
  CHECK(d.marker);
}

static void run_boot_mismatch_does_not_confirm_or_write() {
  {
    FakeDevice d;
    d.boot = 0xD0000;
    CHECK(run_fake(d) == Status::BOOT_MISMATCH);
    CHECK(!d.called("confirm") && !d.called("set_marker") && d.flash_untouched());
  }
  {
    FakeDevice d;
    d.has_boot = false;
    CHECK(run_fake(d) == Status::BOOT_MISMATCH);
    CHECK(!d.called("confirm") && !d.called("set_marker") && d.flash_untouched());
  }
}

static void run_unconfirmed_image_does_not_write() {
  const ImageState bad[] = {ImageState::NEW, ImageState::PENDING_VERIFY, ImageState::INVALID, ImageState::ABORTED,
                            ImageState::ERROR};
  for (ImageState s : bad) {
    FakeDevice d;
    d.image = s;
    CHECK(run_fake(d) == Status::NOT_CONFIRMED);
    CHECK(!d.called("set_marker") && d.flash_untouched() && !d.marker);
  }
  FakeDevice d;
  d.image = ImageState::NO_OTA_STATE;
  CHECK(run_fake(d) == Status::WRITE_OK);
}

static void run_marker_blocks_automatic_rewrite() {
  FakeDevice d;
  d.marker = true;
  CHECK(run_fake(d) == Status::ATTEMPTED_BEFORE);
  CHECK(!d.called("boot") && !d.called("confirm") && d.flash_untouched());
  CHECK(run_fake(d, true) == Status::WRITE_OK);  // an explicit Retry ignores it
}

static void run_marker_errors_do_not_write() {
  {
    FakeDevice d;
    d.marker_read_error = true;
    CHECK(run_fake(d) == Status::NVS_ERROR);
    CHECK(!d.called("confirm") && d.flash_untouched());
  }
  {
    FakeDevice d;
    d.marker_write_fails = true;
    CHECK(run_fake(d) == Status::NVS_ERROR);
    CHECK(d.flash_untouched());
  }
}

static void run_restored_old_does_not_loop_on_next_boot() {
  FakeDevice d;
  std::vector<uint8_t> nt = new_ptable_vec();
  d.fl.corrupt_writes_equal_to = &nt;  // the new table never verifies
  CHECK(run_fake(d) == Status::RESTORED_OLD);
  CHECK(flash_has(d.fl, PTABLE_ADDR, d.old_table));
  CHECK(d.fl.erases.size() == 4);
  // next boot: same flash, same layout, marker persisted
  FakeDevice next;
  next.fl.mem = d.fl.mem;
  next.marker = d.marker;
  CHECK(run_fake(next) == Status::ATTEMPTED_BEFORE);
  CHECK(next.flash_untouched());
}

static void run_refusals_touch_nothing() {
  {
    FakeDevice d;
    d.has_running = false;
    CHECK(run_fake(d) == Status::NO_RUNNING_PARTITION);
    CHECK(d.events.size() == 1 && d.flash_untouched());
  }
  {
    FakeDevice d;
    d.running = 0xD0000;
    CHECK(run_fake(d) == Status::WRONG_SLOT);
    CHECK(!d.called("read_marker") && !d.called("confirm") && d.flash_untouched());
  }
  {
    FakeDevice d;
    d.parts.assign(TARGET, TARGET + 5);
    CHECK(run_fake(d) == Status::ALREADY_DONE);
    CHECK(!d.called("read_marker") && !d.called("confirm") && d.flash_untouched());
  }
  {
    FakeDevice d;
    for (int i = 0; i < 12; i++) d.parts.push_back({"x", 0x40, uint8_t(i), uint32_t(0x300000 + 0x1000 * i), 0x1000});
    CHECK(run_fake(d) == Status::UNEXPECTED_LAYOUT);  // 17 partitions
    CHECK(!d.called("confirm") && d.flash_untouched());
  }
  {
    FakeDevice d;
    std::swap(d.parts[2].subtype, d.parts[3].subtype);
    CHECK(run_fake(d) == Status::UNEXPECTED_LAYOUT);
    CHECK(!d.called("confirm") && d.flash_untouched());
  }
}

static void run_rejects_table_not_matching_target() {
  {  // a byte of an entry changed (MD5 then wrong too)
    FakeDevice d;
    std::vector<uint8_t> t = new_ptable_vec();
    t[3 * 32 + 8] ^= 0x01;
    CHECK(run_steps(d, t.data(), t.size(), false) == Status::BAD_INPUT);
    CHECK(!d.called("set_marker") && !d.called("confirm") && d.flash_untouched());
  }
  {  // only the MD5 digest wrong: the bootloader would reject this table
    FakeDevice d;
    std::vector<uint8_t> t = new_ptable_vec();
    t[md5_digest_offset(TARGET_N)] ^= 0x01;
    CHECK(run_steps(d, t.data(), t.size(), false) == Status::BAD_INPUT);
    CHECK(!d.called("set_marker") && d.flash_untouched());
  }
}

static void failed_then_retry_writes_new_table() {
  FakeDevice d;
  d.fl.calls_until_dead = 2;  // dies after the two backup reads
  CHECK(run_fake(d) == Status::FAILED);
  CHECK(detail::buffers().backup_valid);
  d.fl.fail_all = false;  // the flash recovers
  d.fl.calls_until_dead = -1;
  d.events.clear();
  CHECK(retry_steps(d, Status::FAILED, NEW_PTABLE, NEW_PTABLE_LEN) == Status::WRITE_OK);
  CHECK(flash_has(d.fl, PTABLE_ADDR, new_ptable_vec()));
  CHECK(d.events.empty());  // no re-check of the (cached, unchanged) layout, the flash state is what matters
  CHECK(ranges_within_table_sector(d.fl.erases) && ranges_within_table_sector(d.fl.writes));
}

static void failed_then_retry_falls_back_to_old_table() {
  FakeDevice d;
  d.fl.calls_until_dead = 2;
  CHECK(run_fake(d) == Status::FAILED);
  d.fl.fail_all = false;
  d.fl.calls_until_dead = -1;
  std::vector<uint8_t> nt = new_ptable_vec();
  d.fl.corrupt_writes_equal_to = &nt;
  CHECK(retry_steps(d, Status::FAILED, NEW_PTABLE, NEW_PTABLE_LEN) == Status::RESTORED_OLD);
  CHECK(flash_has(d.fl, PTABLE_ADDR, d.old_table));
}

static void failed_then_retry_still_failing_stays_failed() {
  FakeDevice d;
  d.fl.calls_until_dead = 2;
  CHECK(run_fake(d) == Status::FAILED);
  CHECK(retry_steps(d, Status::FAILED, NEW_PTABLE, NEW_PTABLE_LEN) == Status::FAILED);  // flash still dead
  std::vector<uint8_t> t = new_ptable_vec();
  t[0x20] ^= 0x01;
  d.fl.fail_all = false;  // revive the flash, so a wrong attempt would show
  d.fl.calls_until_dead = -1;
  const size_t erases = d.fl.erases.size(), writes = d.fl.writes.size();
  const int reads = d.fl.reads;
  CHECK(retry_steps(d, Status::FAILED, t.data(), t.size()) == Status::FAILED);  // bad table: no flash call
  CHECK(d.fl.erases.size() == erases && d.fl.writes.size() == writes && d.fl.reads == reads);
}

static void failed_then_restore_writes_old_table() {
  FakeDevice d;
  d.fl.calls_until_dead = 2;
  CHECK(run_fake(d) == Status::FAILED);
  d.fl.fail_all = false;
  d.fl.calls_until_dead = -1;
  CHECK(restore_steps(d, Status::FAILED) == Status::RESTORED_OLD);
  CHECK(flash_has(d.fl, PTABLE_ADDR, d.old_table));
  CHECK(d.fl.erases.size() == 7);  // 6 failed + 1 restore
}

static void retry_and_restore_refused_in_other_states() {
  for (Status s : ALL_STATUSES) {
    if (retry_kind(s) == RetryKind::REFUSE) {
      FakeDevice d;
      CHECK(retry_steps(d, s, NEW_PTABLE, NEW_PTABLE_LEN) == s);
      CHECK(d.events.empty() && d.flash_untouched());
    }
    if (s != Status::FAILED) {
      FakeDevice d;
      detail::buffers().backup_valid = true;
      CHECK(restore_steps(d, s) == s);
      CHECK(d.events.empty() && d.flash_untouched());
    }
  }
}

static void restore_without_backup_touches_nothing() {
  FakeDevice d;
  detail::buffers().backup_valid = false;
  CHECK(restore_steps(d, Status::FAILED) == Status::FAILED);
  CHECK(d.flash_untouched());
  CHECK(retry_steps(d, Status::FAILED, NEW_PTABLE, NEW_PTABLE_LEN) == Status::FAILED);
  CHECK(d.flash_untouched());
  CHECK(restore_old_table(d.fl) == WriteResult::NOT_STARTED);
  CHECK(retry_after_failure(d.fl, NEW_PTABLE, NEW_PTABLE_LEN) == WriteResult::NOT_STARTED);
  CHECK(d.flash_untouched());
}

static void backup_invalidated_by_not_started() {
  Fixture ok;
  CHECK(replace_table(ok.flash, ok.new_table.data(), ok.new_table.size()) == WriteResult::OK);
  CHECK(detail::buffers().backup_valid);
  Fixture fx;
  fx.flash.fail_reads = true;
  CHECK(replace_table(fx.flash, fx.new_table.data(), fx.new_table.size()) == WriteResult::NOT_STARTED);
  CHECK(!detail::buffers().backup_valid);  // a stale backup from an earlier run is never restored
}

static void run_not_started_clears_marker() {
  {  // backup reads fail: flash untouched, marker cleared, the next boot may try again
    FakeDevice d;
    d.fl.fail_reads = true;
    CHECK(run_fake(d) == Status::NOT_STARTED);
    CHECK(d.flash_untouched());
    CHECK(d.index_of("set_marker") < d.index_of("clear_marker"));
    CHECK(!d.marker);
    FakeDevice next;
    next.marker = d.marker;
    CHECK(run_fake(next) == Status::WRITE_OK);
  }
  {  // clearing fails: the marker stays set, the next boot waits for Retry
    FakeDevice d;
    d.fl.fail_reads = true;
    d.marker_clear_fails = true;
    CHECK(run_fake(d) == Status::NOT_STARTED);
    CHECK(d.marker);
    FakeDevice next;
    next.marker = d.marker;
    CHECK(run_fake(next) == Status::ATTEMPTED_BEFORE);
    CHECK(next.flash_untouched());
  }
  {  // the marker is cleared only for NOT_STARTED
    FakeDevice d;
    std::vector<uint8_t> nt = new_ptable_vec();
    d.fl.corrupt_writes_equal_to = &nt;
    CHECK(run_fake(d) == Status::RESTORED_OLD);
    CHECK(!d.called("clear_marker") && d.marker);
  }
}

static void retry_full_run_succeeds_after_restored_old_same_boot() {
  FakeDevice d;
  std::vector<uint8_t> nt = new_ptable_vec();
  d.fl.corrupt_next_n_writes = 3;  // the three new-table attempts fail, the restore works
  CHECK(run_fake(d) == Status::RESTORED_OLD);
  CHECK(flash_has(d.fl, PTABLE_ADDR, d.old_table));
  d.events.clear();
  const size_t reads_before = size_t(d.fl.reads);
  CHECK(retry_steps(d, Status::RESTORED_OLD, NEW_PTABLE, NEW_PTABLE_LEN) == Status::WRITE_OK);
  CHECK(flash_has(d.fl, PTABLE_ADDR, nt));
  // every check ran again, the marker was ignored, the backup re-read from flash, the write read back
  CHECK(d.called("running") && d.called("gather") && d.called("boot") && d.called("confirm"));
  CHECK(!d.called("read_marker") && d.called("set_marker"));
  CHECK(size_t(d.fl.reads) == reads_before + 3);  // two backup reads + one read-back
  CHECK(d.fl.erases.size() == 5);                 // 3 failed + 1 restore + 1 retry
  CHECK(ranges_within_table_sector(d.fl.erases) && ranges_within_table_sector(d.fl.writes));
}

static void retry_full_run_after_restored_old() {
  FakeDevice d;
  d.marker = true;
  CHECK(run_fake(d) == Status::ATTEMPTED_BEFORE);
  CHECK(retry_steps(d, Status::ATTEMPTED_BEFORE, NEW_PTABLE, NEW_PTABLE_LEN) == Status::WRITE_OK);
  CHECK(d.called("boot") && d.called("confirm"));  // every check ran again
  FakeDevice e;
  e.boot = 0xD0000;
  CHECK(retry_steps(e, Status::RESTORED_OLD, NEW_PTABLE, NEW_PTABLE_LEN) == Status::BOOT_MISMATCH);
  CHECK(e.flash_untouched());
}

int main() {
  RUN(decide_stock_from_app0_writes);
  RUN(decide_stock_from_app1_is_wrong_slot);
  RUN(decide_target_is_done);
  RUN(decide_extra_partition_is_unexpected);
  RUN(decide_changed_size_is_unexpected);
  RUN(decide_reordered_stock_still_matches);
  RUN(decide_empty_or_null_table_is_unexpected);
  RUN(decide_unexpected_layout_wins_over_slot);
  RUN(target_keeps_nvs_and_otadata);
  RUN(layout_equals_rejects_length_mismatch);
  RUN(layout_equals_rejects_duplicate_standing_in_for_missing);
  RUN(layout_equals_rejects_multiset_mismatch);
  RUN(layout_equals_rejects_label_or_address_difference);
  RUN(layout_equals_compares_label_text_not_pointer);
  RUN(layout_equals_rejects_null_label);
  RUN(replace_happy_path);
  RUN(replace_retries_after_one_bad_write);
  RUN(replace_restores_old_when_new_never_verifies);
  RUN(replace_honours_attempts_argument);
  RUN(replace_fails_when_flash_dead);
  RUN(replace_backup_read_fails_is_not_started);
  RUN(replace_backup_without_magic_is_not_started);
  RUN(replace_unstable_backup_reads_is_not_started);
  RUN(replace_fails_when_writes_error_out);
  RUN(replace_fails_when_restore_also_corrupts);
  RUN(replace_rejects_bad_input_without_erasing);
  RUN(replace_rejects_other_bad_input_without_touching_flash);

  RUN(md5_known_vectors);
  RUN(new_ptable_entries_equal_target);
  RUN(new_ptable_md5_valid);
  RUN(ptable_matches_rejects_every_covered_byte_flip);
  RUN(ptable_matches_rejects_wrong_shape);
  RUN(layouts_compatible_checks);
  RUN(decide_swapped_app_subtypes_is_unexpected);
  RUN(decide_changed_type_is_unexpected);
  RUN(decide_extra_custom_type_partition_is_unexpected);
  RUN(collect_counts_and_overflow);
  RUN(image_confirmed_mapping);
  RUN(retry_gate);
  RUN(status_texts_are_distinct);
  RUN(replace_writes_from_dram_buffers);
  RUN(replace_real_new_ptable);
  RUN(run_happy_path_writes_new_ptable);
  RUN(run_boot_mismatch_does_not_confirm_or_write);
  RUN(run_unconfirmed_image_does_not_write);
  RUN(run_marker_blocks_automatic_rewrite);
  RUN(run_marker_errors_do_not_write);
  RUN(run_restored_old_does_not_loop_on_next_boot);
  RUN(run_refusals_touch_nothing);
  RUN(run_rejects_table_not_matching_target);
  RUN(failed_then_retry_writes_new_table);
  RUN(failed_then_retry_falls_back_to_old_table);
  RUN(failed_then_retry_still_failing_stays_failed);
  RUN(failed_then_restore_writes_old_table);
  RUN(retry_and_restore_refused_in_other_states);
  RUN(restore_without_backup_touches_nothing);
  RUN(backup_invalidated_by_not_started);
  RUN(retry_full_run_after_restored_old);
  RUN(run_not_started_clears_marker);
  RUN(retry_full_run_succeeds_after_restored_old_same_boot);

  if (g_failures) {
    std::printf("%d check(s) FAILED\n", g_failures);
    return 1;
  }
  std::printf("all tests passed\n");
  return 0;
}
