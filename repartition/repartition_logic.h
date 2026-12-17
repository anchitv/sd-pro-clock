#pragma once
// Decision and write logic for replacing the flash partition table (0x8000, 0xC00 bytes in one
// 0x1000 sector). Deliberately free of ESP-IDF headers so it can be unit tested on the host:
// the device build supplies Flash and Device implementations (repartition.h), the tests supply fakes.
//
// Safety rules encoded here:
//  - never write unless the loaded table is exactly the recorded stock layout (label, type, subtype,
//    address, size of every partition, nothing extra) AND we run from app0 AND app0 is the boot slot
//    AND the running image is confirmed
//  - never write a table that is not byte for byte the ESP-IDF table for TARGET (with a valid MD5)
//  - write automatically at most once: an attempt marker is persisted (in NVS) before the first erase,
//    and a later boot that finds it does not write again; only an explicit Retry does
//  - flash writes are confined to [PTABLE_ADDR, PTABLE_ADDR + SECTOR)
//  - nothing is erased unless the old table was read twice with identical bytes and starts AA 50
//  - a table that does not verify after writing is retried, then the old table is put back
//
// No exceptions, no heap allocation. The table writes use static buffers, so they are not reentrant.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace repartition {

constexpr uint32_t PTABLE_ADDR = 0x8000, SECTOR = 0x1000, APP0_ADDR = 0x10000;
constexpr size_t PTABLE_LEN = 0xC00;
constexpr size_t ENTRY_LEN = 32;    // one partition entry, and the MD5 record
constexpr size_t MAX_LOADED = 16;   // more loaded partitions than this is an unexpected layout
static_assert(PTABLE_ADDR % SECTOR == 0, "the table must start on a sector boundary");
static_assert(PTABLE_LEN <= SECTOR, "the table must fit in the one sector that gets erased");

// ESP-IDF partition types and subtypes (esp_partition.h) used by the two layouts.
constexpr uint8_t TYPE_APP = 0x00, TYPE_DATA = 0x01;
constexpr uint8_t SUBTYPE_OTA_0 = 0x10, SUBTYPE_OTA_1 = 0x11;                          // app
constexpr uint8_t SUBTYPE_OTADATA = 0x00, SUBTYPE_NVS = 0x02, SUBTYPE_SPIFFS = 0x82;  // data

struct Part {
  const char *label;
  uint8_t type;
  uint8_t subtype;
  uint32_t address;
  uint32_t size;
};

// The device's table before (addresses and sizes read from the device; types and subtypes are the
// ESP-IDF ones for these labels, a device that differs is refused as UNEXPECTED_LAYOUT) and after.
// TARGET must match partitions.csv; repartition.h static_asserts it against the bytes of NEW_PTABLE.
inline constexpr Part STOCK[5] = {{"nvs", TYPE_DATA, SUBTYPE_NVS, 0x9000, 0x5000},
                                  {"otadata", TYPE_DATA, SUBTYPE_OTADATA, 0xE000, 0x2000},
                                  {"app0", TYPE_APP, SUBTYPE_OTA_0, 0x10000, 0xC0000},
                                  {"app1", TYPE_APP, SUBTYPE_OTA_1, 0xD0000, 0xC0000},
                                  {"spiffs", TYPE_DATA, SUBTYPE_SPIFFS, 0x190000, 0x270000}};
inline constexpr Part TARGET[5] = {{"nvs", TYPE_DATA, SUBTYPE_NVS, 0x9000, 0x5000},
                                   {"otadata", TYPE_DATA, SUBTYPE_OTADATA, 0xE000, 0x2000},
                                   {"app0", TYPE_APP, SUBTYPE_OTA_0, 0x10000, 0x140000},
                                   {"app1", TYPE_APP, SUBTYPE_OTA_1, 0x150000, 0x140000},
                                   {"spiffs", TYPE_DATA, SUBTYPE_SPIFFS, 0x290000, 0x170000}};
