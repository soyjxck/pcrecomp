/* glsltest DIR FILE.cso...: each shader as GLSL 4.50 (Vulkan) and ES 3.20, written to DIR for
 * glslangValidator (NAME.vk.STAGE, NAME.es.STAGE); a refusal is said, with why. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dxbc_glsl.h"

int main(int argc, char **argv) {
    static const char *const stage[] = { "frag", "vert", "geom", "tesc", "tese", "comp" };
    const char *dir = argc > 1 ? argv[1] : ".";
    int bad = 0;
    for (int a = 2; a < argc; a++) {
        FILE *f = fopen(argv[a], "rb");
        if (!f) { printf("%s: cannot read\n", argv[a]); bad = 1; continue; }
        static unsigned char buf[1 << 20];
        size_t n = fread(buf, 1, sizeof buf, f);
        fclose(f);
        dxbc_shader s;
        if (dxbc_parse(buf, n, &s)) { printf("%s: %s\n", argv[a], s.why); bad = 1; continue; }
        const char *base = strrchr(argv[a], '/');
        base = base ? base + 1 : argv[a];
        char name[256];
        snprintf(name, sizeof name, "%s", base);
        char *dot = strstr(name, ".cso");
        if (dot) *dot = 0;
        for (int lang = DXBC_GLSL_VK450; lang <= DXBC_GLSL_ES320; lang++) {
            dxbc_glsl_opts o = { lang, 1, lang == DXBC_GLSL_ES320, 0, 0, 16, 32, 48, 0 };
            dxbc_glsl_out out;
            const char *ln = lang == DXBC_GLSL_VK450 ? "vk" : "es";
            if (dxbc_glsl(&s, &o, &out)) { printf("refused %s (%s): %s\n", name, ln, out.why); continue; }
            char path[512];
            snprintf(path, sizeof path, "%s/%s.%s.%s", dir, name, ln, stage[s.type <= DXBC_CS ? s.type : 0]);
            FILE *w = fopen(path, "w");
            if (w) fputs(out.glsl, w), fclose(w);
            free(out.glsl);
        }
    }
    return bad;
}
