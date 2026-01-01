// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* io_probe FILE...: prints the stage signature dxil-spirv reports for a DXIL shader (container or bare program) */
#include <stdio.h>
#include <stdlib.h>
#include "agx3c.h"
int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb"); static struct agx3c_sig io; char err[200] = ""; unsigned char *b; long n;
        if (!f) continue;
        fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET); b = malloc(n); if (fread(b, 1, n, f) != (size_t)n) return 1; fclose(f);
        int rc = agx3c_dxil_probe_io(b, n, &io, err, sizeof err);
        printf("%s rc=%d stage=%d %s\n", argv[i], rc, io.stage, err);
        for (unsigned k = 0; k < io.nin; k++) printf("  in  %-12s idx %u row %u rows %u loc %u\n", io.in[k].name, io.in[k].index, io.in[k].row, io.in[k].rows, io.in[k].loc);
        for (unsigned k = 0; k < io.nout; k++) printf("  out %-12s idx %u row %u rows %u loc %u\n", io.out[k].name, io.out[k].index, io.out[k].row, io.out[k].rows, io.out[k].loc);
    }
    return 0;
}
