#pragma once
// ESP-IDF glue for the one-shot repartition firmware: implements the Flash and Device interfaces of
// repartition_logic.h, which reads the loaded partition table, decides, and (only for the stock
// layout, running from app0) replaces the table at 0x8000 with NEW_PTABLE. Its own flash writes stay
// inside [0x8000, 0x9000), apart from the otadata confirm (by ESP-IDF) and the attempt marker (NVS).
//
// run() is called once from the ESPHome on_boot lambda, retry()/restore() from the HA buttons, all on
// the main loop task; each returns a Status. They never wait: the YAML publishes the status and
// reboots 3 s after WRITE_OK, and re-logs FAILED from an interval, so the main loop (API, OTA, logs)
// keeps running in every state. While the status is FAILED, OTA uploads are refused (an upload ends in
// a reboot, which would boot an unknown table): see block_ota().
//
// Before writing, run_steps() checks that the boot partition (what otadata selects) is the running
// one, and confirms the running image (cancels a pending OTA rollback). Otherwise the next boot could
// pick app1, which the new table leaves without an image: a mismatch, or a reboot before ESPHome's
// own 60 s confirm making the bootloader roll back.

#include <cstddef>
#include <cstdint>
#include <sdkconfig.h>
#include <esp_flash.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_rom_md5.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <nvs.h>
#include "esphome/components/ota/ota_backend.h"
#include "esphome/core/log.h"
#include "new_ptable.h"
#include "repartition_logic.h"

// Without it esp_flash_erase_region aborts on 0x8000 (before erasing, so safe, but every boot).
#if !CONFIG_SPI_FLASH_DANGEROUS_WRITE_ALLOWED
#error "repartition needs CONFIG_SPI_FLASH_DANGEROUS_WRITE_ALLOWED=y (repartition.yaml sdkconfig_options)"
#endif

namespace repartition {

static_assert(NEW_PTABLE_LEN == PTABLE_LEN, "NEW_PTABLE must be one partition table long");
static_assert(ptable_matches(NEW_PTABLE, NEW_PTABLE_LEN, TARGET, TARGET_N),
              "NEW_PTABLE (new_ptable.h) is not the table for TARGET (repartition_logic.h)");

static const char *const TAG = "repartition";
static const char *const NVS_NAMESPACE = "repartition";
static const char *const NVS_KEY = "attempted";

// The FAILED line, logged by run() and again every 10 s by the YAML while the status stays FAILED.
inline void log_failed() {
  ESP_LOGE(TAG, "FAILED: neither the new nor the old table verified; DO NOT power off; table state unknown; "
                "OTA uploads are refused; press \"Retry new table\" or \"Restore old table\"");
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

struct IdfDevice : Device {
  IdfFlash idf_flash;

  bool running_address(uint32_t &a) override {
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running == nullptr) return false;
    a = running->address;
    ESP_LOGI(TAG, "running partition at 0x%x", (unsigned) a);
    return true;
  }

  bool boot_address(uint32_t &a) override {
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    if (boot == nullptr) {
      ESP_LOGI(TAG, "boot partition: none reported");
      return false;
    }
    a = boot->address;
    ESP_LOGI(TAG, "boot partition at 0x%x", (unsigned) a);
    return true;
  }

  // Every partition of the loaded table, whatever its type (ESP-IDF 5.5 lists only table entries and
  // partitions registered at run time; ESPHome registers some only during a partition/bootloader OTA).
  bool gather(Part (&out)[MAX_LOADED], size_t &n) override {
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr);
    const bool fits = collect(out, n, [&it](Part &p) {
      if (it == nullptr) return false;
      const esp_partition_t *e = esp_partition_get(it);
      p = Part{e->label, static_cast<uint8_t>(e->type), static_cast<uint8_t>(e->subtype), e->address, e->size};
      it = esp_partition_next(it);  // releases the iterator at the end
      return true;
    });
    if (it != nullptr) esp_partition_iterator_release(it);
    ESP_LOGI(TAG, "loaded partitions: %u%s", (unsigned) n, fits ? "" : " (more than the maximum of 16)");
    for (size_t i = 0; i < n; i++)
      ESP_LOGI(TAG, "  %-8s type 0x%02x subtype 0x%02x address 0x%06x size 0x%06x", out[i].label,
               (unsigned) out[i].type, (unsigned) out[i].subtype, (unsigned) out[i].address,
               (unsigned) out[i].size);
    return fits;
  }

  ImageState confirm_image() override {
    const esp_err_t marked = esp_ota_mark_app_valid_cancel_rollback();
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_err_t got = esp_ota_get_state_partition(running, &st);
    ESP_LOGI(TAG, "running image state %d (mark valid: 0x%x, get state: 0x%x)", (int) st, (unsigned) marked,
             (unsigned) got);
    if (got == ESP_ERR_NOT_SUPPORTED) return ImageState::NO_OTA_STATE;
    if (got != ESP_OK) return ImageState::ERROR;
    switch (st) {
      case ESP_OTA_IMG_VALID: return ImageState::VALID;
      case ESP_OTA_IMG_UNDEFINED: return ImageState::UNDEFINED;
      case ESP_OTA_IMG_NEW: return ImageState::NEW;
      case ESP_OTA_IMG_PENDING_VERIFY: return ImageState::PENDING_VERIFY;
      case ESP_OTA_IMG_INVALID: return ImageState::INVALID;
      case ESP_OTA_IMG_ABORTED: return ImageState::ABORTED;
      default: return ImageState::ERROR;
    }
  }

