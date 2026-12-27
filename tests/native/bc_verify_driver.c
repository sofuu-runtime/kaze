/* bc_verify_driver.c -- persistent stdin/stdout driver for fuzzing the
 * static bytecode verifier (scripts/fuzz/fuzz_bc_verify.py).
 *
 * Each input line is:  <caps> <hex-bytes>
 *   <caps> = "-"        -> granted_caps = NULL (structural verification only)
 *            "="        -> granted_caps = empty non-NULL list (strict)
 *            "a,b,c"    -> granted capability families
 *
 * Each output line is:
 *   OK <bytes>
 *   INVALID <code> <item> <offset> <opcode> <line> <message>
 */
#include "kaze_bc_verify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int main(void)
{
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    setvbuf(stdout, NULL, _IOLBF, 0);
    while ((n = getline(&line, &cap, stdin)) != -1) {
        char *hex;
        char *capspec;
        char *sp;
        char *caps_store[64];
        const char *caps[64];
        size_t ncaps = 0;
        int caps_mode = 0; /* 0 = NULL, 1 = non-NULL */
        size_t hlen = 0, blen, i;
        uint8_t *bc;
        kz_verify_diag_t d;
        int ok;
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        sp = line;
        while (*sp == ' ' || *sp == '\t') sp++;
        capspec = sp;
        while (*sp != 0 && *sp != ' ' && *sp != '\t') sp++;
        if (*sp != 0) *sp++ = 0;
        while (*sp == ' ' || *sp == '\t') sp++;
        hex = sp;
        if (strcmp(capspec, "-") != 0) {
            caps_mode = 1;
            if (strcmp(capspec, "=") != 0) {
                char *p = capspec;
                while (*p != 0 && ncaps < 64) {
                    char *comma = strchr(p, ',');
                    if (comma != NULL) *comma = 0;
                    caps_store[ncaps] = p;
                    caps[ncaps] = p;
                    ncaps++;
                    if (comma == NULL) break;
                    p = comma + 1;
                }
            }
        }
        for (i = 0; hex[i] != 0; i++) {
            if (hex[i] != ' ' && hex[i] != '\t') hex[hlen++] = hex[i];
        }
        hex[hlen] = 0;
        if ((hlen % 2u) != 0) {
            printf("INVALID %s %u %u %u %u hex input has an odd length\n",
                   "E_KAZE_BADCODE", KZ_VERIFY_NO_ITEM, 0u, 0u, 0u);
            continue;
        }
        blen = hlen / 2u;
        bc = (uint8_t *)malloc(blen > 0 ? blen : 1);
        if (bc == NULL) {
            printf("INVALID %s %u %u %u %u out of memory\n",
                   "E_KAZE_BADCODE", KZ_VERIFY_NO_ITEM, 0u, 0u, 0u);
            continue;
        }
        for (i = 0; i < blen; i++) {
            int hi = hexval((unsigned char)hex[i * 2u]);
            int lo = hexval((unsigned char)hex[i * 2u + 1u]);
            if (hi < 0 || lo < 0) break;
            bc[i] = (uint8_t)((hi << 4) | lo);
        }
        if (i != blen) {
            free(bc);
            printf("INVALID %s %u %u %u %u hex input has a non-hex character\n",
                   "E_KAZE_BADCODE", KZ_VERIFY_NO_ITEM, 0u, 0u, 0u);
            continue;
        }
        ok = kz_vm_verify(bc, blen, caps_mode ? caps : NULL, caps_mode ? ncaps : 0, &d);
        if (ok) {
            printf("OK %lu\n", (unsigned long)blen);
        } else {
            printf("INVALID %s %u %u %u %u %s\n", d.code, (unsigned)d.item_index,
                   (unsigned)d.offset, (unsigned)d.opcode, (unsigned)d.line, d.message);
        }
        fflush(stdout);
        free(bc);
    }
    free(line);
    return 0;
}
