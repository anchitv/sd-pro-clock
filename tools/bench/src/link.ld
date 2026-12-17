/* Bare-metal layout for the bench ELF (run by emu.py under unicorn).
   Code and constant tables at the ESP32-C2 flash-cache address, data in a
   RAM window like the chip's SRAM. libgcc (soft-float) and newlib libc
   (printf, mem*, str*) go to a separate "ROM" window at 0x40000000, out of
   jal range of the flash code: on the ESP32-C2 these come from the mask ROM
   (esp32c2.rom.libgcc.ld / rom.newlib.ld; memcpy from IRAM), so the firmware
   calls them with auipc+jalr - one instruction more per call than a jal. The emulator maps both regions zeroed and
   loads the PT_LOAD segments as they are, so there is no copy/clear in crt0. */
ENTRY(_start)
MEMORY {
  ROM   (rx)  : ORIGIN = 0x40000000, LENGTH = 1M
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
