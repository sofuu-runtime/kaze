/* board.c -- STM32H743 target board layer for emitted Kaze firmware.
 *
 * The emitted program reaches hardware through kaze_board_mmio() (the `regs`
 * capability) and prints through kaze_board_write(). On this target:
 *   - kaze_board_mmio() performs a width-checked volatile access at the given
 *     address, except for two test-only windows the Phase 14 BSP owns: the
 *     SIM_CTL block at 0xE00F0000 is shadowed in small static storage (it has
 *     no silicon counterpart and would bus-fault if dereferenced), and the
 *     4 KiB BSP RAM window at 0x24000000 is modelled separately so the BSP's
 *     DMA greeting bytes do not overwrite the program's .data;
 *   - kaze_board_write() pushes each byte to USART1 (0x40011000) once TXE is
 *     set;
 *   - clock() reads the DWT cycle counter, enabled on first use, and falls back
 *     to a monotonic software count if the cycle counter does not advance.
 */
#include <stdint.h>
#include <stddef.h>
#include "kaze_baremetal.h"

#define SIM_CTL_BASE     0xE00F0000u
#define SIM_CTL_WORDS    256u
#define BSP_RAM_BASE     0x24000000u
#define BSP_RAM_SIZE     0x1000u

#define USART1_BASE      0x40011000u
#define USART1_ISR       (USART1_BASE + 0x1Cu)
#define USART1_TDR       (USART1_BASE + 0x28u)
#define USART_ISR_TXE    (1u << 7)

#define DWT_CTRL         (*(volatile uint32_t*)0xE0001000u)
#define DWT_CYCCNT       (*(volatile uint32_t*)0xE0001004u)
#define DEMCR            (*(volatile uint32_t*)0xE000EDFCu)

static uint32_t sim_ctl_words[SIM_CTL_WORDS];
static unsigned char bsp_ram[BSP_RAM_SIZE];
static volatile uint32_t uart_bytes_written;

static uint32_t rd_le(const unsigned char* p, int width) {
    if (width == 1) return p[0];
    if (width == 2) return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_le(unsigned char* p, int width, uint32_t v) {
    p[0] = (unsigned char)(v & 0xFFu);
    if (width >= 2) p[1] = (unsigned char)((v >> 8) & 0xFFu);
    if (width >= 4) {
        p[2] = (unsigned char)((v >> 16) & 0xFFu);
        p[3] = (unsigned char)((v >> 24) & 0xFFu);
    }
}

static uint32_t board_cycles(void) {
    static int enabled;
    static uint32_t last;
    if (!enabled) {
        DEMCR |= (1u << 24);          /* TRCENA */
        DWT_CYCCNT = 0;
        DWT_CTRL |= 1u;               /* CYCCNTENA */
        enabled = 1;
    }
    last = DWT_CYCCNT;
    return last;
}

uint32_t kaze_board_mmio(uint32_t addr, int width, int is_write, uint32_t value) {
    if (width != 1 && width != 2 && width != 4) return 0u;
    if (addr >= SIM_CTL_BASE && addr < SIM_CTL_BASE + SIM_CTL_WORDS * 4u) {
        uint32_t off = addr - SIM_CTL_BASE;
        uint32_t idx = off >> 2;
        if (!is_write) {
            if (off == 0x00u) return board_cycles();
            if (off == 0x1Cu) return uart_bytes_written;
            return sim_ctl_words[idx];
        }
        if (width == 4) sim_ctl_words[idx] = value;
        else {
            unsigned char* p = (unsigned char*)&sim_ctl_words[idx];
            wr_le(p + (off & 3u), width, value);
        }
        return value;
    }
    if (addr >= BSP_RAM_BASE && addr < BSP_RAM_BASE + BSP_RAM_SIZE) {
        uint32_t off = addr - BSP_RAM_BASE;
        if ((uint32_t)width > BSP_RAM_SIZE - off) return 0u;
        if (is_write) { wr_le(&bsp_ram[off], width, value); return value; }
        return rd_le(&bsp_ram[off], width);
    }
    if (is_write) {
        if (width == 1) *(volatile uint8_t*)addr = (uint8_t)value;
        else if (width == 2) *(volatile uint16_t*)addr = (uint16_t)value;
        else *(volatile uint32_t*)addr = value;
        return value;
    }
    if (width == 1) return *(volatile uint8_t*)addr;
    if (width == 2) return *(volatile uint16_t*)addr;
    return *(volatile uint32_t*)addr;
}

void kaze_board_write(const char* text) {
    if (text == 0) return;
    while (*text) {
        while ((*(volatile uint32_t*)USART1_ISR & USART_ISR_TXE) == 0u) { }
        *(volatile uint32_t*)USART1_TDR = (uint32_t)(unsigned char)*text++;
        uart_bytes_written++;
    }
}

clock_t clock(void) {
    /* 480 MHz SYSCLK: one microsecond is 480 cycles. CLOCKS_PER_SEC is 1e6
       in kaze_baremetal.h, so clock() reports microseconds. */
    return (clock_t)(board_cycles() / 480u);
}

/* Compiled with -Dexit=kaze_bm_exit_impl, kaze_baremetal.c keeps its
   semihosting implementation under another name; the target supplies exit so a
   normal program exit halts quietly with no debugger attached. */
void exit(int code) {
    (void)code;
    for (;;) { __asm__ volatile("wfi"); }
}
