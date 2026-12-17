// Host stub for tests/test_geekdisp.cpp (just enough of the ESP-IDF/ESPHome API geekdisp.h uses).
#pragma once
#include <cstdint>
namespace esphome { namespace display {
enum ColorBitness { COLOR_BITNESS_565 };
class Display {
 public:
  virtual ~Display() = default;
  virtual void draw_pixels_at(int x, int y, int w, int h, const uint8_t *ptr, ColorBitness b, bool big_endian) = 0;
};
}}
