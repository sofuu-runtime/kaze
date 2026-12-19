/* boot2_generic.S -- RP2040 second-stage boot code for a serial (03h) flash.
 *
 * Adapted from the pico-sdk boot2_generic_03h.S (BSD-3-Clause, Raspberry Pi
 * Trading Ltd). The RP2040 boot ROM loads this 256-byte block into SRAM
 * 0x20041F00 and enters it with lr = 0. It configures SSI for 1-bit 03h XIP
 * reads, then vectors into the program's vector table at flash + 0x100.
 *
 * Position independent; stack is not needed. Padded to 252 bytes and given a
 * CRC32 checksum by targets/rp2040/pad_checksum.py.
 */
.syntax unified
.cpu cortex-m0plus
.thumb

.section .boot2, "ax", %progbits
.global _stage2_boot
.thumb_func
_stage2_boot:
    push {lr}

    ldr r3, =0x18000000            /* XIP_SSI_BASE */
    movs r1, #0
    str r1, [r3, #0x08]            /* SSIENR: disable */

    movs r1, #4                    /* clk_sys / 4 */
    str r1, [r3, #0x14]            /* BAUDR */

    ldr r1, =0x001F0300            /* CTRLR0: std SPI, 32-bit DFS, EEPROM read */
    str r1, [r3, #0x00]

    ldr r1, =0x03000218            /* SPI_CTRLR0: 03h, 24-bit addr, 8-bit instr */
    ldr r0, =0x180000F4
    str r1, [r0]

    movs r1, #0
    str r1, [r3, #0x04]            /* CTRLR1: single 32-bit read */

    movs r1, #1
    str r1, [r3, #0x08]            /* SSIENR: enable */

    /* Exit to the vector table at XIP_BASE + 0x100. On entry from the boot ROM
       lr is zero; a direct call (nonzero lr) returns to the caller. */
check_return:
    pop {r0}
    cmp r0, #0
    beq vector_into_flash
    bx r0
vector_into_flash:
    ldr r0, =0x10000100
    ldr r1, =0xE000ED08            /* PPB_BASE + M0PLUS_VTOR_OFFSET */
    str r0, [r1]
    ldmia r0, {r0, r1}
    msr msp, r0
    bx r1

.align 2
literals:
.ltorg