  // The nvs partition is the same in both layouts, so the marker survives the rewrite.
  Marker read_marker() override {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return Marker::NOT_SET;  // namespace never written
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "nvs_open (read) failed: 0x%x", (unsigned) err);
      return Marker::ERROR;
    }
    uint8_t v = 0;
    err = nvs_get_u8(h, NVS_KEY, &v);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return Marker::NOT_SET;
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "nvs_get_u8 failed: 0x%x", (unsigned) err);
      return Marker::ERROR;
    }
    return Marker::SET;
  }

  bool set_marker() override {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
      err = nvs_set_u8(h, NVS_KEY, 1);
      if (err == ESP_OK) err = nvs_commit(h);
      nvs_close(h);
    }
    if (err != ESP_OK) ESP_LOGE(TAG, "storing the attempt marker failed: 0x%x", (unsigned) err);
    return err == ESP_OK;
  }

  bool clear_marker() override {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
      err = nvs_erase_key(h, NVS_KEY);
      if (err == ESP_OK) err = nvs_commit(h);
      nvs_close(h);
    }
    if (err != ESP_OK) ESP_LOGE(TAG, "clearing the attempt marker failed: 0x%x; it stays set", (unsigned) err);
    return err == ESP_OK;
  }

  bool md5(const uint8_t *data, size_t len, uint8_t digest[16]) override {
    md5_context_t ctx;
    esp_rom_md5_init(&ctx);
    esp_rom_md5_update(&ctx, data, len);
    esp_rom_md5_final(digest, &ctx);
    return true;
  }

  Flash &flash() override { return idf_flash; }
};

// Holds ESPHome's OTA update lock while `block` is true: the OTA backend's begin() then fails with
// "update busy" before touching flash, and no reboot follows.
inline void block_ota(bool block) {
  static esphome::ota::UpdateLock lock;
  if (!block) {
    lock.release();
    return;
  }
  if (lock.try_acquire()) ESP_LOGW(TAG, "OTA uploads are refused until the status leaves FAILED");
  else ESP_LOGE(TAG, "could not block OTA uploads (an update holds the lock)");
}

inline void log_status(Status s) {
  switch (s) {
    case Status::NO_RUNNING_PARTITION: ESP_LOGE(TAG, "no running partition reported; refusing to do anything"); break;
    case Status::ALREADY_DONE: ESP_LOGI(TAG, "ALREADY_DONE: new layout active"); break;
    case Status::WRONG_SLOT: ESP_LOGW(TAG, "WRONG_SLOT: not running from app0, upload this firmware once more"); break;
    case Status::UNEXPECTED_LAYOUT:
      ESP_LOGE(TAG, "UNEXPECTED_LAYOUT: loaded table is neither the stock nor the target layout; flash untouched");
      break;
    case Status::ATTEMPTED_BEFORE:
      ESP_LOGW(TAG, "ATTEMPTED_BEFORE: an earlier boot already tried; flash untouched; press \"Retry new table\"");
      break;
    case Status::NVS_ERROR: ESP_LOGE(TAG, "NVS_ERROR: attempt marker not readable/storable; flash untouched"); break;
    case Status::BOOT_MISMATCH: ESP_LOGE(TAG, "BOOT_MISMATCH: boot partition is not the running one; not writing"); break;
    case Status::NOT_CONFIRMED: ESP_LOGE(TAG, "NOT_CONFIRMED: running image not confirmed; not writing"); break;
    case Status::WRITE_OK: ESP_LOGI(TAG, "WRITE OK, rebooting in 3 s"); break;
    case Status::RESTORED_OLD: ESP_LOGE(TAG, "new table did not verify; old table restored; safe to reboot"); break;
    case Status::NOT_STARTED: ESP_LOGE(TAG, "NOT_STARTED: backup read failed or invalid; flash untouched; safe to reboot"); break;
    case Status::BAD_INPUT: ESP_LOGE(TAG, "BAD_INPUT: embedded partition table rejected; flash untouched"); break;
    case Status::FAILED: log_failed(); break;
    case Status::NOT_RUN: break;
  }
}

inline Status finish(Status s) {
  log_status(s);
  block_ota(s == Status::FAILED);
  return s;
}

inline Status run() {
  IdfDevice dev;
  return finish(run_steps(dev, NEW_PTABLE, NEW_PTABLE_LEN, false));
}

// "Retry new table" button; `current` is the Status stored in an int.
inline Status retry(int current) {
  const Status cur = static_cast<Status>(current);
  if (retry_kind(cur) == RetryKind::REFUSE) {
    ESP_LOGW(TAG, "Retry refused: status is %s", status_text(current));
    return cur;
  }
  ESP_LOGW(TAG, "Retry requested (status %s)", status_text(current));
  IdfDevice dev;
  return finish(retry_steps(dev, cur, NEW_PTABLE, NEW_PTABLE_LEN));
}

// "Restore old table" button; `current` is the Status stored in an int.
inline Status restore(int current) {
  const Status cur = static_cast<Status>(current);
  if (cur != Status::FAILED || !detail::buffers().backup_valid) {
    ESP_LOGW(TAG, "Restore refused: status is %s, backup %s", status_text(current),
             detail::buffers().backup_valid ? "valid" : "not valid");
    return cur;
  }
  ESP_LOGW(TAG, "Restore requested");
  IdfDevice dev;
  return finish(restore_steps(dev, cur));
}

}  // namespace repartition
