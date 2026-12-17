/* Bare-metal layout for the bench ELF (run by emu.py under unicorn).
   Code and constant tables at the ESP32-C2 flash-cache address, data in a
   RAM window like the chip's SRAM (but 1 MB, not 272 KB: run.sh warns when
   .data + .bss outgrow the chip).
   Soft-float and libgcc: like the firmware (CONFIG_COMPILER_FLOAT_LIB_FROM_RVFPLIB=y),
   run.sh links ESP-IDF's esp32c2.rom.rvfp.ld, which points __addsf3, __mulsf3,
   ..., __divdi3, ... at the mask ROM's jump table (0x40000a18 ...); emu.py maps
   the ROM code from the esp-rom-elfs image at 0x40000000, so those calls run
   the real ROM RVfplib/libgcc code.
   The rest of libgcc and newlib libc (printf, mem*, str*) go to the "ROM"
   window at 0x40090000 (above the ROM image), out of jal range of the flash
   code: on the ESP32-C2 the firmware takes most of these from the mask ROM
   (esp32c2.rom.libc.ld / rom.newlib-nano.ld; memcpy from IRAM) and calls them
   with auipc+jalr - one instruction more per call than a jal. These are the
   toolchain's newlib-nano builds, not the ROM's, so their instruction counts
   are close but not identical. The emulator maps both regions zeroed and
   loads the PT_LOAD segments as they are, so there is no copy/clear in crt0. */
ENTRY(_start)
MEMORY {
  ROM   (rx)  : ORIGIN = 0x40090000, LENGTH = 448K  /* 0x40000000-0x4008ffff: the mask ROM image */
  FLASH (rx)  : ORIGIN = 0x42000000, LENGTH = 4M
  RAM   (rwx) : ORIGIN = 0x3FC80000, LENGTH = 1M
}
SECTIONS {
  .rom.text : {
    *libgcc.a:*(.text .text.*)
    *libc_nano.a:*(.text .text.*)
    *libg_nano.a:*(.text .text.*)
  } > ROM
  .text : {
    KEEP(*(.text._start))
    *(.text .text.*)
  } > FLASH
  .rodata : {
    *(.rodata .rodata.* .srodata .srodata.*)
    . = ALIGN(4);
    __init_array_start = .;
    KEEP(*(SORT(.init_array.*)))
    KEEP(*(.init_array))
    __init_array_end = .;
    *(.eh_frame*) *(.gcc_except_table*)
  } > FLASH
  .data : {
    *(.data .data.*)
    . = ALIGN(8);
    __global_pointer$ = . + 0x800;
    *(.sdata .sdata.*)
  } > RAM
  .bss (NOLOAD) : {
    *(.sbss .sbss.* .bss .bss.* COMMON)
    . = ALIGN(16);
  } > RAM
  _end = .;
  end = .;
  __heap_start = .;
  __stack_top = ORIGIN(RAM) + LENGTH(RAM);
}
