// Host stub for tests/test_geekdisp.cpp (just enough of the ESP-IDF/ESPHome API geekdisp.h uses).
#pragma once
#include "FreeRTOS.h"
extern int g_lock_fail;  // test: make takes time out
inline SemaphoreHandle_t xSemaphoreCreateMutex() { static int m; return &m; }
inline BaseType_t xSemaphoreTake(SemaphoreHandle_t, TickType_t t) { return (g_lock_fail && t != portMAX_DELAY) ? 0 : pdTRUE; }
inline BaseType_t xSemaphoreGive(SemaphoreHandle_t) { return pdTRUE; }
