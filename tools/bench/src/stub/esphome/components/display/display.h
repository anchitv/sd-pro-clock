// Bench stand-in for ESPHome's esphome/components/display/display.h (ESPHome
// 2026.11.x, copied from .esphome/build/sd-pro-clock/src/esphome/...).
// Only what the clock's headers and page lambdas use. The parts that cost
// instructions per frame are kept identical in shape to the originals:
//  - print(..., TextAlign, ..., background) and get_text_bounds() are out of
//    line (esphome_copy.cpp) and reach the font through the BaseFont vtable;
//  - draw_pixel_at() is virtual and called once per glyph pixel by Font::print;
//  - draw_pixels_at() is the inline forwarder to the virtual
//    draw_pixels_internal(), which the MipiSpiBuffer copy overrides
//    (bench_display.h).
#pragma once

#include <cstdint>
#include <vector>

namespace esphome {

// esphome/core/color.h (the members the clock uses)
struct Color {
  union {
    struct {
      union {
        uint8_t r;
        uint8_t red;
      };
      union {
        uint8_t g;
        uint8_t green;
      };
      union {
        uint8_t b;
        uint8_t blue;
      };
      union {
        uint8_t w;
        uint8_t white;
      };
    };
    uint8_t raw[4];
    uint32_t raw_32;
  };
  inline constexpr Color() __attribute__((always_inline)) : raw_32(0) {}
  inline constexpr Color(uint8_t red, uint8_t green, uint8_t blue) __attribute__((always_inline))
      : r(red), g(green), b(blue), w(0) {}
  inline constexpr Color(uint8_t red, uint8_t green, uint8_t blue, uint8_t white) __attribute__((always_inline))
      : r(red), g(green), b(blue), w(white) {}
};

namespace display {

class Display;

enum ColorOrder : uint8_t { COLOR_ORDER_RGB = 0, COLOR_ORDER_BGR = 1, COLOR_ORDER_GRB = 2 };
enum ColorBitness : uint8_t { COLOR_BITNESS_888 = 0, COLOR_BITNESS_565 = 1, COLOR_BITNESS_332 = 2 };

inline constexpr Color COLOR_OFF(0, 0, 0, 0);
inline constexpr Color COLOR_ON(255, 255, 255, 255);

enum class TextAlign {
  TOP = 0x00,
  CENTER_VERTICAL = 0x01,
  BASELINE = 0x02,
  BOTTOM = 0x04,

  LEFT = 0x00,
  CENTER_HORIZONTAL = 0x08,
  RIGHT = 0x10,

  TOP_LEFT = TOP | LEFT,
  TOP_CENTER = TOP | CENTER_HORIZONTAL,
  TOP_RIGHT = TOP | RIGHT,

  CENTER_LEFT = CENTER_VERTICAL | LEFT,
  CENTER = CENTER_VERTICAL | CENTER_HORIZONTAL,
  CENTER_RIGHT = CENTER_VERTICAL | RIGHT,

  BASELINE_LEFT = BASELINE | LEFT,
  BASELINE_CENTER = BASELINE | CENTER_HORIZONTAL,
  BASELINE_RIGHT = BASELINE | RIGHT,

  BOTTOM_LEFT = BOTTOM | LEFT,
  BOTTOM_CENTER = BOTTOM | CENTER_HORIZONTAL,
  BOTTOM_RIGHT = BOTTOM | RIGHT,
};

// components/display/rect.h (the inline inside() used by is_point_clipped)
class Rect {
 public:
  int16_t x{32767}, y{32767}, w{32767}, h{32767};
  bool is_set() const { return (this->h != 32767) && (this->w != 32767); }
  int16_t x2() const { return this->x + this->w; }
  int16_t y2() const { return this->y + this->h; }
  bool __attribute__((always_inline)) inside(int16_t test_x, int16_t test_y, bool absolute = true) const {
    if (!this->is_set()) return true;
    if (absolute) return test_x >= this->x && test_x < this->x2() && test_y >= this->y && test_y < this->y2();
    return test_x >= 0 && test_x < this->w && test_y >= 0 && test_y < this->h;
  }
};

class BaseFont {
 public:
  virtual void print(int x, int y, Display *display, Color color, const char *text, Color background) = 0;
  virtual void measure(const char *str, int *width, int *x_offset, int *baseline, int *height) = 0;
};

class Display {
 public:
  virtual void fill(Color color);
  virtual void clear();
  virtual int get_width() { return this->get_width_internal(); }
  virtual int get_height() { return this->get_height_internal(); }

  inline void draw_pixel_at(int x, int y) { this->draw_pixel_at(x, y, COLOR_ON); }
  virtual void draw_pixel_at(int x, int y, Color color) = 0;

  void draw_pixels_at(int x_start, int y_start, int w, int h, const uint8_t *ptr, ColorBitness bitness, bool big_endian,
                      int x_offset, int y_offset, int x_pad) {
    this->draw_pixels_internal(x_start, y_start, w, h, ptr, bitness, big_endian, x_offset, y_offset, x_pad);
  }
  void draw_pixels_at(int x_start, int y_start, int w, int h, const uint8_t *ptr, ColorBitness bitness,
                      bool big_endian) {
    this->draw_pixels_internal(x_start, y_start, w, h, ptr, bitness, big_endian, 0, 0, 0);
  }

  void horizontal_line(int x, int y, int width, Color color = COLOR_ON);
  void vertical_line(int x, int y, int height, Color color = COLOR_ON);
  void rectangle(int x1, int y1, int width, int height, Color color = COLOR_ON);
  void filled_rectangle(int x1, int y1, int width, int height, Color color = COLOR_ON);

  void print(int x, int y, BaseFont *font, Color color, TextAlign align, const char *text,
             Color background = COLOR_OFF);
  void print(int x, int y, BaseFont *font, Color color, const char *text, Color background = COLOR_OFF);
  void print(int x, int y, BaseFont *font, TextAlign align, const char *text);
  void print(int x, int y, BaseFont *font, const char *text);

  void get_text_bounds(int x, int y, const char *text, BaseFont *font, TextAlign align, int *x1, int *y1, int *width,
                       int *height);

  void set_auto_clear(bool auto_clear_enabled) { this->auto_clear_enabled_ = auto_clear_enabled; }
  bool is_clipping() const { return !this->clipping_rectangle_.empty(); }
  bool __attribute__((always_inline)) is_point_clipped(int x, int y) const {
    return this->is_clipping() && !this->clipping_rectangle_.back().inside(x, y);
  }

 protected:
  virtual void draw_pixels_internal(int x_start, int y_start, int w, int h, const uint8_t *ptr, ColorBitness bitness,
                                    bool big_endian, int x_offset, int y_offset, int x_pad);
  virtual int get_height_internal() = 0;
  virtual int get_width_internal() = 0;

  std::vector<Rect> clipping_rectangle_;
  bool auto_clear_enabled_{true};
};

}  // namespace display
}  // namespace esphome
