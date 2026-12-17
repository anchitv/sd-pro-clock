#pragma once
// Decision and write logic for replacing the flash partition table (0x8000, 0xC00 bytes in one
// 0x1000 sector). Deliberately free of ESP-IDF headers so it can be unit tested on the host:
// the device build supplies a Flash implementation, the tests supply a fake.
//
// Safety rules encoded here:
//  - never write unless the loaded table is exactly the recorded stock layout AND we run from app0
//  - flash writes are confined to [PTABLE_ADDR, PTABLE_ADDR + SECTOR)
//  - nothing is erased unless the old table was read twice with identical bytes and starts AA 50
//  - a table that does not verify after writing is retried, then the old table is put back
//
// No exceptions, no heap allocation. replace_table uses two static buffers, so it is not reentrant.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace repartition {

constexpr uint32_t PTABLE_ADDR = 0x8000, SECTOR = 0x1000, APP0_ADDR = 0x10000;
constexpr size_t PTABLE_LEN = 0xC00;
static_assert(PTABLE_ADDR % SECTOR == 0, "the table must start on a sector boundary");
static_assert(PTABLE_LEN <= SECTOR, "the table must fit in the one sector that gets erased");

struct Part {
  const char *label;
  uint32_t address;
  uint32_t size;
};

inline constexpr Part STOCK[5] = {{"nvs", 0x9000, 0x5000},
                                  {"otadata", 0xE000, 0x2000},
                                  {"app0", 0x10000, 0xC0000},
                                  {"app1", 0xD0000, 0xC0000},
                                  {"spiffs", 0x190000, 0x270000}};
inline constexpr Part TARGET[5] = {{"nvs", 0x9000, 0x5000},
                                   {"otadata", 0xE000, 0x2000},
                                   {"app0", 0x10000, 0x140000},
                                   {"app1", 0x150000, 0x140000},
                                   {"spiffs", 0x290000, 0x170000}};

namespace detail {

// A null label never matches anything, including another null label.
inline bool same_part(const Part &a, const Part &b) {
  return a.label != nullptr && b.label != nullptr && a.address == b.address && a.size == b.size &&
         std::strcmp(a.label, b.label) == 0;
}

inline size_t count_part(const Part *list, size_t n, const Part &p) {
  size_t c = 0;
  for (size_t i = 0; i < n; i++)
    if (same_part(list[i], p)) c++;
  return c;
}

}  // namespace detail

// Same set of partitions, order-insensitive, labels compared with strcmp. Duplicates must match in
// number, so a repeated entry cannot stand in for a missing one. Any null label in `have` fails.
inline bool layout_equals(const Part *have, size_t n, const Part *want, size_t m) {
  if (n != m) return false;
  if (n == 0) return true;
  if (have == nullptr || want == nullptr) return false;
  // With n == m, every entry of `have` occurring exactly as often in `want` as in `have` makes the
  // two lists equal as multisets.
  for (size_t i = 0; i < n; i++) {
    if (have[i].label == nullptr) return false;
    if (detail::count_part(have, n, have[i]) != detail::count_part(want, m, have[i])) return false;
  }
  return true;
}

enum class Action { ALREADY_DONE, WRONG_SLOT, UNEXPECTED_LAYOUT, WRITE };

inline Action decide(uint32_t running_addr, const Part *loaded, size_t n) {
  if (layout_equals(loaded, n, TARGET, sizeof(TARGET) / sizeof(TARGET[0]))) return Action::ALREADY_DONE;
  if (layout_equals(loaded, n, STOCK, sizeof(STOCK) / sizeof(STOCK[0])))
    return running_addr == APP0_ADDR ? Action::WRITE : Action::WRONG_SLOT;
  return Action::UNEXPECTED_LAYOUT;
}

struct Flash {
  virtual bool erase(uint32_t a, size_t n) = 0;
  virtual bool write(uint32_t a, const uint8_t *s, size_t n) = 0;
  virtual bool read(uint32_t a, uint8_t *d, size_t n) = 0;
  virtual ~Flash() = default;
};

enum class WriteResult { OK, RESTORED_OLD, FAILED, BAD_INPUT, NOT_STARTED };

namespace detail {
// Erase the table sector, write `src` (PTABLE_LEN bytes), read it back into `readback`, compare.
// Any failed step fails the attempt; nothing is written after a failed erase.
inline bool write_and_verify(Flash &f, const uint8_t *src, uint8_t *readback) {
  if (!f.erase(PTABLE_ADDR, SECTOR)) return false;
  if (!f.write(PTABLE_ADDR, src, PTABLE_LEN)) return false;
  if (!f.read(PTABLE_ADDR, readback, PTABLE_LEN)) return false;
  return std::memcmp(readback, src, PTABLE_LEN) == 0;
}
}  // namespace detail

// OK            the new table is in flash and read back identical
// RESTORED_OLD  the new table never verified; the old table was put back and verified
// FAILED        an erase or write was attempted and neither the new nor the old table verified; the
//               table may be unusable
// BAD_INPUT     refused before any flash call: wrong length, no AA 50 magic, null, or attempts < 1
// NOT_STARTED   flash was not touched (no erase, no write): the old table could not be read, does not
//               start AA 50, or two reads of it differ. Without a trustworthy backup there is no way
//               back, so nothing is attempted.
inline WriteResult replace_table(Flash &f, const uint8_t *table, size_t len, int attempts = 3) {
  if (table == nullptr || len != PTABLE_LEN || table[0] != 0xAA || table[1] != 0x50 || attempts < 1)
    return WriteResult::BAD_INPUT;

  static uint8_t backup[PTABLE_LEN];
  static uint8_t readback[PTABLE_LEN];

  // Only start if the old table is a trustworthy backup: read it twice (a read that returns true
  // with wrong bytes would otherwise be "restored" later and reported as success) and require the
  // magic. No MD5 check: the stock table may not carry an MD5 entry.
  if (!f.read(PTABLE_ADDR, backup, PTABLE_LEN)) return WriteResult::NOT_STARTED;
  if (!f.read(PTABLE_ADDR, readback, PTABLE_LEN)) return WriteResult::NOT_STARTED;
  if (std::memcmp(backup, readback, PTABLE_LEN) != 0) return WriteResult::NOT_STARTED;
  if (backup[0] != 0xAA || backup[1] != 0x50) return WriteResult::NOT_STARTED;

  for (int i = 0; i < attempts; i++)
    if (detail::write_and_verify(f, table, readback)) return WriteResult::OK;

  for (int i = 0; i < attempts; i++)
    if (detail::write_and_verify(f, backup, readback)) return WriteResult::RESTORED_OLD;

  return WriteResult::FAILED;
}

}  // namespace repartition
