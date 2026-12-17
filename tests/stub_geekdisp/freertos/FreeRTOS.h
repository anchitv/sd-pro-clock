// Host stub for tests/test_geekdisp.cpp (just enough of the ESP-IDF/ESPHome API geekdisp.h uses).
#pragma once
#include <cstdint>
typedef void *SemaphoreHandle_t;
typedef void *TaskHandle_t;
typedef int BaseType_t;
typedef uint32_t TickType_t;
#define pdTRUE 1
#define pdPASS 1
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(x) (x)
