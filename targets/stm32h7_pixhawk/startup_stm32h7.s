/* startup_stm32h7.s -- reset vector table and C startup for STM32H743 (Pixhawk class).
 *
 * The first two flash words are the initial main stack pointer and the reset
 * vector. Every core exception vectors to Default_Handler; the Phase 14 BSP is
 * polled, so no peripheral interrupt is enabled by the startup code. Reset_Handler
 * copies .data from flash to RAM, clears .bss, and calls the emitted Kaze main.
 */
.syntax unified
.thumb

.section .isr_vector, "a", %progbits
.global g_pfnVectors
g_pfnVectors:
    .word __stack_top
    .word Reset_Handler
    .word Default_Handler        /* NMI */
    .word Default_Handler        /* HardFault */
    .word Default_Handler        /* MemManage */
    .word Default_Handler        /* BusFault */
    .word Default_Handler        /* UsageFault */
    .word 0
    .word 0
    .word 0
    .word 0
    .word Default_Handler        /* SVCall */
    .word Default_Handler        /* DebugMonitor */
    .word 0
    .word Default_Handler        /* PendSV */
    .word Default_Handler        /* SysTick */
    .rept 64
    .word Default_Handler        /* external interrupts */
    .endr

.section .text.Reset_Handler, "ax", %progbits
.global Reset_Handler
.thumb_func
.type Reset_Handler, %function
Reset_Handler:
    ldr sp, =__stack_top

    /* Copy .data from flash to RAM. */
    ldr r0, =__data_start
    ldr r1, =__data_load_start
    ldr r2, =__data_end
1:  cmp r0, r2
    bhs 2f
    ldr r3, [r1], #4
    str r3, [r0], #4
    b 1b
2:
    /* Clear .bss. */
    ldr r0, =__bss_start
    ldr r1, =__bss_end
    movs r3, #0
3:  cmp r0, r1
    bhs 4f
    str r3, [r0], #4
    b 3b
4:
    bl main
    /* main returning means the firmware finished; halt with interrupts
       masked. A debugger reads the halted PC and can inspect the image. */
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
