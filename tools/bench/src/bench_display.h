// The display the page lambdas draw into: a copy of ESPHome's
// mipi_spi::MipiSpiBuffer (components/mipi_spi/mipi_spi.h, ~lines 519-735)
// with the clock's template arguments
//   MipiSpiBuffer<uint16_t, PIXEL_MODE_16, true /*big endian*/, PIXEL_MODE_16, BUS_TYPE_SINGLE,
//                 240, 240, 0, 0, 0, 80, 8, true /*HW rotation*/, 4 /*fraction*/, 1 /*rounding*/>
// (from .esphome/build/sd-pro-clock/src/main.cpp). Kept per-frame work:
// update()'s strip loop (auto-clear fill + page writer + watermark reset),
// draw_pixel_at() (per glyph pixel, including the two virtual
// get_width_internal() -> get_width() calls the firmware makes) and the
// native-block memcpy path of draw_pixels_internal().
// Dropped: the SPI transfer (write_to_display_), ~23 ms per frame on the device.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "esphome/components/display/display.h"

#include "bench_mark.h"

namespace bench {

enum DisplayRotation { DISPLAY_ROTATION_0_DEGREES = 0, DISPLAY_ROTATION_90_DEGREES = 90,
                       DISPLAY_ROTATION_180_DEGREES = 180, DISPLAY_ROTATION_270_DEGREES = 270 };
constexpr bool rotation_swaps_axes(DisplayRotation rotation) {
  return rotation == DISPLAY_ROTATION_90_DEGREES || rotation == DISPLAY_ROTATION_270_DEGREES;
}

using Writer = void (*)(esphome::display::Display &);

// Phase markers written by the strip loop (the page lambdas add their own).
enum Mark : uint32_t { MARK_CLEAR = 2, MARK_ROWS = 3, MARK_TEXT = 4, MARK_OTHER = 5 };

template<typename BUFFERTYPE, bool IS_BIG_ENDIAN, uint16_t WIDTH, uint16_t HEIGHT, bool HAS_HARDWARE_ROTATION,
         int FRACTION, unsigned ROUNDING>
class MipiSpiBuffer : public esphome::display::Display {
 public:
  static constexpr size_t round_buffer(size_t size) { return (size + ROUNDING - 1) / ROUNDING * ROUNDING; }

  void setup(BUFFERTYPE *buffer) { this->buffer_ = buffer; }

  int get_width() override { return rotation_swaps_axes(this->rotation_) ? HEIGHT : WIDTH; }
  int get_height() override { return rotation_swaps_axes(this->rotation_) ? WIDTH : HEIGHT; }

  // MipiSpiBuffer::update() minus the SPI write. strip_mask: bit k set = draw
  // strip k; a skipped strip only advances the sky strip counter (each page
  // lambda calls sky::next_strip() once), via skip().
  void update(Writer writer, unsigned strip_mask, void (*skip)()) {
    if (this->is_failed()) {
      return;
    }
    auto increment = (this->get_height_internal() / FRACTION / ROUNDING) * ROUNDING;
    unsigned k = 0;
    for (this->start_line_ = 0; this->start_line_ < this->get_height_internal();
         this->start_line_ = this->end_line_, k++) {
      this->end_line_ = std::min<int>(this->start_line_ + increment, this->get_height_internal());
      if (!(strip_mask & (1u << k))) {
        skip();
        continue;
      }
      bench_mark(MARK_CLEAR);
      if (this->auto_clear_enabled_) {
        this->clear();
      }
      this->updating_ = true;
      bench_mark(MARK_ROWS);
      writer(*this);
      this->updating_ = false;
      bench_mark(MARK_OTHER);
      if (this->x_low_ > this->x_high_ || this->y_low_ > this->y_high_)
        return;
      this->x_low_ = this->x_low_ / ROUNDING * ROUNDING;
      this->y_low_ = this->y_low_ / ROUNDING * ROUNDING;
      this->x_high_ = round_buffer(this->x_high_ + 1) - 1;
      this->y_high_ = std::min<int>(round_buffer(this->y_high_ + 1) - 1, this->end_line_ - 1);
      // (firmware: write_to_display_(...) here — SPI, not measured)
      this->x_low_ = this->get_width_internal();
      this->y_low_ = this->get_height_internal();
      this->x_high_ = 0;
      this->y_high_ = 0;
    }
  }

