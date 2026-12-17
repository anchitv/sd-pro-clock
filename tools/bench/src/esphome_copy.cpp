// ESPHome code the clock's text path runs, copied for the bench.
// Sources (ESPHome 2026.11.x as built for this project):
//   .esphome/build/sd-pro-clock/src/esphome/components/font/font.cpp
//       Font::Font, Font::find_glyph, Font::measure, Font::print (lines ~198-259)
//   .esphome/build/sd-pro-clock/src/esphome/components/display/display.cpp
//       Display::fill/clear/horizontal_line/vertical_line/rectangle/filled_rectangle,
//       Display::print (all overloads), Display::get_text_bounds
//   .esphome/build/sd-pro-clock/src/esphome/components/unicode/unicode.cpp
//       extract_unicode_codepoint
// Kept in its own translation unit, like display.cpp/font.cpp in the firmware
// (no LTO there), so the page lambdas cannot inline any of it.
// Only change: ESP_LOGW for a missing glyph counts into bench_missing_glyphs.
#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "esphome/components/display/display.h"
#include "esphome/components/font/font.h"

extern "C" volatile uint32_t bench_missing_glyphs;
volatile uint32_t bench_missing_glyphs = 0;

namespace esphome {

inline uint8_t progmem_read_byte(const uint8_t *addr) { return *addr; }

namespace unicode {

static bool read_continuation(const uint8_t *&current, uint8_t count, uint32_t &code_point) {
  for (uint8_t i = 0; i < count; i++) {
    const uint8_t c = *current;
    if ((c & 0xC0) != 0x80) {
      return false;
    }
    current++;
    code_point = (code_point << 6) | (c & 0x3F);
  }
  return true;
}

uint32_t extract_unicode_codepoint(const char *utf8_str, size_t *length) {
  const auto *start = reinterpret_cast<const uint8_t *>(utf8_str);
  const uint8_t *current = start;
  const uint8_t c1 = *current++;
  uint8_t count;
  uint32_t code_point;
  uint32_t lowest;
  if (c1 == 0) {
    *length = 0;
    return 0;
  }
  if (c1 < 0x80) {
    count = 0;
    code_point = c1;
    lowest = 0;
  } else if ((c1 & 0xE0) == 0xC0) {
    count = 1;
    code_point = c1 & 0x1F;
    lowest = 0x80;
  } else if ((c1 & 0xF0) == 0xE0) {
    count = 2;
    code_point = c1 & 0x0F;
    lowest = 0x800;
  } else if ((c1 & 0xF8) == 0xF0) {
    count = 3;
    code_point = c1 & 0x07;
    lowest = 0x10000;
  } else {
    *length = 0;
    return 0;
  }
  if (!read_continuation(current, count, code_point) || code_point < lowest || code_point > 0x10FFFF ||
      (code_point >= 0xD800 && code_point <= 0xDFFF)) {
    *length = 0;
    return 0;
  }
  *length = current - start;
  return code_point;
}

}  // namespace unicode

/* ---------------- display.cpp ---------------- */
namespace display {

void Display::fill(Color color) { this->filled_rectangle(0, 0, this->get_width(), this->get_height(), color); }
void Display::clear() { this->fill(COLOR_OFF); }

void Display::horizontal_line(int x, int y, int width, Color color) {
  for (int i = x; i < x + width; i++)
    this->draw_pixel_at(i, y, color);
}

void Display::vertical_line(int x, int y, int height, Color color) {
  for (int i = y; i < y + height; i++)
    this->draw_pixel_at(x, i, color);
}

void Display::rectangle(int x1, int y1, int width, int height, Color color) {
  this->horizontal_line(x1, y1, width, color);
  this->horizontal_line(x1, y1 + height - 1, width, color);
  this->vertical_line(x1, y1, height, color);
  this->vertical_line(x1 + width - 1, y1, height, color);
}

void Display::filled_rectangle(int x1, int y1, int width, int height, Color color) {
  for (int i = y1; i < y1 + height; i++) {
    this->horizontal_line(x1, i, width, color);
  }
}

// The bench display only receives native RGB565 big-endian rows (the
// MipiSpiBuffer fast path); the per-pixel fallback is never expected.
void Display::draw_pixels_internal(int, int, int, int, const uint8_t *, ColorBitness, bool, int, int, int) {
  __builtin_trap();
}

void Display::print(int x, int y, BaseFont *font, Color color, TextAlign align, const char *text, Color background) {
  int x_start, y_start;
  int width, height;
  this->get_text_bounds(x, y, text, font, align, &x_start, &y_start, &width, &height);
  font->print(x_start, y_start, this, color, text, background);
}

void Display::get_text_bounds(int x, int y, const char *text, BaseFont *font, TextAlign align, int *x1, int *y1,
                              int *width, int *height) {
  int x_offset, baseline;
  font->measure(text, width, &x_offset, &baseline, height);

  auto x_align = TextAlign(int(align) & 0x18);
  auto y_align = TextAlign(int(align) & 0x07);

  switch (x_align) {
    case TextAlign::RIGHT:
      *x1 = x - *width - x_offset;
      break;
    case TextAlign::CENTER_HORIZONTAL:
      *x1 = x - (*width + x_offset) / 2;
      break;
    case TextAlign::LEFT:
    default:
      *x1 = x;
      break;
  }

  switch (y_align) {
    case TextAlign::BOTTOM:
      *y1 = y - *height;
      break;
    case TextAlign::BASELINE:
      *y1 = y - baseline;
      break;
    case TextAlign::CENTER_VERTICAL:
      *y1 = y - (*height) / 2;
      break;
    case TextAlign::TOP:
    default:
      *y1 = y;
      break;
  }
}

void Display::print(int x, int y, BaseFont *font, Color color, const char *text, Color background) {
  this->print(x, y, font, color, TextAlign::TOP_LEFT, text, background);
}

void Display::print(int x, int y, BaseFont *font, TextAlign align, const char *text) {
  this->print(x, y, font, COLOR_ON, align, text);
}

void Display::print(int x, int y, BaseFont *font, const char *text) {
  this->print(x, y, font, COLOR_ON, TextAlign::TOP_LEFT, text);
}

}  // namespace display

/* ---------------- font.cpp ---------------- */
namespace font {

Font::Font(const Glyph *data, int data_nr, int baseline, int height, int descender, int xheight, int capheight,
           uint8_t bpp)
    : glyphs_(ConstVector(data, data_nr)),
      baseline_(baseline),
      height_(height),
      descender_(descender),
      linegap_(height - baseline - descender),
      xheight_(xheight),
      capheight_(capheight),
      bpp_(bpp) {}

const Glyph *Font::find_glyph(uint32_t codepoint) const {
  int lo = 0;
  int hi = this->glyphs_.size() - 1;
  while (lo != hi) {
    int mid = (lo + hi + 1) / 2;
    if (this->glyphs_[mid].is_less_or_equal(codepoint)) {
      lo = mid;
    } else {
      hi = mid - 1;
    }
  }
  auto *result = &this->glyphs_[lo];
  if (result->code_point == codepoint)
    return result;
  return nullptr;
}

void Font::measure(const char *str, int *width, int *x_offset, int *baseline, int *height) {
  *baseline = this->baseline_;
  *height = this->height_;
  int min_x = 0;
  bool has_char = false;
  int x = 0;
  for (;;) {
    size_t length;
    auto code_point = unicode::extract_unicode_codepoint(str, &length);
    if (length == 0)
      break;
    str += length;
    auto *glyph = this->find_glyph(code_point);
    if (glyph == nullptr) {
      if (!this->glyphs_.empty())
        x += this->glyphs_[0].advance;
      continue;
    }

    if (!has_char) {
      min_x = glyph->offset_x;
    } else {
      min_x = std::min(min_x, x + glyph->offset_x);
    }
    x += glyph->advance;

    has_char = true;
  }
  *x_offset = min_x;
  *width = x - min_x;
}

void Font::print(int x_start, int y_start, display::Display *display, Color color, const char *text, Color background) {
  int x_at = x_start;
  for (;;) {
    size_t length;
    auto code_point = unicode::extract_unicode_codepoint(text, &length);
    if (length == 0)
      break;
    text += length;
    auto *glyph = this->find_glyph(code_point);
    if (glyph == nullptr) {
      // Unknown char, skip
      bench_missing_glyphs = bench_missing_glyphs + 1;  // firmware: ESP_LOGW(TAG, "Codepoint ... not found")
      if (!this->glyphs_.empty()) {
        int glyph_width = this->glyphs_[0].advance;
        display->rectangle(x_at, y_start, glyph_width, this->height_, color);
        x_at += glyph_width;
      }
      continue;
    }

    const uint8_t *data = glyph->data;
    const int max_x = x_at + glyph->offset_x + glyph->width;
    const int max_y = y_start + glyph->offset_y + glyph->height;

    uint8_t bitmask = 0;
    uint8_t pixel_data = 0;
    uint8_t bpp_max = (1 << this->bpp_) - 1;
    auto diff_r = (float) color.r - (float) background.r;
    auto diff_g = (float) color.g - (float) background.g;
    auto diff_b = (float) color.b - (float) background.b;
    auto diff_w = (float) color.w - (float) background.w;
    auto b_r = (float) background.r;
    auto b_g = (float) background.g;
    auto b_b = (float) background.b;
    auto b_w = (float) background.w;
    for (int glyph_y = y_start + glyph->offset_y; glyph_y != max_y; glyph_y++) {
      for (int glyph_x = x_at + glyph->offset_x; glyph_x != max_x; glyph_x++) {
        uint8_t pixel = 0;
        for (uint8_t bit_num = 0; bit_num != this->bpp_; bit_num++) {
          if (bitmask == 0) {
            pixel_data = progmem_read_byte(data++);
            bitmask = 0x80;
          }
          pixel <<= 1;
          if ((pixel_data & bitmask) != 0)
            pixel |= 1;
          bitmask >>= 1;
        }
        if (pixel == bpp_max) {
          display->draw_pixel_at(glyph_x, glyph_y, color);
        } else if (pixel != 0) {
          auto on = (float) pixel / (float) bpp_max;
          auto blended = Color((uint8_t) (diff_r * on + b_r), (uint8_t) (diff_g * on + b_g),
                               (uint8_t) (diff_b * on + b_b), (uint8_t) (diff_w * on + b_w));
          display->draw_pixel_at(glyph_x, glyph_y, blended);
        }
      }
    }
    x_at += glyph->advance;
  }
}

}  // namespace font
}  // namespace esphome
