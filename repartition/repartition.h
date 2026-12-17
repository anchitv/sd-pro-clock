#pragma once
// ESP-IDF glue for the one-shot repartition firmware: reads the loaded partition table, asks
// repartition_logic.h what to do, and (only for the stock layout, running from app0) replaces the
// table at 0x8000 with NEW_PTABLE. Its own flash writes stay inside [0x8000, 0x9000).
//
// run() is called once from the ESPHome on_boot lambda, on the main loop task, and returns a Status.
// It never waits: the YAML publishes the status, reboots 3 s after WRITE_OK, and re-logs FAILED
// from an interval, so the main loop (API, OTA, logs) keeps running in every state.
//
// Before writing, run() checks that the boot partition (what otadata selects) is the running one,
// and confirms the running image (cancels a pending OTA rollback). Otherwise the next boot could
// pick app1, which the new table leaves without an image: a mismatch, or a reboot before ESPHome's
// own 60 s confirm making the bootloader roll back. The confirm is the one flash write outside
// 0x8000-0x8FFF (the otadata entry, done by ESP-IDF itself).

#include <cstddef>
#include <cstdint>
#include <esp_flash.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include "esphome/core/log.h"
#include "new_ptable.h"
#include "repartition_logic.h"

namespace repartition {

static const char *const TAG = "repartition";

constexpr size_t MAX_LOADED = 16;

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
    case Status::RESTORED_OLD: return "RESTORED_OLD";
    case Status::NOT_STARTED: return "NOT_STARTED";
    case Status::BAD_INPUT: return "BAD_INPUT";
    case Status::FAILED: return "FAILED - DO NOT POWER OFF";
    case Status::NO_RUNNING_PARTITION: return "NO_RUNNING_PARTITION";
    default: return "NOT_RUN";
  }
}

// The FAILED line, logged by run() and again every 10 s by the YAML while the status stays FAILED.
inline void log_failed() {
  ESP_LOGE(TAG, "FAILED: neither the new nor the old table verified; DO NOT power off; table state unknown");
}

// Every flash call feeds the task watchdog first: replace_table can do up to 6 erase/write cycles in a
// row, and a watchdog panic part-way through would reboot into a half-written table. The loop task
// (the caller) is subscribed to the TWDT by ESPHome's arch_init(), so the feed is valid.
struct IdfFlash : Flash {
  bool erase(uint32_t a, size_t n) override {
    esp_task_wdt_reset();
    return esp_flash_erase_region(esp_flash_default_chip, a, n) == ESP_OK;
  }
  bool write(uint32_t a, const uint8_t *s, size_t n) override {
    esp_task_wdt_reset();
    return esp_flash_write(esp_flash_default_chip, s, a, n) == ESP_OK;
  }
  bool read(uint32_t a, uint8_t *d, size_t n) override {
    esp_task_wdt_reset();
    return esp_flash_read(esp_flash_default_chip, d, a, n) == ESP_OK;
  }
};

namespace detail {

// Cancel a pending OTA rollback for the running image, then check its state. True if the image is
// confirmed (VALID), or the bootloader has no rollback state for it (UNDEFINED, or not an OTA slot).
inline bool image_confirmed(const esp_partition_t *running) {
  const esp_err_t marked = esp_ota_mark_app_valid_cancel_rollback();
  esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
  const esp_err_t got = esp_ota_get_state_partition(running, &st);
  ESP_LOGI(TAG, "running image state %d (mark valid: 0x%x, get state: 0x%x)", (int) st, (unsigned) marked,
           (unsigned) got);
  if (got == ESP_ERR_NOT_SUPPORTED) return true;
  if (got == ESP_OK && (st == ESP_OTA_IMG_VALID || st == ESP_OTA_IMG_UNDEFINED)) return true;
  ESP_LOGE(TAG, "NOT_CONFIRMED: running image state %d; not writing", (int) st);
  return false;
}

// Collect the app and data partitions (two finds, not TYPE_ANY: newer ESP-IDF can list "bootloader" and
// "partition_table" pseudo-entries). Returns false if there are more than MAX_LOADED; `n` is then the
// number collected.
inline bool gather(Part (&out)[MAX_LOADED], size_t &n) {
  n = 0;
  const esp_partition_type_t types[] = {ESP_PARTITION_TYPE_APP, ESP_PARTITION_TYPE_DATA};
  for (esp_partition_type_t type : types) {
    esp_partition_iterator_t it = esp_partition_find(type, ESP_PARTITION_SUBTYPE_ANY, nullptr);
    while (it != nullptr) {
      if (n == MAX_LOADED) {
        esp_partition_iterator_release(it);
        return false;
      }
      const esp_partition_t *p = esp_partition_get(it);
      out[n++] = Part{p->label, p->address, p->size};
      it = esp_partition_next(it);
    }
  }
  return true;
}

}  // namespace detail

