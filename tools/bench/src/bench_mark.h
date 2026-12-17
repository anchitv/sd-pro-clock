// Phase marker: one store to an address the emulator watches (emu.py
// snapshots the running instruction count on every write). 2-3 instructions.
#pragma once
#include <cstdint>
#define BENCH_MARK_ADDR 0x60000000u
static inline __attribute__((always_inline)) void bench_mark(uint32_t id) {
  *(volatile uint32_t *)BENCH_MARK_ADDR = id;
}
