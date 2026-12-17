// Host stub for tests/test_geekdisp.cpp (just enough of the ESP-IDF/ESPHome API geekdisp.h uses).
#pragma once
#include "esp_partition.h"
typedef uint32_t nvs_handle_t;
#define NVS_READWRITE 1
#define NVS_READONLY 0
inline esp_err_t nvs_open(const char *, int, nvs_handle_t *) { return ESP_FAIL; }
inline esp_err_t nvs_set_str(nvs_handle_t, const char *, const char *) { return ESP_FAIL; }
inline esp_err_t nvs_get_str(nvs_handle_t, const char *, char *, size_t *) { return ESP_FAIL; }
inline esp_err_t nvs_commit(nvs_handle_t) { return ESP_FAIL; }
inline void nvs_close(nvs_handle_t) {}
