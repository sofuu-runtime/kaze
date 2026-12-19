/* linker.ld -- RP2040 (2 MiB XIP flash, 264 KiB SRAM).
 *
 * The 256-byte stage2 boot block is at flash offset 0; the boot ROM vectors
 * into the program's table at 0x10000100, so .boot2 must be exactly 256 bytes
 * and .isr_vector must follow immediately. .data lives in flash and is copied
 * to SRAM by Reset_Handler. A 32 KiB stack is reserved at the top of SRAM.
 */
MEMORY {
    FLASH (rx) : ORIGIN = 0x10000000, LENGTH = 2048K
    RAM  (rwx) : ORIGIN = 0x20000000, LENGTH = 264K
}
ENTRY(Reset_Handler)
SECTIONS {
    .boot2 : {
        KEEP(*(.boot2))
        . = ALIGN(4);
    } > FLASH
    ASSERT(. == ORIGIN(FLASH) + 0x100, "RP2040 .boot2 must be exactly 256 bytes")

    .isr_vector : {
        KEEP(*(.isr_vector))
        . = ALIGN(4);
    } > FLASH

    .text : {
        . = ALIGN(4);
        *(.text*)
        *(.rodata*)
        KEEP(*(.init))
        KEEP(*(.fini))
        . = ALIGN(4);
        _etext = .;
    } > FLASH

    .ARM.exidx : { *(.ARM.exidx*) } > FLASH

    .data : {
        . = ALIGN(4);
        __data_start = .;
        *(.data*)
        . = ALIGN(4);
        __data_end = .;
    } > RAM AT > FLASH
    __data_load_start = LOADADDR(.data);

    .bss (NOLOAD) : {
        . = ALIGN(4);
        __bss_start = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(4);
        __bss_end = .;
    } > RAM

    .stack (NOLOAD) : {
        . = ALIGN(8);
        . = . + 32768;
        __stack_top = .;
    } > RAM
}
