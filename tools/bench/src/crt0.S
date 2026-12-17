/* Bench entry: set gp/sp, run the static constructors, call main, stop. */
  .section .text._start, "ax"
  .globl _start
_start:
  .option push
  .option norelax
  la gp, __global_pointer$
  .option pop
  la sp, __stack_top
  la s0, __init_array_start
  la s1, __init_array_end
1:
  bgeu s0, s1, 2f
  lw t0, 0(s0)
  jalr t0
  addi s0, s0, 4
  j 1b
2:
  call main
  call bench_done
3:
  ebreak
  j 3b