constexpr size_t STOCK_N = sizeof(STOCK) / sizeof(STOCK[0]);
constexpr size_t TARGET_N = sizeof(TARGET) / sizeof(TARGET[0]);

namespace detail {

constexpr bool str_eq(const char *a, const char *b) {
  for (; *a != '\0' || *b != '\0'; a++, b++)
    if (*a != *b) return false;
  return true;
}

constexpr size_t str_len(const char *s) {
  size_t n = 0;
  while (s[n] != '\0') n++;
  return n;
}

constexpr uint32_t le32(const uint8_t *p) {
  return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

// A null label never matches anything, including another null label.
constexpr bool same_part(const Part &a, const Part &b) {
  return a.label != nullptr && b.label != nullptr && a.type == b.type && a.subtype == b.subtype &&
         a.address == b.address && a.size == b.size && str_eq(a.label, b.label);
}

constexpr size_t count_part(const Part *list, size_t n, const Part &p) {
  size_t c = 0;
  for (size_t i = 0; i < n; i++)
    if (same_part(list[i], p)) c++;
  return c;
}

constexpr const Part *find_at(const Part *list, size_t n, uint32_t address) {
  for (size_t i = 0; i < n; i++)
    if (list[i].address == address) return &list[i];
  return nullptr;
}

}  // namespace detail

// Same set of partitions, order-insensitive, every field compared (labels by text). Duplicates must
// match in number, so a repeated entry cannot stand in for a missing one. Any null label in `have` fails.
constexpr bool layout_equals(const Part *have, size_t n, const Part *want, size_t m) {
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

// What makes "running from APP0_ADDR under the stock layout" safe to rewrite: the running image stays
// where it is, in a partition of the same label/type/subtype that is at least as large (so otadata
// still selects it), and every nvs and otadata partition is unchanged (Wi-Fi credentials, boot slot).
constexpr bool layouts_compatible(const Part *stock, size_t sn, const Part *target, size_t tn) {
  const Part *s = detail::find_at(stock, sn, APP0_ADDR);
  const Part *t = detail::find_at(target, tn, APP0_ADDR);
  if (s == nullptr || t == nullptr || s->label == nullptr || t->label == nullptr) return false;
  if (s->type != TYPE_APP || t->type != s->type || t->subtype != s->subtype || t->size < s->size ||
      !detail::str_eq(s->label, t->label))
    return false;
  for (size_t i = 0; i < sn; i++) {
    const Part &p = stock[i];
    if (p.type == TYPE_DATA && (p.subtype == SUBTYPE_NVS || p.subtype == SUBTYPE_OTADATA) &&
        detail::count_part(target, tn, p) != 1)
      return false;
  }
  return true;
}
static_assert(layouts_compatible(STOCK, STOCK_N, TARGET, TARGET_N),
              "TARGET must keep the image at APP0_ADDR and leave nvs and otadata unchanged");

// True if `t` is byte for byte the ESP-IDF table for `parts`, in order: one 32-byte entry per part
// (AA 50, type, subtype, offset, size, label NUL-padded to 16 bytes, flags 0), then the MD5 record
// header (EB EB and 14 x FF), then 0xFF from the end of the MD5 record to PTABLE_LEN. The 16 digest
// bytes at md5_digest_offset(n) are not checked here (no constexpr MD5): see new_table_ok().
constexpr bool ptable_matches(const uint8_t *t, size_t len, const Part *parts, size_t n) {
  if (t == nullptr || parts == nullptr || len != PTABLE_LEN || (n + 1) * ENTRY_LEN > len) return false;
  for (size_t i = 0; i < n; i++) {
    const uint8_t *e = t + i * ENTRY_LEN;
    const Part &p = parts[i];
    if (p.label == nullptr) return false;
    const size_t label_len = detail::str_len(p.label);
    if (label_len == 0 || label_len >= 16) return false;
    if (e[0] != 0xAA || e[1] != 0x50 || e[2] != p.type || e[3] != p.subtype || detail::le32(e + 4) != p.address ||
        detail::le32(e + 8) != p.size || detail::le32(e + 28) != 0)
      return false;
    for (size_t k = 0; k < 16; k++)
      if (e[12 + k] != (k < label_len ? static_cast<uint8_t>(p.label[k]) : 0)) return false;
  }
  const uint8_t *m = t + n * ENTRY_LEN;
  if (m[0] != 0xEB || m[1] != 0xEB) return false;
  for (size_t k = 2; k < 16; k++)
    if (m[k] != 0xFF) return false;
  for (size_t k = (n + 1) * ENTRY_LEN; k < len; k++)
    if (t[k] != 0xFF) return false;
  return true;
}

// The MD5 digest of the first n * ENTRY_LEN bytes sits in the last 16 bytes of the MD5 record.
constexpr size_t md5_digest_offset(size_t n) { return n * ENTRY_LEN + 16; }

enum class Action { ALREADY_DONE, WRONG_SLOT, UNEXPECTED_LAYOUT, WRITE };

inline Action decide(uint32_t running_addr, const Part *loaded, size_t n) {
  if (layout_equals(loaded, n, TARGET, TARGET_N)) return Action::ALREADY_DONE;
  if (layout_equals(loaded, n, STOCK, STOCK_N))
    return running_addr == APP0_ADDR ? Action::WRITE : Action::WRONG_SLOT;
  return Action::UNEXPECTED_LAYOUT;
}

// Copies partitions from `next` (bool next(Part &): false at the end) into `out`. False if there are
// more than N; `n` is then N.
template<size_t N, typename Next> bool collect(Part (&out)[N], size_t &n, Next &&next) {
  n = 0;
  Part p{};
  while (next(p)) {
    if (n == N) return false;
    out[n++] = p;
  }
  return true;
}

struct Flash {
  virtual bool erase(uint32_t a, size_t n) = 0;
  virtual bool write(uint32_t a, const uint8_t *s, size_t n) = 0;
  virtual bool read(uint32_t a, uint8_t *d, size_t n) = 0;
  virtual ~Flash() = default;
};

enum class WriteResult { OK, RESTORED_OLD, FAILED, BAD_INPUT, NOT_STARTED };

namespace detail {

// All in DRAM (.bss). The table is copied here before writing: esp_flash_write sends a source in
// flash (rodata) 32 bytes per program operation, which lengthens the erase-to-verified window.
struct Buffers {
  alignas(4) uint8_t table[PTABLE_LEN];
  alignas(4) uint8_t backup[PTABLE_LEN];  // the old table, read before the first erase
  alignas(4) uint8_t readback[PTABLE_LEN];
  bool backup_valid;  // backup was read twice with identical bytes and starts AA 50
};
inline Buffers &buffers() {
  static Buffers b;
  return b;
}

// Erase the table sector, write `src` (PTABLE_LEN bytes), read it back into `readback`, compare.
// Any failed step fails the attempt; nothing is written after a failed erase.
inline bool write_and_verify(Flash &f, const uint8_t *src, uint8_t *readback) {
  if (!f.erase(PTABLE_ADDR, SECTOR)) return false;
  if (!f.write(PTABLE_ADDR, src, PTABLE_LEN)) return false;
  if (!f.read(PTABLE_ADDR, readback, PTABLE_LEN)) return false;
  return std::memcmp(readback, src, PTABLE_LEN) == 0;
}

inline bool table_input_ok(const uint8_t *table, size_t len, int attempts) {
  return table != nullptr && len == PTABLE_LEN && table[0] == 0xAA && table[1] == 0x50 && attempts >= 1;
}

// Needs a valid backup. Up to `attempts` times the new table, then up to `attempts` times the backup.
inline WriteResult write_new_then_old(Flash &f, const uint8_t *table, int attempts) {
  Buffers &b = buffers();
  if (table != b.table) std::memcpy(b.table, table, PTABLE_LEN);
  for (int i = 0; i < attempts; i++)
    if (write_and_verify(f, b.table, b.readback)) return WriteResult::OK;
  for (int i = 0; i < attempts; i++)
    if (write_and_verify(f, b.backup, b.readback)) return WriteResult::RESTORED_OLD;
  return WriteResult::FAILED;
}

}  // namespace detail

// OK            the new table is in flash and read back identical
// RESTORED_OLD  the new table never verified; the old table was put back and verified
// FAILED        an erase or write was attempted and neither the new nor the old table verified; the
//               table may be unusable. The backup stays in RAM for retry_after_failure/restore_old_table.
// BAD_INPUT     refused before any flash call: wrong length, no AA 50 magic, null, or attempts < 1
// NOT_STARTED   flash was not touched (no erase, no write): the old table could not be read, does not
//               start AA 50, or two reads of it differ. Without a trustworthy backup there is no way
//               back, so nothing is attempted.
inline WriteResult replace_table(Flash &f, const uint8_t *table, size_t len, int attempts = 3) {
  if (!detail::table_input_ok(table, len, attempts)) return WriteResult::BAD_INPUT;

  detail::Buffers &b = detail::buffers();
  b.backup_valid = false;
  // Only start if the old table is a trustworthy backup: read it twice (a read that returns true
  // with wrong bytes would otherwise be "restored" later and reported as success) and require the
  // magic. No MD5 check: the stock table may not carry an MD5 entry.
  if (!f.read(PTABLE_ADDR, b.backup, PTABLE_LEN)) return WriteResult::NOT_STARTED;
  if (!f.read(PTABLE_ADDR, b.readback, PTABLE_LEN)) return WriteResult::NOT_STARTED;
  if (std::memcmp(b.backup, b.readback, PTABLE_LEN) != 0) return WriteResult::NOT_STARTED;
  if (b.backup[0] != 0xAA || b.backup[1] != 0x50) return WriteResult::NOT_STARTED;
  b.backup_valid = true;

  return detail::write_new_then_old(f, table, attempts);
}

// After FAILED: the same new-then-old sequence as replace_table, with the backup it read earlier
// (the table in flash is unknown now). NOT_STARTED, without a flash call, if there is no valid backup.
inline WriteResult retry_after_failure(Flash &f, const uint8_t *table, size_t len, int attempts = 3) {
  if (!detail::table_input_ok(table, len, attempts)) return WriteResult::BAD_INPUT;
  if (!detail::buffers().backup_valid) return WriteResult::NOT_STARTED;
  return detail::write_new_then_old(f, table, attempts);
}

// After FAILED: put the backup back. RESTORED_OLD, FAILED, or NOT_STARTED (no valid backup, no flash call).
inline WriteResult restore_old_table(Flash &f, int attempts = 3) {
  detail::Buffers &b = detail::buffers();
  if (!b.backup_valid || attempts < 1) return WriteResult::NOT_STARTED;
  for (int i = 0; i < attempts; i++)
    if (detail::write_and_verify(f, b.backup, b.readback)) return WriteResult::RESTORED_OLD;
  return WriteResult::FAILED;
}

// ------------------------------------------------------------------------------------------------
// The whole run, over a Device so the order of the checks can be tested on the host.

// Outcome of run_steps/retry_steps/restore_steps; the YAML stores it in an int.
enum class Status : int {
  NOT_RUN = 0,
  ALREADY_DONE,
  WRONG_SLOT,
  UNEXPECTED_LAYOUT,
  BOOT_MISMATCH,
  NOT_CONFIRMED,
  WRITE_OK,
  RESTORED_OLD,
  NOT_STARTED,
  BAD_INPUT,
  FAILED,
  NO_RUNNING_PARTITION,
  ATTEMPTED_BEFORE,  // an earlier boot already tried (and did not finish); waits for Retry
  NVS_ERROR,         // the attempt marker could not be read or stored; nothing written
};

// Text for the "Repartition status" sensor; `s` is a Status stored in an int.
inline const char *status_text(int s) {
  switch (static_cast<Status>(s)) {
    case Status::ALREADY_DONE: return "ALREADY_DONE";
    case Status::WRONG_SLOT: return "WRONG_SLOT";
    case Status::UNEXPECTED_LAYOUT: return "UNEXPECTED_LAYOUT";
    case Status::BOOT_MISMATCH: return "BOOT_MISMATCH";
    case Status::NOT_CONFIRMED: return "NOT_CONFIRMED";
    case Status::WRITE_OK: return "WRITE OK - rebooting";
    case Status::RESTORED_OLD: return "RESTORED_OLD - old table back; Retry or upload the main firmware";
    case Status::NOT_STARTED: return "NOT_STARTED";
    case Status::BAD_INPUT: return "BAD_INPUT";
    case Status::FAILED: return "FAILED - DO NOT POWER OFF; OTA blocked; press Retry or Restore";
    case Status::NO_RUNNING_PARTITION: return "NO_RUNNING_PARTITION";
    case Status::ATTEMPTED_BEFORE: return "ATTEMPTED_BEFORE - press Retry to write again";
    case Status::NVS_ERROR: return "NVS_ERROR";
    default: return "NOT_RUN";
  }
}

// What the "Retry new table" button does in each state.
//  AFTER_FAILURE  FAILED: write the new table again with the backup in RAM, then the backup
//  FULL_RUN       nothing half-written, flash holds a verified table: all checks again, ignoring the marker
//  REFUSE         anything else (not run yet, done, rebooting, or a check that a retry cannot fix)
enum class RetryKind { REFUSE, FULL_RUN, AFTER_FAILURE };
constexpr RetryKind retry_kind(Status s) {
  switch (s) {
    case Status::FAILED: return RetryKind::AFTER_FAILURE;
    case Status::RESTORED_OLD:
    case Status::ATTEMPTED_BEFORE:
    case Status::NOT_STARTED: return RetryKind::FULL_RUN;
    default: return RetryKind::REFUSE;
  }
}

// State of the running image after esp_ota_mark_app_valid_cancel_rollback(), from
// esp_ota_get_state_partition(). NO_OTA_STATE: ESP_ERR_NOT_SUPPORTED (not an OTA slot, or no rollback
// state). ERROR: any other error, or a state this list does not know.
enum class ImageState { VALID, UNDEFINED, NEW, PENDING_VERIFY, INVALID, ABORTED, NO_OTA_STATE, ERROR };
constexpr bool image_confirmed(ImageState s) {
  return s == ImageState::VALID || s == ImageState::UNDEFINED || s == ImageState::NO_OTA_STATE;
}

enum class Marker { NOT_SET, SET, ERROR };

// The device side of run_steps(): ESP-IDF calls in repartition.h, a fake in the tests.
struct Device {
  virtual bool running_address(uint32_t &a) = 0;                // false: no running partition reported
  virtual bool boot_address(uint32_t &a) = 0;                   // false: no boot partition reported
  virtual bool gather(Part (&out)[MAX_LOADED], size_t &n) = 0;  // every loaded partition; false: > MAX_LOADED
  virtual ImageState confirm_image() = 0;                       // cancel a pending rollback, report the state
  virtual Marker read_marker() = 0;                             // the persisted attempt marker
  virtual bool set_marker() = 0;                                // persist the attempt marker
  virtual bool clear_marker() = 0;                              // remove it (false: still set)
  virtual bool md5(const uint8_t *data, size_t len, uint8_t digest[16]) = 0;
  virtual Flash &flash() = 0;
  virtual ~Device() = default;
};

// `table` is the ESP-IDF table for TARGET, MD5 included.
inline bool new_table_ok(Device &dev, const uint8_t *table, size_t len) {
  if (!ptable_matches(table, len, TARGET, TARGET_N)) return false;
  uint8_t digest[16];
  if (!dev.md5(table, TARGET_N * ENTRY_LEN, digest)) return false;
  return std::memcmp(digest, table + md5_digest_offset(TARGET_N), sizeof(digest)) == 0;
}

// Checks in order; the first that fails decides the status and nothing after it runs. The only
// writes are confirm_image (otadata, by ESP-IDF), set_marker/clear_marker (NVS), and replace_table (0x8000).
// allow_repeat: an explicit Retry, which ignores (but still sets) the attempt marker.
inline Status run_steps(Device &dev, const uint8_t *table, size_t len, bool allow_repeat) {
  uint32_t running = 0;
  if (!dev.running_address(running)) return Status::NO_RUNNING_PARTITION;

  Part loaded[MAX_LOADED];
  size_t n = 0;
  if (!dev.gather(loaded, n)) return Status::UNEXPECTED_LAYOUT;
  switch (decide(running, loaded, n)) {
    case Action::ALREADY_DONE: return Status::ALREADY_DONE;
    case Action::WRONG_SLOT: return Status::WRONG_SLOT;
    case Action::UNEXPECTED_LAYOUT: return Status::UNEXPECTED_LAYOUT;
    case Action::WRITE: break;
  }

  if (!new_table_ok(dev, table, len)) return Status::BAD_INPUT;

  if (!allow_repeat) {
    switch (dev.read_marker()) {
      case Marker::SET: return Status::ATTEMPTED_BEFORE;
      case Marker::ERROR: return Status::NVS_ERROR;
      case Marker::NOT_SET: break;
    }
  }

  // The next boot follows otadata. If that is not the slot we run from, it would pick a slot the
  // new table leaves without an image.
  uint32_t boot = 0;
  if (!dev.boot_address(boot) || boot != running) return Status::BOOT_MISMATCH;

  // A reboot before ESPHome's own confirm would otherwise roll back to app1.
  if (!image_confirmed(dev.confirm_image())) return Status::NOT_CONFIRMED;

  // Before the first erase, so a boot after RESTORED_OLD (or a power cut) does not write again.
  if (!dev.set_marker()) return Status::NVS_ERROR;

  switch (replace_table(dev.flash(), table, len)) {
    case WriteResult::OK: return Status::WRITE_OK;
    case WriteResult::RESTORED_OLD: return Status::RESTORED_OLD;
    case WriteResult::NOT_STARTED:
      // Flash untouched, so nothing was attempted: the next boot may try again. If clearing fails the
      // marker stays set (the conservative side: the next boot then waits for Retry).
      dev.clear_marker();
      return Status::NOT_STARTED;
    case WriteResult::BAD_INPUT: return Status::BAD_INPUT;
    case WriteResult::FAILED: break;
  }
  return Status::FAILED;
}

// The "Retry new table" button. Returns `current` unchanged when retry_kind refuses.
inline Status retry_steps(Device &dev, Status current, const uint8_t *table, size_t len) {
  switch (retry_kind(current)) {
    case RetryKind::REFUSE: return current;
    case RetryKind::FULL_RUN: return run_steps(dev, table, len, true);
    case RetryKind::AFTER_FAILURE: break;
  }
  // The table in flash is unknown: only OK or RESTORED_OLD leave FAILED.
  if (!new_table_ok(dev, table, len)) return Status::FAILED;
  switch (retry_after_failure(dev.flash(), table, len)) {
    case WriteResult::OK: return Status::WRITE_OK;
    case WriteResult::RESTORED_OLD: return Status::RESTORED_OLD;
    default: return Status::FAILED;
  }
}

// The "Restore old table" button: only while FAILED, only with a valid backup. Returns `current`
// unchanged when refused.
inline Status restore_steps(Device &dev, Status current) {
  if (current != Status::FAILED) return current;
  return restore_old_table(dev.flash()) == WriteResult::RESTORED_OLD ? Status::RESTORED_OLD : Status::FAILED;
}

}  // namespace repartition
