// Host-side tests for repartition/repartition_logic.h.
//
// Build and run (zig's bundled clang via uv; the host has no g++):
//   ~/.local/bin/uv run --no-project --with ziglang python -m ziglang c++ -std=c++17 -Wall -Werror \
//       -I repartition tests/test_repartition_logic.cpp -o /tmp/claude-1000/repartition_test \
//       && /tmp/claude-1000/repartition_test

#include "repartition_logic.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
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
  v.push_back({"coredump", 0x3F0000, 0x10000});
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

  if (g_failures) {
    std::printf("%d check(s) FAILED\n", g_failures);
    return 1;
  }
  std::printf("all tests passed\n");
  return 0;
}