  void draw_pixel_at(int x, int y, esphome::Color color) override {
    if (this->is_point_clipped(x, y))
      return;
    if constexpr (not HAS_HARDWARE_ROTATION) {
      if (this->rotation_ == DISPLAY_ROTATION_180_DEGREES) {
        x = WIDTH - x - 1;
        y = HEIGHT - y - 1;
      } else if (this->rotation_ == DISPLAY_ROTATION_90_DEGREES) {
        auto tmp = x;
        x = WIDTH - y - 1;
        y = tmp;
      } else if (this->rotation_ == DISPLAY_ROTATION_270_DEGREES) {
        auto tmp = y;
        y = HEIGHT - x - 1;
        x = tmp;
      }
    }
    if (x < 0 || x >= this->get_width_internal() || y < this->start_line_ || y >= this->end_line_)
      return;
    this->buffer_[(y - this->start_line_) * round_buffer(this->get_width_internal()) + x] = convert_color(color);
    if (x < this->x_low_) {
      this->x_low_ = x;
    }
    if (x > this->x_high_) {
      this->x_high_ = x;
    }
    if (y < this->y_low_) {
      this->y_low_ = y;
    }
    if (y > this->y_high_) {
      this->y_high_ = y;
    }
  }

  void fill(esphome::Color color) override {
    if (this->is_clipping()) {  // firmware: get_clipping().is_set()
      esphome::display::Display::fill(color);
      return;
    }
    this->x_low_ = 0;
    this->y_low_ = this->start_line_;
    this->x_high_ = this->get_width_internal() - 1;
    this->y_high_ = this->end_line_ - 1;
    std::fill_n(this->buffer_, (this->end_line_ - this->start_line_) * round_buffer(this->get_width_internal()),
                convert_color(color));
  }

  BUFFERTYPE *buffer() { return this->buffer_; }

 protected:
  int get_width_internal() override {
    if constexpr (HAS_HARDWARE_ROTATION)
      return get_width();
    return WIDTH;
  }
  int get_height_internal() override {
    if constexpr (HAS_HARDWARE_ROTATION)
      return get_height();
    return HEIGHT;
  }
  bool is_failed() const { return (this->component_state_ & 0x07) == 0x03; }

  void draw_pixels_internal(int x_start, int y_start, int w, int h, const uint8_t *ptr,
                            esphome::display::ColorBitness bitness, bool big_endian, int x_offset, int y_offset,
                            int x_pad) override {
    if (!this->updating_) {
      __builtin_trap();  // firmware: direct SPI write outside update(); never happens here
    }
    if (this->is_failed() || w <= 0 || h <= 0)
      return;
    if (!this->is_native_block_(bitness, big_endian)) {
      esphome::display::Display::draw_pixels_internal(x_start, y_start, w, h, ptr, bitness, big_endian, x_offset,
                                                      y_offset, x_pad);
      return;
    }
    const int first_col = std::max(0, -x_start);
    const int end_col = std::min(w, this->get_width_internal() - x_start);
    const int first_row = std::max<int>(0, this->start_line_ - y_start);
    const int end_row = std::min<int>(h, this->end_line_ - y_start);
    if (first_col >= end_col || first_row >= end_row)
      return;
    const size_t stride = x_offset + w + x_pad;
    const size_t buffer_stride = round_buffer(this->get_width_internal());
    for (int y = first_row; y != end_row; y++) {
      memcpy(this->buffer_ + (y_start + y - this->start_line_) * buffer_stride + x_start + first_col,
             ptr + ((y_offset + y) * stride + x_offset + first_col) * sizeof(BUFFERTYPE),
             (end_col - first_col) * sizeof(BUFFERTYPE));
    }
    this->x_low_ = std::min<int>(this->x_low_, x_start + first_col);
    this->y_low_ = std::min<int>(this->y_low_, y_start + first_row);
    this->x_high_ = std::max<int>(this->x_high_, x_start + end_col - 1);
    this->y_high_ = std::max<int>(this->y_high_, y_start + end_row - 1);
  }

  bool is_native_block_(esphome::display::ColorBitness bitness, bool big_endian) const {
    return bitness == esphome::display::COLOR_BITNESS_565 && big_endian == IS_BIG_ENDIAN &&
           (HAS_HARDWARE_ROTATION || this->rotation_ == DISPLAY_ROTATION_0_DEGREES) && !this->is_clipping();
  }

  static BUFFERTYPE convert_color(const esphome::Color &color) {
    if constexpr (IS_BIG_ENDIAN) {
      return (color.r & 0xF8) | color.g >> 5 | (color.g & 0x1C) << 11 | (color.b & 0xF8) << 5;
    } else {
      return (color.r & 0xF8) << 8 | (color.g & 0xFC) << 3 | color.b >> 3;
    }
  }

  uint8_t component_state_{0};
  DisplayRotation rotation_{DISPLAY_ROTATION_0_DEGREES};
  BUFFERTYPE *buffer_{};
  uint16_t x_low_{WIDTH};
  uint16_t y_low_{HEIGHT};
  uint16_t x_high_{0};
  uint16_t y_high_{0};
  uint16_t start_line_{0};
  uint16_t end_line_{1};
  bool updating_{false};
};

using ClockDisplay = MipiSpiBuffer<uint16_t, true, 240, 240, true, 4, 1>;

}  // namespace bench
