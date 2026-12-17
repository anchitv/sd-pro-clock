// Host stub for tests/test_geekdisp.cpp (just enough of the ESP-IDF/ESPHome API geekdisp.h uses).
#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_PARTITION_TYPE_DATA 1
#define ESP_PARTITION_SUBTYPE_ANY 0xff
struct esp_partition_t { size_t size; };
extern uint8_t g_flash[];
extern int g_erase_count[];
extern int g_bad_writes;
extern long g_reads;
extern esp_partition_t g_part;
extern long long g_erase_cost_us;
void fake_advance(long long us);
inline const esp_partition_t *esp_partition_find_first(int, int, const char *) { return &g_part; }
inline esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t n) {
  if (off + n > p->size) return ESP_FAIL; g_reads++; memcpy(dst, g_flash + off, n); return ESP_OK; }
inline esp_err_t esp_partition_erase_range(const esp_partition_t *p, size_t off, size_t n) {
  if (off % 4096 || n % 4096 || off + n > p->size) return ESP_FAIL;
  fake_advance(g_erase_cost_us * (long long) (n / 4096)); memset(g_flash + off, 0xff, n); for (size_t s = off / 4096; s < (off + n) / 4096; s++) g_erase_count[s]++; return ESP_OK; }
inline esp_err_t esp_partition_write(const esp_partition_t *p, size_t off, const void *src, size_t n) {
  if (off + n > p->size) return ESP_FAIL;
  for (size_t i = 0; i < n; i++) { if (g_flash[off + i] != 0xff) g_bad_writes++; g_flash[off + i] &= ((const uint8_t *) src)[i]; }
  return ESP_OK; }
