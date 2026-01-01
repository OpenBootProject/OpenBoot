// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3dis: disassemble AGX3 (Apple GPU G17) machine code with the ported Apple decoder.
     agx3dis [-i DYLIB] [-b] [-a ADDR] HEXSTRING | FILE | -
   Input: a hex string (spaces allowed), a text file of hex digits, or with -b a binary file; "-" reads stdin the same way.
   One line per instruction:   offset  bytes  opcode  operands
   operands in the oracle's format: kind:value,... with kind 1 = register (MC register number), 2 = immediate, 5 = target expression (uniform register) written as
   5:<0x28 bytes of the outer object>:<0x28 bytes of the inner object>. An undecodable position prints "offset  ??  bytes" and the scan continues 2 bytes later.
   -i DYLIB reads the data image from a libLLVM.dylib instead of the embedded one (development). Exit status 0, 1 = bad input, 2 = nothing decoded. */
#include "../src/port/agx3_ref.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int ishex(int c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static int hexval(int c) { return c <= '9' ? c - '0' : (c | 32) - 'a' + 10; }

static uint8_t *read_all(FILE *f, size_t *n)
{
    size_t cap = 4096, len = 0;
    uint8_t *b = malloc(cap);
    int c;
    while (b && (c = fgetc(f)) != EOF) {
        if (len == cap) { cap *= 2; b = realloc(b, cap); }
        if (b) b[len++] = (uint8_t)c;
    }
    *n = len;
    return b;
}

int main(int argc, char **argv)
{
    const char *dylib = NULL, *in = NULL;
    int binary = 0;
    unsigned long long base = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-i") && i + 1 < argc) dylib = argv[++i];
        else if (!strcmp(argv[i], "-b")) binary = 1;
        else if (!strcmp(argv[i], "-a") && i + 1 < argc) base = strtoull(argv[++i], NULL, 0);
        else if (!in) in = argv[i];
        else { fprintf(stderr, "usage: agx3dis [-i DYLIB] [-b] [-a ADDR] HEXSTRING|FILE|-\n"); return 1; }
    }
    if (!in) { fprintf(stderr, "usage: agx3dis [-i DYLIB] [-b] [-a ADDR] HEXSTRING|FILE|-\n"); return 1; }
    uint8_t *raw = NULL;
    size_t rawn = 0;
    FILE *f = !strcmp(in, "-") ? stdin : fopen(in, binary ? "rb" : "r");
    if (f) { raw = read_all(f, &rawn); if (f != stdin) fclose(f); }
    else { rawn = strlen(in); raw = malloc(rawn + 1); if (raw) memcpy(raw, in, rawn + 1); }       /* not a file: the argument itself is the hex string */
    if (!raw) return 1;
    uint8_t *code = malloc(rawn + 1);
    size_t n = 0;
    if (binary) { memcpy(code, raw, rawn); n = rawn; }
    else {
        for (size_t i = 0; i < rawn; i++) {
            if (raw[i] == '#') { while (i < rawn && raw[i] != '\n') i++; continue; }      /* comment to end of line */
            if (ishex(raw[i]) && i + 1 < rawn && ishex(raw[i + 1])) { code[n++] = (uint8_t)(hexval(raw[i]) << 4 | hexval(raw[i + 1])); i++; }
        }
    }
    if (agx3_ref_init(dylib)) { fprintf(stderr, "agx3dis: image load failed\n"); return 1; }
    size_t off = 0;
    int decoded = 0;
    while (off + 2 <= n) {
        agx3_ref_inst ins;
        memset(&ins, 0, sizeof ins);
        uint32_t avail = (uint32_t)((n - off) < 32 ? (n - off) : 32);
        if (agx3_ref_decode(code + off, avail, &ins) && ins.size >= 2 && ins.size <= avail) {
            printf("%llx\t", base + off);
            for (uint32_t k = 0; k < ins.size; k++) printf("%02x", code[off + k]);
            printf("\t%u\t", ins.opcode);
            for (uint32_t k = 0; k < ins.nops; k++) {
                if (k) putchar(',');
                if (ins.ops[k].kind == 5) {
                    const uint8_t *o = (const uint8_t *)(uintptr_t)ins.ops[k].value;
                    uint64_t ip;
                    memcpy(&ip, o + 0x18, 8);
                    const uint8_t *q = (const uint8_t *)(uintptr_t)ip;
                    printf("5:");
                    for (int j = 0; j < 0x28; j++) printf("%02x", o[j]);
                    putchar(':');
                    for (int j = 0; j < 0x28; j++) printf("%02x", q ? q[j] : 0);
                } else printf("%d:%llu", ins.ops[k].kind, (unsigned long long)ins.ops[k].value);
            }
            putchar('\n');
            off += ins.size;
            decoded++;
        } else {
            printf("%llx\t??\t", base + off);
            for (size_t k = 0; k < 2; k++) printf("%02x", code[off + k]);
            putchar('\n');
            off += 2;
        }
    }
    free(raw);
    free(code);
    return decoded ? 0 : 2;
}
