/* board.c -- RP2040 target board layer for emitted Kaze firmware.
 *
 * The emitted program reaches hardware through kaze_board_mmio() and prints
 * through kaze_board_write(). On this target:
 *   - kaze_board_mmio() performs a width-checked volatile access, except that
 *     the Phase 14 BSP's test-only SIM_CTL block (0xE00F0000) and shared RAM
 *     window (0x24000000, which is not an RP2040 address - the chip's SRAM is
 *     0x20000000) are shadowed in small static storage so the BSP's writes do
 *     not bus-fault or overlap the program's own .data;
 *   - kaze_board_write() waits for UART0 UARTFR.TXFF to clear and writes
 *     UART0 UARTDR (0x40034000);
 *   - clock() reads the 1 MHz hardware TIMERAWL (0x40054000 + 0x28), which is
 *     microseconds, matching CLOCKS_PER_SEC = 1000000.
 */
#include <stdint.h>
#include <stddef.h>
#include "kaze_baremetal.h"

#define SIM_CTL_BASE     0xE00F0000u
#define SIM_CTL_WORDS    256u
#define BSP_RAM_BASE     0x24000000u
#define BSP_RAM_SIZE     0x1000u

#define RP_TIMERAWL      (*(volatile uint32_t*)0x40054028u)
#define RP_UART0_DR      (*(volatile uint32_t*)0x40034000u)
#define RP_UART0_FR      (*(volatile uint32_t*)0x40034018u)
#define RP_UART_TXFF     (1u << 5)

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

uint32_t kaze_board_mmio(uint32_t addr, int width, int is_write, uint32_t value) {
    if (width != 1 && width != 2 && width != 4) return 0u;
    if (addr >= SIM_CTL_BASE && addr < SIM_CTL_BASE + SIM_CTL_WORDS * 4u) {
        uint32_t off = addr - SIM_CTL_BASE;
        uint32_t idx = off >> 2;
        if (!is_write) {
            if (off == 0x00u) return RP_TIMERAWL;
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
        while ((RP_UART0_FR & RP_UART_TXFF) != 0u) { }
        RP_UART0_DR = (uint32_t)(unsigned char)*text++;
        uart_bytes_written++;
    }
}

clock_t clock(void) {
    return (clock_t)RP_TIMERAWL;
}

void exit(int code) {
    (void)code;
    for (;;) { __asm__ volatile("wfi"); }
}
