/* smtest: translate .cso files with d3d9_sm and wrap them as GLSL ES 3.00 for glslangValidator. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "d3d9_sm.h"

static uint32_t *load(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    uint32_t *t = malloc((size_t)n + 4);
    if (fread(t, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(t); return NULL; }
    fclose(f);
    return t;
}

int main(int argc, char **argv) {
    int bad = 0;
    const char *dir = argc > 1 ? argv[1] : ".";
    for (int a = 2; a < argc; a++) {
        uint32_t *tok = load(argv[a]);
        if (!tok) { printf("%s: cannot read\n", argv[a]); bad = 1; continue; }
        d3d9_sm_info in;
        char *g, *b;
        if (d3d9_sm_glsl(tok, &in, &g, &b) != 0) { printf("%s: refused: %s\n", argv[a], in.why); bad = 1; continue; }
        char out[512];
        const char *base = strrchr(argv[a], '/');
        snprintf(out, sizeof out, "%s/%s.%s", dir, base ? base + 1 : argv[a], in.stage ? "frag" : "vert");
        FILE *f = fopen(out, "w");
        fprintf(f, "#version 300 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler3D;\nprecision highp samplerCube;\n");
        fprintf(f, "uniform vec4 c[%d];\nuniform ivec4 ci_[16];\nuniform bool cb_[16];\n#define ci(k) ci_[k]\n#define cb(k) cb_[k]\n", in.consts > 0 ? in.consts : 1);
        for (int s = 0; s < 16; s++) {
            if (!in.sampler[s]) continue;
            fprintf(f, "uniform %s s%d;\n", in.sampler[s] == D3D9_SM_TEX_CUBE ? "samplerCube" : in.sampler[s] == D3D9_SM_TEX_VOLUME ? "sampler3D" : "sampler2D", s);
            if (in.sampler[s] != D3D9_SM_TEX_2D) fprintf(f, "#define SRGB_s%d(x) (x)\n", s);
            if (in.sampler[s] == D3D9_SM_TEX_2D)          /* the lookups, as plain texture lookups */
                fprintf(f, "#define TEX2D_s%d(c) texture(s%d, (c).xy)\n#define TEX2DP_s%d(c) textureProj(s%d, (c))\n"
                           "#define TEX2DB_s%d(c) texture(s%d, (c).xy, (c).w)\n#define TEX2DL_s%d(c) textureLod(s%d, (c).xy, (c).w)\n"
                           "#define TEX2DD_s%d(c, x, y) textureGrad(s%d, (c).xy, (x).xy, (y).xy)\n", s, s, s, s, s, s, s, s, s, s);
        }
        if (in.stage == D3D9_SM_VERTEX) {
            for (int i = 0; i < 16; i++) if (in.in[i].declared) fprintf(f, "layout(location = %d) in vec4 v%d;\n", i, i);
            fprintf(f, "vec4 oPos, oD0, oD1, oFog, oPts, oT0, oT1, oT2, oT3, oT4, oT5, oT6, oT7;\n");
            for (int i = 0; i < 12; i++) fprintf(f, "vec4 o%d;\n", i);
            fprintf(f, "out vec4 x_out[12];\n");
        } else {
            for (int i = 0; i < 10; i++) if (in.in[i].declared) fprintf(f, "in vec4 v%d;\n", i);
            for (int i = 0; i < 8; i++) if (in.texcoords >> i & 1) fprintf(f, "in vec4 t%d;\n", i);
            fprintf(f, "vec4 vPos;\nfloat vFace;\nfloat oDepth;\n");
            for (int i = 0; i < 4; i++) fprintf(f, "layout(location = %d) out vec4 oC%d;\n", i, i);
            fprintf(f, "#define ddx(x) dFdx(x)\n#define ddy(x) (-dFdy(x))\n");
        }
        fprintf(f, "%s\nvoid main() {\n", g);
        if (in.stage == D3D9_SM_PIXEL) fprintf(f, "  vPos = gl_FragCoord; vFace = gl_FrontFacing ? 1.0 : -1.0; oDepth = gl_FragCoord.z;\n");
        fprintf(f, "%s", b);
        if (in.stage == D3D9_SM_VERTEX) fprintf(f, "  gl_Position = %s;\n  x_out[0] = oD0 + oT0 + o1;\n", in.major >= 3 ? "o0" : "oPos");
        else if (in.outputs & 0x10) fprintf(f, "  gl_FragDepth = oDepth;\n");
        fprintf(f, "}\n");
        fclose(f);
        printf("%s: ok, %s %d.%d, consts %d, samplers", argv[a], in.stage ? "ps" : "vs", in.major, in.minor, in.consts);
        for (int s = 0; s < 16; s++) if (in.sampler[s]) printf(" s%d:%d", s, in.sampler[s]);
        printf(", defs %d/%d/%d -> %s\n", in.ndefs, in.nidefs, in.nbdefs, out);
        free(g), free(b), free(tok);
    }
    return bad;
}
