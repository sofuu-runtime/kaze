/* startup_rp2040.S -- vector table and reset handler for RP2040 (Cortex-M0+).
 *
 * The stage2 boot block is 256 bytes at flash offset 0; the boot ROM vectors
 * through the table at 0x10000100, so the vector table starts right after
 * .boot2. Core exceptions (16) plus the RP2040's 26 peripheral interrupts are
 * all routed to Default_Handler; the Phase 14 BSP is polled, so no interrupt
 * is enabled.
 */
.syntax unified
.cpu cortex-m0plus
.thumb

.section .isr_vector, "a", %progbits
.global g_pfnVectors
g_pfnVectors:
    .word __stack_top
    .word Reset_Handler
    .word Default_Handler        /* NMI */
    .word Default_Handler        /* HardFault */
    .word 0
    .word 0
    .word 0
    .word 0
    .word 0
    .word 0
    .word 0
    .word Default_Handler        /* SVCall */
    .word 0
    .word 0
    .word Default_Handler        /* PendSV */
    .word Default_Handler        /* SysTick */
    .rept 26
    .word Default_Handler        /* RP2040 IRQ 0..25 */
    .endr

.section .text.Reset_Handler, "ax", %progbits
.global Reset_Handler
.thumb_func
.type Reset_Handler, %function
Reset_Handler:
    ldr r0, =__stack_top
    mov sp, r0

    /* Copy .data from flash to SRAM. */
    ldr r0, =__data_start
    ldr r1, =__data_load_start
    ldr r2, =__data_end
1:  cmp r0, r2
    bhs 2f
    ldr r3, [r1]
    str r3, [r0]
    adds r1, #4
    adds r0, #4
    b 1b
2:
    /* Clear .bss. */
    ldr r0, =__bss_start
    ldr r1, =__bss_end
    movs r3, #0
3:  cmp r0, r1
    bhs 4f
    str r3, [r0]
    adds r0, #4
    b 3b
4:
    bl main
5:  wfi
    b 5b
.size Reset_Handler, . - Reset_Handler

.section .text.Default_Handler, "ax", %progbits
.global Default_Handler
.thumb_func
.type Default_Handler, %function
Default_Handler:
    b Default_Handler
.size Default_Handler, . - Default_Handler
