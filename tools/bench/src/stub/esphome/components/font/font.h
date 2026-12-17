// Bench stand-in for ESPHome's esphome/components/font/font.h (ESPHome
// 2026.11.x). Glyph and Font are copied as-is (minus LVGL/ESP8266 bits);
// the method bodies are in esphome_copy.cpp, copied from font.cpp.
#pragma once

#include <cstddef>
#include <cstdint>

#include "esphome/components/display/display.h"

namespace esphome {

// esphome/core/helpers.h ConstVector (non-owning)
template<typename T> class ConstVector {
 public:
  constexpr ConstVector() = default;
  constexpr ConstVector(const T *data, size_t size) : data_(data), size_(size) {}
  const T *begin() const { return this->data_; }
  const T *end() const { return this->data_ + this->size_; }
  constexpr size_t size() const { return this->size_; }
  constexpr bool empty() const { return this->size_ == 0; }
  const constexpr T &operator[](size_t i) const { return this->data_[i]; }

 protected:
  const T *data_{nullptr};
  size_t size_{0};
};

namespace font {

class Glyph final {
 public:
  constexpr Glyph(uint32_t code_point, const uint8_t *data, int advance, int offset_x, int offset_y, int width,
                  int height)
      : code_point(code_point),
        data(data),
        advance(advance),
        offset_x(offset_x),
        offset_y(offset_y),
        width(width),
        height(height) {}

  bool is_less_or_equal(uint32_t other) const { return this->code_point <= other; }

  const uint32_t code_point;
  const uint8_t *data;
  int advance;
  int offset_x;
  int offset_y;
  int width;
  int height;
};

class Font final : public display::BaseFont {
 public:
  Font(const Glyph *data, int data_nr, int baseline, int height, int descender, int xheight, int capheight,
       uint8_t bpp = 1);

  const Glyph *find_glyph(uint32_t codepoint) const;

  void print(int x_start, int y_start, display::Display *display, Color color, const char *text,
             Color background) override;
  void measure(const char *str, int *width, int *x_offset, int *baseline, int *height) override;
  inline int get_baseline() { return this->baseline_; }
  inline int get_height() { return this->height_; }
  inline int get_ascender() { return this->baseline_; }
  inline int get_descender() { return this->descender_; }
  inline int get_linegap() { return this->linegap_; }
  inline int get_xheight() { return this->xheight_; }
  inline int get_capheight() { return this->capheight_; }
  inline int get_bpp() { return this->bpp_; }

  const ConstVector<Glyph> &get_glyphs() const { return glyphs_; }

 protected:
  ConstVector<Glyph> glyphs_;
  int baseline_;
  int height_;
  int descender_;
  int linegap_;
  int xheight_;
  int capheight_;
  uint8_t bpp_;  // bits per pixel
};

}  // namespace font
}  // namespace esphome