inline Status run() {
  const esp_partition_t *running = esp_ota_get_running_partition();
  if (running == nullptr) {
    ESP_LOGE(TAG, "no running partition reported; refusing to do anything");
    return Status::NO_RUNNING_PARTITION;
  }
  const uint32_t running_addr = running->address;
  ESP_LOGI(TAG, "running partition at 0x%x", (unsigned) running_addr);
  const esp_partition_t *boot = esp_ota_get_boot_partition();
  if (boot != nullptr) ESP_LOGI(TAG, "boot partition at 0x%x", (unsigned) boot->address);
  else ESP_LOGI(TAG, "boot partition: none reported");

  Part loaded[MAX_LOADED];
  size_t n = 0;
  const bool fits = detail::gather(loaded, n);
  ESP_LOGI(TAG, "loaded partitions: %u%s", (unsigned) n, fits ? "" : " (more than the maximum of 16)");
  for (size_t i = 0; i < n; i++)
    ESP_LOGI(TAG, "  %-8s address 0x%06x size 0x%06x", loaded[i].label, (unsigned) loaded[i].address,
             (unsigned) loaded[i].size);
  if (!fits) {
    ESP_LOGE(TAG, "UNEXPECTED_LAYOUT: more than %u partitions loaded; flash untouched", (unsigned) MAX_LOADED);
    return Status::UNEXPECTED_LAYOUT;
  }

  switch (decide(running_addr, loaded, n)) {
    case Action::ALREADY_DONE:
      ESP_LOGI(TAG, "ALREADY_DONE: new layout active");
      return Status::ALREADY_DONE;
    case Action::WRONG_SLOT:
      ESP_LOGW(TAG, "WRONG_SLOT: running from 0x%x, upload this firmware once more", (unsigned) running_addr);
      return Status::WRONG_SLOT;
    case Action::UNEXPECTED_LAYOUT:
      ESP_LOGE(TAG, "UNEXPECTED_LAYOUT: loaded table is neither the stock nor the target layout; flash untouched");
      return Status::UNEXPECTED_LAYOUT;
    case Action::WRITE:
      break;
  }

  // The next boot follows otadata. If that is not the slot we run from, it would pick a slot the
  // new table leaves without an image.
  if (boot == nullptr || boot->address != running_addr) {
    ESP_LOGE(TAG, "BOOT_MISMATCH: boot partition 0x%x != running 0x%x; not writing",
             (unsigned) (boot != nullptr ? boot->address : 0), (unsigned) running_addr);
    return Status::BOOT_MISMATCH;
  }

  if (!detail::image_confirmed(running)) return Status::NOT_CONFIRMED;

  ESP_LOGI(TAG, "WRITE: replacing the partition table at 0x%x", (unsigned) PTABLE_ADDR);
  IdfFlash flash;
  switch (replace_table(flash, NEW_PTABLE, NEW_PTABLE_LEN)) {
    case WriteResult::OK:
      ESP_LOGI(TAG, "WRITE OK, rebooting in 3 s");
      return Status::WRITE_OK;
    case WriteResult::RESTORED_OLD:
      ESP_LOGE(TAG, "new table did not verify; old table restored; safe to reboot");
      return Status::RESTORED_OLD;
    case WriteResult::NOT_STARTED:
      ESP_LOGE(TAG, "NOT_STARTED: backup read failed or invalid; flash untouched; safe to reboot");
      return Status::NOT_STARTED;
    case WriteResult::BAD_INPUT:
      ESP_LOGE(TAG, "BAD_INPUT: embedded partition table rejected; flash untouched");
      return Status::BAD_INPUT;
    case WriteResult::FAILED:
      break;
  }
  log_failed();
  return Status::FAILED;
}

}  // namespace repartition
