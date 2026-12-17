// Frame-cost bench driver. Built bare-metal for RV32IMC (see run.sh) and run
// under unicorn by emu.py, which writes bench_cfg before start and counts the
// instructions between the phase markers.
//
// Like the firmware's main.cpp, this one translation unit holds the clock
// headers (sky.h, icons.h, analog.h, clockface.h) and the page lambdas
// (gen_pages.inc, generated from sd-pro-clock.yaml), so the compiler sees the
// same code together. ESPHome's display/font code is in esphome_copy.cpp.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "bench_mark.h"
#include "esphome/components/display/display.h"
#include "esphome/components/font/font.h"

// PERF-DIAG hooks in the yaml lambdas (perf.h): no-op stubs.
namespace perf {
inline int64_t now_us() { return 0; }
inline uint32_t f_rows{0}, f_text{0}, f_lambda{0};
struct Scope {
  explicit Scope(uint32_t &) {}
};
}  // namespace perf

#include "sky.h"
#include "icons.h"
#include "analog.h"
#include "clockface.h"

#include "bench_display.h"

using namespace esphome;
using namespace esphome::display;

// ESPHome sensors the lambdas read (has_state() + state).
struct BenchSensor {
  float state{NAN};
  bool has_state_{false};
  bool has_state() const { return this->has_state_; }
};
struct BenchTextSensor {
  std::string state;
  bool has_state_{false};
  bool has_state() const { return this->has_state_; }
};
static BenchSensor w_humidity_obj;
static BenchSensor *const w_humidity = &w_humidity_obj;
static BenchTextSensor w_cond_obj;
static BenchTextSensor *const w_cond = &w_cond_obj;

#include "gen_fonts.inc"
#include "gen_pages.inc"

// Phase markers (bench_display.h has CLEAR/ROWS/TEXT/OTHER = 2..5).
enum : uint32_t { MARK_BEGIN = 1, MARK_FRAME = 0x10, MARK_FRAME_END = 0x11, MARK_MEASURE = 0x100, MARK_DONE = 0x1FF };

// Written by emu.py before the run (layout mirrored in emu.py CFG_FIELDS).
struct BenchCfg {
  int32_t page;         // 0 digital, 1 analog, 2 weather (= look.render_as)
  int32_t bg;           // look.bg
  int32_t cond;         // look.cond (-1 = none)
  int32_t wlayout;      // look.wlayout
  int32_t design;       // look.design
  int32_t around;       // look.around
  int32_t has_weather;  // look.has_weather
  int32_t warmup;       // frames rendered before measuring (not counted)
  int32_t frames;       // measured frames
  int32_t strip_mask;   // strips drawn in measured frames (bit k = strip k)
  float el;             // look.el
  float temp;           // look.temp
};
extern "C" {
__attribute__((used)) volatile BenchCfg bench_cfg = {0, 0, 2, 0, 0, 0, 1, 2, 1, 0xF, 30.0f, 23.4f};
__attribute__((used)) uint16_t bench_strip_buf[240 * 60];
__attribute__((noipa)) void bench_measure_begin() { bench_mark(MARK_MEASURE); }
__attribute__((noipa)) void bench_done() { bench_mark(MARK_DONE); }
}

static bench::ClockDisplay disp;

static const char *const COND_STATE[14] = {"sunny",  "clear-night", "partlycloudy", "cloudy",          "fog",
                                           "rainy",  "pouring",     "snowy",        "snowy-rainy",     "hail",
                                           "lightning", "lightning-rainy", "windy", "exceptional"};

static void setup_look(const BenchCfg &c) {
  auto &look = clockui::look;
  look.face = c.page == 0 ? 0 : c.page == 1 ? 1 : 2;
  look.render_as = c.page;
  look.bg = c.bg;
  look.no_data_fun = 0;
  look.icon_white = false;
  look.wlayout = c.wlayout;
  look.design = c.design;
  look.around = c.around;
  look.hour12 = false;
  look.fahrenheit = false;
  look.has_weather = c.has_weather != 0;
  look.temp = c.temp;
  look.humidity = 64.0f;
  look.wind = 12.0f;
  look.cond = c.cond;
  look.el = c.el;
  look.time_valid = true;
  look.hour = 10;
  look.minute = 42;
  look.dow = 3;  // Wednesday
  look.date = 16;
  look.mon = 11;  // December
  look.frame_ms = 333;  // 3 fps (the Animation default)
  // forecast rows exactly as the HA template sends them (parsed by the real parser)
  look.ndaily = clockui::parse_fc("2026-12-16 00:00:00;sunny;27;17;;40;|"
                                  "2026-12-17 00:00:00;rainy;22;15;;80;3|"
                                  "2026-12-18 00:00:00;partlycloudy;24;16;;20;",
                                  look.daily, 3, 7);
  look.nhourly = clockui::parse_fc("2026-12-16 11:00:00;sunny;24|2026-12-16 12:00:00;partlycloudy;25|"
                                   "2026-12-16 13:00:00;cloudy;25|2026-12-16 14:00:00;rainy;23",
                                   look.hourly, 8, 3);
  w_humidity_obj.state = 64.0f;
  w_humidity_obj.has_state_ = look.has_weather;
  w_cond_obj.has_state_ = look.has_weather && c.cond >= 0 && c.cond < 14;
  if (w_cond_obj.has_state_) w_cond_obj.state = COND_STATE[c.cond];
}

static void skip_strip() { sky::next_strip(); }

int main() {
  BenchCfg c;
  std::memcpy(&c, (const void *)&bench_cfg, sizeof(c));
  disp.setup(bench_strip_buf);
  disp.set_auto_clear(true);  // main.cpp: disp->set_auto_clear(true)
  setup_look(c);
  bench::Writer w = c.page == 0 ? bench_page_digital : c.page == 1 ? bench_page_analog : bench_page_weather;
  uint32_t tms = 600000;
  for (int i = 0; i < c.warmup; i++) {
    clockui::look.tms = tms;
    clockui::begin_frame();
    disp.update(w, 0xF, skip_strip);
    tms += 125;
  }
  bench_measure_begin();
  for (int f = 0; f < c.frames; f++) {
    bench_mark(MARK_FRAME);
    clockui::look.tms = tms;
    bench_mark(MARK_BEGIN);
    clockui::begin_frame();
    disp.update(w, (unsigned)c.strip_mask, skip_strip);
    bench_mark(MARK_FRAME_END);
    tms += 125;
  }
  bench_done();
  return 0;
}
