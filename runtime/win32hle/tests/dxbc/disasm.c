/* disasm: list .cso files with dxbc.c, to set beside fxc's /Fc listings (compare.py). */
#include <stdio.h>
#include <stdlib.h>
#include "dxbc.h"

int main(int argc, char **argv) {
    int bad = 0;
    for (int a = 1; a < argc; a++) {
        FILE *f = fopen(argv[a], "rb");
        if (!f) { fprintf(stderr, "%s: cannot read\n", argv[a]); bad = 1; continue; }
        static unsigned char buf[1 << 20];
        size_t n = fread(buf, 1, sizeof buf, f);
        fclose(f);
        dxbc_shader s;
        if (dxbc_parse(buf, n, &s)) { fprintf(stderr, "%s: %s\n", argv[a], s.why); bad = 1; continue; }
        char *text = dxbc_disassemble(&s);
        if (!text) { bad = 1; continue; }
        fputs(text, stdout);
        free(text);
    }
    return bad;
}
