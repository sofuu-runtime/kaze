/* linker.ld -- STM32H743 (2 MiB internal flash, 512 KiB AXI SRAM).
 *
 * The vector table sits at the flash base 0x08000000 so the core fetches SP
 * from the first word and the reset vector from the second word out of reset.
 * .data is stored in flash and copied to RAM by Reset_Handler; .bss is cleared
 * there. The stack is a reserved 32 KiB block at the top of the used RAM, so a
 * deep call chain fails the link instead of silently corrupting .bss.
 */
MEMORY {
    FLASH (rx) : ORIGIN = 0x08000000, LENGTH = 2048K
    RAM  (rwx) : ORIGIN = 0x24000000, LENGTH = 512K
}
ENTRY(Reset_Handler)
SECTIONS {
    .isr_vector : {
        KEEP(*(.isr_vector))
        . = ALIGN(4);
    } > FLASH

    .text : {
        . = ALIGN(4);
        *(.text*)
        *(.rodata*)
        *(.glue_7)
        *(.glue_7t)
        KEEP(*(.init))
        KEEP(*(.fini))
        . = ALIGN(4);
        _etext = .;
    } > FLASH

    .ARM.extab : { *(.ARM.extab*) } > FLASH
    .ARM.exidx : { *(.ARM.exidx*) } > FLASH

    .data : {
        . = ALIGN(4);
        __data_start = .;
        *(.data*)
        *(.RamFunc*)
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
    __ram_end = ORIGIN(RAM) + LENGTH(RAM);
}
