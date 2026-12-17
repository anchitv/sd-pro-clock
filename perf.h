// PERF-DIAG: TEMPORARY performance instrumentation (remove this file, its
// esphome: includes entry and every "PERF-DIAG" line in sd-pro-clock.yaml).
//
// Measures only; changes nothing about the rendering. All output is ESP_LOGW
// with tag "perf", integers only (no float printf in this build), times in us.
//
//  - Page lambdas accumulate f_rows / f_text / f_lambda over the 4 strips.
//  - bench_tick(): a self-running bench, one frame per 100 ms tick. Runs once
//    per boot, starting at uptime >= 60 s (with valid time); it does not start
//    or advance while can_run is false (display paused, overlay, no time). Per
//    config: 2 warm-up + 6 measured frames, one "PERF cfg=..." line.
//  - Tick (RAII, top of the interval lambda) + steady_frame(): every 5 s while
//    the bench is not running, one "PERF steady ..." line.
#pragma once

#include <cstdint>
#include <cstdio>

#include "esp_timer.h"
#include "esphome/core/log.h"

#include "clockface.h"
#include "sky.h"

namespace perf {

static const char *const TAG = "perf";

inline int64_t now_us() { return esp_timer_get_time(); }
inline uint32_t now_ms() { return (uint32_t)(esp_timer_get_time() / 1000); }

// ---- per-frame accumulators (summed over the 4 strip calls) ----------------
inline uint32_t f_rows{0}, f_text{0}, f_lambda{0};

// Adds the scope's duration to acc (covers early returns in the page lambdas).
struct Scope {
  uint32_t &acc;
  int64_t t0;
  explicit Scope(uint32_t &a) : acc(a), t0(esp_timer_get_time()) {}
  ~Scope() { acc += (uint32_t)(esp_timer_get_time() - t0); }
};

// ---- steady-state window -----------------------------------------------------
inline bool bench_running{false};
inline bool bench_ran_tick{false};   // this tick's render was a bench frame
inline bool prev_tick_bench{true};   // skip the gap into the first normal tick
inline int64_t last_tick_us{0};
inline uint32_t tick_update_us{0};   // update() time inside the current tick
inline uint32_t w_start_ms{0}, w_frames{0}, w_ticks{0};
inline uint64_t w_upd_sum{0}, w_begin_sum{0}, w_work_sum{0};
inline uint32_t w_upd_max{0}, w_tick_max{0}, w_gap_max_ms{0};

inline void window_reset(uint32_t ms) {
  w_start_ms = ms;
  w_frames = w_ticks = 0;
  w_upd_sum = w_begin_sum = w_work_sum = 0;
  w_upd_max = w_tick_max = w_gap_max_ms = 0;
}

// Normal render path: begin_frame and update() durations of one drawn frame.
inline void steady_frame(int64_t begin_us, int64_t update_us) {
  w_frames++;
  w_begin_sum += (uint64_t)begin_us;
  w_upd_sum += (uint64_t)update_us;
  if ((uint32_t)update_us > w_upd_max) w_upd_max = (uint32_t)update_us;
  tick_update_us += (uint32_t)update_us;
}

// One per interval invocation (declared first in the lambda, destroyed last).
struct Tick {
  int64_t t0;
  uint32_t gap_ms{0};
  Tick() : t0(esp_timer_get_time()) {
    if (last_tick_us != 0) gap_ms = (uint32_t)((t0 - last_tick_us) / 1000);
    last_tick_us = t0;
    tick_update_us = 0;
    bench_ran_tick = false;
  }
  ~Tick() {
    const int64_t t1 = esp_timer_get_time();
    const uint32_t ms = (uint32_t)(t1 / 1000);
    if (bench_running || bench_ran_tick) {
      window_reset(ms);
      prev_tick_bench = true;
      return;
    }
    const uint32_t tick_us = (uint32_t)(t1 - t0);
    const uint32_t work = tick_us > tick_update_us ? tick_us - tick_update_us : 0;
    w_ticks++;
    w_work_sum += work;
    if (work > w_tick_max) w_tick_max = work;
    if (!prev_tick_bench && gap_ms > w_gap_max_ms) w_gap_max_ms = gap_ms;
    prev_tick_bench = false;
    const uint32_t el = ms - w_start_ms;
    if (el >= 5000) {
      const auto &lk = clockui::look;
      ESP_LOGW(TAG,
               "PERF steady frames=%u fps_x10=%u avg_update=%u max_update=%u avg_tick_work=%u "
               "max_tick=%u max_tick_gap=%u face=%d bg=%d design=%d avg_begin=%u",
               (unsigned)w_frames, (unsigned)(w_frames * 10000u / el),
               (unsigned)(w_frames ? w_upd_sum / w_frames : 0), (unsigned)w_upd_max,
               (unsigned)(w_ticks ? w_work_sum / w_ticks : 0), (unsigned)w_tick_max,
               (unsigned)w_gap_max_ms, lk.render_as, lk.bg, lk.design,
               (unsigned)(w_frames ? w_begin_sum / w_frames : 0));
      window_reset(ms);
    }
  }
};

// ---- bench -------------------------------------------------------------------
constexpr int WARM = 2, MEAS = 6;
constexpr uint32_t BENCH_FRAME_MS = 125;
constexpr int NIGHT_CONDS[5] = {0, 2, 5, 7, 10};

struct Cfg {
  int ra;      // render_as: 0 digital, 1 analog, 2 weather
  int bg;      // digital/weather background (0 = weather sky)
  int cond;    // forced condition, -2 = the current one
  bool night;  // el = -20
  int wl, design;
};

constexpr int N_DAY = 14, N_NIGHT = 5, N_FUN = 8, N_WX = 3, N_ANA = 6;
constexpr int N_CFG = N_DAY + N_NIGHT + N_FUN + N_WX + N_ANA;

inline Cfg cfg_at(int i, char *name, size_t n) {
  Cfg c{0, 0, -2, false, 0, 0};
  if (i < N_DAY) {
    c.cond = i;
    snprintf(name, n, "dig_c%d", i);
    return c;
  }
  i -= N_DAY;
  if (i < N_NIGHT) {
    c.cond = NIGHT_CONDS[i];
    c.night = true;
    snprintf(name, n, "dig_night_c%d", c.cond);
    return c;
  }
  i -= N_NIGHT;
  if (i < N_FUN) {
    c.bg = i + 1;
    snprintf(name, n, "dig_bg%d", c.bg);
    return c;
  }
  i -= N_FUN;
  if (i < N_WX) {
    c.ra = 2;
    c.wl = i;
    snprintf(name, n, "wx_layout%d", i);
    return c;
  }
  i -= N_WX;
  c.ra = 1;
  c.design = i;
  snprintf(name, n, "ana_design%d", i);
  return c;
}

inline uint32_t b_next_start_ms{60000};
inline bool b_done{false};  // the bench has run (once per boot)
inline int b_idx{0}, b_fr{0}, b_cur_ra{-1};
inline uint32_t b_tms{0};
inline uint64_t b_begin{0}, b_rows{0}, b_text{0}, b_lambda{0}, b_update{0};
inline uint32_t b_max_update{0};

// Call once per tick after the look refill. Returns true when this tick's
// render was a bench frame (the caller then skips its normal render path and
// forces a page re-show). can_run = false pauses the bench (state kept).
// show(ra) must show the page for render_as ra; update() = id(disp).update().
template <class Show, class Update> inline bool bench_tick(bool can_run, Show show, Update update) {
  auto &look = clockui::look;
  const uint32_t ms = now_ms();
  if (!bench_running) {
    if (b_done || !can_run || (int32_t)(ms - b_next_start_ms) < 0) return false;
    bench_running = true;
    b_idx = b_fr = 0;
    b_cur_ra = -1;
    b_tms = look.tms;
    b_begin = b_rows = b_text = b_lambda = b_update = 0;
    b_max_update = 0;
    ESP_LOGW(TAG, "PERF bench start (%d configs, %d+%d frames each, frame_ms=%u)", N_CFG, WARM, MEAS,
             (unsigned)BENCH_FRAME_MS);
  }
  if (!can_run) {
    b_cur_ra = -1;  // the normal path will re-show its own page meanwhile
    return false;
  }

  char name[24];
  const Cfg c = cfg_at(b_idx, name, sizeof(name));
  static clockui::Look saved;
  saved = look;
  // override for this config (other user fields stay as they are)
  look.render_as = c.ra;
  look.has_weather = true;
  look.frame_ms = BENCH_FRAME_MS;
  look.tms = b_tms;
  if (c.cond >= 0)
    look.cond = c.cond;
  else if (look.cond < 0)
    look.cond = sky::COND_CLOUDY;  // no condition on the device: measure with one
  if (c.night) look.el = -20;
  if (c.ra == 0 || c.ra == 2) look.bg = c.bg;
  if (c.ra == 2) look.wlayout = c.wl;
  if (c.ra == 1) {
    look.design = c.design;
    look.around = 0;
  }
  if (c.ra != b_cur_ra) {
    show(c.ra);
    b_cur_ra = c.ra;
  }

  f_rows = f_text = f_lambda = 0;
  const int64_t t0 = now_us();
  clockui::begin_frame();
  const int64_t t1 = now_us();
  update();
  const int64_t t2 = now_us();
  look = saved;  // the web snapshot code later in the tick sees the real values
  b_tms += BENCH_FRAME_MS;
  bench_ran_tick = true;

  if (b_fr >= WARM) {
    const uint32_t upd = (uint32_t)(t2 - t1);
    b_begin += (uint64_t)(t1 - t0);
    b_update += upd;
    b_rows += f_rows;
    b_text += f_text;
    b_lambda += f_lambda;
    if (upd > b_max_update) b_max_update = upd;
  }
  if (++b_fr == WARM + MEAS) {
    const int a_begin = (int)(b_begin / MEAS), a_upd = (int)(b_update / MEAS);
    const int a_lam = (int)(b_lambda / MEAS);
    ESP_LOGW(TAG,
             "PERF cfg=%s begin=%d rows=%d text=%d lambda=%d spi=%d update=%d max_update=%d total=%d",
             name, a_begin, (int)(b_rows / MEAS), (int)(b_text / MEAS), a_lam, a_upd - a_lam, a_upd,
             (int)b_max_update, a_begin + a_upd);
    b_begin = b_rows = b_text = b_lambda = b_update = 0;
    b_max_update = 0;
    b_fr = 0;
    if (++b_idx == N_CFG) {
      bench_running = false;
      b_done = true;
      ESP_LOGW(TAG, "PERF bench done (once per boot)");
    }
  }
  return true;
}

}  // namespace perf
