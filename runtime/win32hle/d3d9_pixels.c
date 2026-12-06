/*
 * d3d9_pixels.c - Direct3D 9's pixel formats: their sizes (a pixel's bytes,
 * or a compressed format's 4x4 block's), and pixels to and from BGRA bytes
 * for the paths that work on the CPU (copies through memory, read-backs):
 * every format the layer keeps, the compressed ones (DXT1 to 5, ATI1/2)
 * decoded. Pure: no device and no objects, so a test can link it alone.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "win32hle.h"

#ifdef HLE_WITH_D3D9
#include "d3d9_priv.h"

/* ---- pixels ---------------------------------------------------------------- */
int d3d9_fmt_bytes(int fmt) {
    switch (fmt) {
    case D3DFMT_A8R8G8B8: case D3DFMT_X8R8G8B8: case D3DFMT_A8B8G8R8: case D3DFMT_X8B8G8R8: return 4;
    case D3DFMT_R8G8B8: return 3;
    case D3DFMT_R5G6B5: case D3DFMT_X1R5G5B5: case D3DFMT_A1R5G5B5: case D3DFMT_A4R4G4B4: case D3DFMT_X4R4G4B4:
    case D3DFMT_A8L8: return 2;
    case D3DFMT_A8: case D3DFMT_L8: return 1;
    case D3DFMT_A2B10G10R10: case D3DFMT_A2R10G10B10: case D3DFMT_G16R16: case D3DFMT_G16R16F: case D3DFMT_R32F: return 4;
    case D3DFMT_A16B16G16R16: case D3DFMT_A16B16G16R16F: case D3DFMT_G32R32F: return 8;
    case D3DFMT_A32B32G32R32F: return 16;
    case D3DFMT_L16: case D3DFMT_R16F: return 2;
    }
    return 0;
}
int d3d9_fmt_block(int fmt) {
    switch (fmt) {
    case D3DFMT_DXT1: case D3DFMT_ATI1: return 8;
    case D3DFMT_DXT2: case D3DFMT_DXT3: case D3DFMT_DXT4: case D3DFMT_DXT5: case D3DFMT_ATI2: return 16;
    }
    return 0;
}
int d3d9_fmt_known(int fmt) { return d3d9_fmt_bytes(fmt) || d3d9_fmt_block(fmt); }
int d3d9_fmt_alpha(int fmt) {
    return fmt == D3DFMT_A8R8G8B8 || fmt == D3DFMT_A8B8G8R8 || fmt == D3DFMT_A1R5G5B5 || fmt == D3DFMT_A4R4G4B4 ||
           fmt == D3DFMT_A8 || fmt == D3DFMT_A8L8 || fmt == D3DFMT_A2B10G10R10 || fmt == D3DFMT_A2R10G10B10 ||
           fmt == D3DFMT_A16B16G16R16 || fmt == D3DFMT_A16B16G16R16F || fmt == D3DFMT_A32B32G32R32F ||
           (d3d9_fmt_block(fmt) && fmt != D3DFMT_ATI1 && fmt != D3DFMT_ATI2);
}
static float half_float(uint16_t h) {                /* a 16-bit float's value */
    uint32_t s = (uint32_t)(h >> 15) << 31, e = h >> 10 & 31, m = h & 1023, bits;
    if (e == 0) {
        if (!m) bits = s;
        else { e = 113; while (!(m & 1024)) m <<= 1, e--; bits = s | e << 23 | (m & 1023) << 13; }
    } else if (e == 31) bits = s | 0x7F800000u | m << 13;
    else bits = s | (e + 112) << 23 | m << 13;
    float f;
    memcpy(&f, &bits, 4);
    return f;
}
#define X5(v) (uint8_t)(((v) << 3) | ((v) >> 2))
#define X6(v) (uint8_t)(((v) << 2) | ((v) >> 4))
void d3d9_to_bgra(int fmt, const void *src, uint8_t *o, int n) {
    const uint8_t *b = src;
    const uint16_t *w = src;
    switch (fmt) {
    case D3DFMT_A8R8G8B8: memcpy(o, src, 4u * (size_t)n); break;
    case D3DFMT_X8R8G8B8: for (int i = 0; i < n; i++, o += 4, b += 4) o[0] = b[0], o[1] = b[1], o[2] = b[2], o[3] = 255; break;
    case D3DFMT_A8B8G8R8: for (int i = 0; i < n; i++, o += 4, b += 4) o[0] = b[2], o[1] = b[1], o[2] = b[0], o[3] = b[3]; break;
    case D3DFMT_X8B8G8R8: for (int i = 0; i < n; i++, o += 4, b += 4) o[0] = b[2], o[1] = b[1], o[2] = b[0], o[3] = 255; break;
    case D3DFMT_R8G8B8:   for (int i = 0; i < n; i++, o += 4, b += 3) o[0] = b[0], o[1] = b[1], o[2] = b[2], o[3] = 255; break;
    case D3DFMT_R5G6B5:
        for (int i = 0; i < n; i++, o += 4) { unsigned v = w[i]; o[0] = X5(v & 31), o[1] = X6((v >> 5) & 63), o[2] = X5(v >> 11), o[3] = 255; }
        break;
    case D3DFMT_X1R5G5B5: case D3DFMT_A1R5G5B5:
        for (int i = 0; i < n; i++, o += 4) {
            unsigned v = w[i];
            o[0] = X5(v & 31), o[1] = X5((v >> 5) & 31), o[2] = X5((v >> 10) & 31);
            o[3] = (fmt == D3DFMT_X1R5G5B5 || (v & 0x8000)) ? 255 : 0;
        }
        break;
    case D3DFMT_A4R4G4B4: case D3DFMT_X4R4G4B4:
        for (int i = 0; i < n; i++, o += 4) {
            unsigned v = w[i];
            o[0] = (uint8_t)((v & 15) * 17), o[1] = (uint8_t)(((v >> 4) & 15) * 17), o[2] = (uint8_t)(((v >> 8) & 15) * 17);
            o[3] = fmt == D3DFMT_X4R4G4B4 ? 255 : (uint8_t)((v >> 12) * 17);
        }
        break;
    case D3DFMT_A8:   for (int i = 0; i < n; i++, o += 4) o[0] = o[1] = o[2] = 0, o[3] = b[i]; break;
    case D3DFMT_L8:   for (int i = 0; i < n; i++, o += 4) o[0] = o[1] = o[2] = b[i], o[3] = 255; break;
    case D3DFMT_A8L8: for (int i = 0; i < n; i++, o += 4) o[0] = o[1] = o[2] = b[2 * i], o[3] = b[2 * i + 1]; break;
    default: {
        /* the wider formats, through floats; a channel a format lacks reads 1, as Direct3D 9 has it */
        for (int i = 0; i < n; i++, o += 4) {
            float c[4] = { 1.0f, 1.0f, 1.0f, 1.0f };       /* r, g, b, a */
            uint32_t u;
            switch (fmt) {
            case D3DFMT_A2B10G10R10: case D3DFMT_A2R10G10B10:
                memcpy(&u, b + 4 * (size_t)i, 4);
                c[0] = (float)(u & 1023) / 1023.0f, c[1] = (float)(u >> 10 & 1023) / 1023.0f, c[2] = (float)(u >> 20 & 1023) / 1023.0f;
                c[3] = (float)(u >> 30) / 3.0f;
                if (fmt == D3DFMT_A2R10G10B10) { float t = c[0]; c[0] = c[2], c[2] = t; }
                break;
            case D3DFMT_G16R16: c[0] = (float)w[2 * i] / 65535.0f, c[1] = (float)w[2 * i + 1] / 65535.0f; break;
            case D3DFMT_A16B16G16R16: for (int k = 0; k < 4; k++) c[k] = (float)w[4 * i + k] / 65535.0f; break;
            case D3DFMT_L16: c[0] = c[1] = c[2] = (float)w[i] / 65535.0f; break;
            case D3DFMT_R16F: c[0] = half_float(w[i]); break;
            case D3DFMT_G16R16F: c[0] = half_float(w[2 * i]), c[1] = half_float(w[2 * i + 1]); break;
            case D3DFMT_A16B16G16R16F: for (int k = 0; k < 4; k++) c[k] = half_float(w[4 * i + k]); break;
            case D3DFMT_R32F: memcpy(&c[0], b + 4 * (size_t)i, 4); break;
            case D3DFMT_G32R32F: memcpy(c, b + 8 * (size_t)i, 8); break;
            case D3DFMT_A32B32G32R32F: memcpy(c, b + 16 * (size_t)i, 16); break;
            default: c[0] = c[1] = c[2] = c[3] = 0.0f;
            }
            for (int k = 0; k < 4; k++) c[k] = c[k] < 0.0f ? 0.0f : c[k] > 1.0f ? 1.0f : c[k];    /* (NaN reads 0) */
            o[0] = (uint8_t)(c[2] * 255.0f + 0.5f), o[1] = (uint8_t)(c[1] * 255.0f + 0.5f), o[2] = (uint8_t)(c[0] * 255.0f + 0.5f);
            o[3] = (uint8_t)(c[3] * 255.0f + 0.5f);
        }
        break;
    }
    }
}

