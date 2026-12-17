// Host stub for tests/test_geekdisp.cpp (just enough of the ESP-IDF/ESPHome API geekdisp.h uses).
#pragma once
#include "FreeRTOS.h"
inline BaseType_t xTaskCreate(void (*)(void *), const char *, uint32_t, void *, int, TaskHandle_t *h) { *h = nullptr; return 0; }
void stub_delay(uint32_t ms);
inline void vTaskDelay(TickType_t t) { stub_delay(t); }
inline void vTaskDelete(TaskHandle_t) {}