/* One 4x4 block of a compressed format as sixteen BGRA pixels. DXT1 to 5 as
 * Direct3D decodes them; ATI1 (one channel) as grey, ATI2 as red and green. */
static void dxt_colors(const uint8_t *b, uint8_t out[16][4], int dxt1) {
    unsigned c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
    uint8_t c[4][4];
    c[0][2] = X5(c0 >> 11), c[0][1] = X6((c0 >> 5) & 63), c[0][0] = X5(c0 & 31), c[0][3] = 255;
    c[1][2] = X5(c1 >> 11), c[1][1] = X6((c1 >> 5) & 63), c[1][0] = X5(c1 & 31), c[1][3] = 255;
    for (int k = 0; k < 3; k++) {
        if (c0 > c1 || !dxt1) c[2][k] = (uint8_t)((2 * c[0][k] + c[1][k] + 1) / 3), c[3][k] = (uint8_t)((c[0][k] + 2 * c[1][k] + 1) / 3);
        else c[2][k] = (uint8_t)((c[0][k] + c[1][k]) / 2), c[3][k] = 0;
    }
    c[2][3] = 255, c[3][3] = (c0 > c1 || !dxt1) ? 255 : 0;
    uint32_t bits = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
    for (int i = 0; i < 16; i++, bits >>= 2) memcpy(out[i], c[bits & 3], 4);
}
static void bc_alpha(const uint8_t *b, uint8_t v[16]) {              /* DXT5's alpha, and ATI1/2's channels: 8 bytes */
    unsigned a0 = b[0], a1 = b[1];
    uint64_t idx = 0;
    for (int i = 0; i < 6; i++) idx |= (uint64_t)b[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++, idx >>= 3) {
        unsigned k = (unsigned)(idx & 7);
        v[i] = (uint8_t)(k == 0 ? a0 : k == 1 ? a1 : a0 > a1 ? ((8 - k) * a0 + (k - 1) * a1 + 3) / 7
                         : k == 6 ? 0 : k == 7 ? 255 : ((6 - k) * a0 + (k - 1) * a1 + 2) / 5);
    }
}
static void decode_block(int fmt, const uint8_t *b, uint8_t out[16][4]) {
    uint8_t v[16], u[16];
    switch (fmt) {
    case D3DFMT_DXT1: dxt_colors(b, out, 1); break;
    case D3DFMT_DXT2: case D3DFMT_DXT3:
        dxt_colors(b + 8, out, 0);
        for (int i = 0; i < 16; i++) out[i][3] = (uint8_t)(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
        break;
    case D3DFMT_DXT4: case D3DFMT_DXT5:
        dxt_colors(b + 8, out, 0);
        bc_alpha(b, v);
        for (int i = 0; i < 16; i++) out[i][3] = v[i];
        break;
    case D3DFMT_ATI1: bc_alpha(b, v); for (int i = 0; i < 16; i++) out[i][0] = out[i][1] = out[i][2] = v[i], out[i][3] = 255; break;
    case D3DFMT_ATI2:
        bc_alpha(b, v), bc_alpha(b + 8, u);
        for (int i = 0; i < 16; i++) out[i][2] = v[i], out[i][1] = u[i], out[i][0] = 0, out[i][3] = 255;
        break;
    default: memset(out, 0, 64);
    }
}
void d3d9_surface_decode(const d3d9_surface *s, uint32_t bits, int x, int y, int w, int h, uint8_t *bgra) {
    int block = d3d9_fmt_block(s->fmt), bpp = d3d9_fmt_bytes(s->fmt);
    const uint8_t *base = bits ? (const uint8_t *)hle_ptr(bits) : NULL;
    if (!base) { memset(bgra, 0, (size_t)w * (size_t)h * 4); return; }
    if (!block) {
        for (int r = 0; r < h; r++)
            d3d9_to_bgra(s->fmt, base + (size_t)(y + r) * (size_t)s->pitch + (size_t)x * (size_t)bpp, bgra + (size_t)r * (size_t)w * 4, w);
        return;
    }
    for (int by = y / 4; by <= (y + h - 1) / 4; by++)
        for (int bx = x / 4; bx <= (x + w - 1) / 4; bx++) {
            uint8_t px[16][4];
            decode_block(s->fmt, base + (size_t)by * (size_t)s->pitch + (size_t)bx * (size_t)block, px);
            for (int i = 0; i < 16; i++) {
                int px_x = bx * 4 + (i & 3) - x, px_y = by * 4 + (i >> 2) - y;
                if (px_x >= 0 && px_x < w && px_y >= 0 && px_y < h) memcpy(bgra + ((size_t)px_y * (size_t)w + (size_t)px_x) * 4, px[i], 4);
            }
        }
}
#define N5(v) (unsigned)(((v) * 31 + 127) / 255)
#define N6(v) (unsigned)(((v) * 63 + 127) / 255)
#define N4(v) (unsigned)(((v) * 15 + 127) / 255)
void d3d9_from_bgra(int fmt, const uint8_t *s, void *dst, int n) {
    uint8_t *b = dst;
    uint16_t *w = dst;
    switch (fmt) {
    case D3DFMT_A8R8G8B8: memcpy(dst, s, 4u * (size_t)n); break;
    case D3DFMT_X8R8G8B8: for (int i = 0; i < n; i++, s += 4, b += 4) b[0] = s[0], b[1] = s[1], b[2] = s[2], b[3] = 255; break;
    case D3DFMT_A8B8G8R8: for (int i = 0; i < n; i++, s += 4, b += 4) b[0] = s[2], b[1] = s[1], b[2] = s[0], b[3] = s[3]; break;
    case D3DFMT_X8B8G8R8: for (int i = 0; i < n; i++, s += 4, b += 4) b[0] = s[2], b[1] = s[1], b[2] = s[0], b[3] = 255; break;
    case D3DFMT_R8G8B8:   for (int i = 0; i < n; i++, s += 4, b += 3) b[0] = s[0], b[1] = s[1], b[2] = s[2]; break;
    case D3DFMT_R5G6B5:   for (int i = 0; i < n; i++, s += 4) w[i] = (uint16_t)(N5(s[0]) | (N6(s[1]) << 5) | (N5(s[2]) << 11)); break;
    case D3DFMT_X1R5G5B5: case D3DFMT_A1R5G5B5:
        for (int i = 0; i < n; i++, s += 4)
            w[i] = (uint16_t)(N5(s[0]) | (N5(s[1]) << 5) | (N5(s[2]) << 10) | ((fmt == D3DFMT_X1R5G5B5 || s[3] >= 128) ? 0x8000 : 0));
        break;
    case D3DFMT_A4R4G4B4: case D3DFMT_X4R4G4B4:
        for (int i = 0; i < n; i++, s += 4)
            w[i] = (uint16_t)(N4(s[0]) | (N4(s[1]) << 4) | (N4(s[2]) << 8) | ((fmt == D3DFMT_X4R4G4B4 ? 15u : N4(s[3])) << 12));
        break;
    case D3DFMT_A8:   for (int i = 0; i < n; i++, s += 4) b[i] = s[3]; break;
    case D3DFMT_L8:   for (int i = 0; i < n; i++, s += 4) b[i] = s[2]; break;
    case D3DFMT_A8L8: for (int i = 0; i < n; i++, s += 4) b[2 * i] = s[2], b[2 * i + 1] = s[3]; break;
    default: break;
    }
}
#endif /* HLE_WITH_D3D9 */
