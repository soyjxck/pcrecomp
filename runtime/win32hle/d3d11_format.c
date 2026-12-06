/*
 * d3d11_format.c - DXGI formats as gfx has them: the texture format, the
 * depth format, the vertex format, index sizes, texel bytes (d3d11_priv.h).
 *
 * A typeless family is made as its plain member and viewed as the others
 * (sizes agree: GFX_USE_VIEWS). The depth families are depth textures when
 * bound as depth stencils; a view of one that reads depth (R24_UNORM_X8,
 * R32_FLOAT_X8X24, R32_FLOAT, R16_UNORM) sees its depth. Formats gfx has no
 * texture for (three-channel 32-bit, signed 16-bit, 5:6:5, ...) are vertex
 * data only, or nothing.
 */
#ifdef HLE_WITH_D3D11
#include "d3d11_priv.h"

_Static_assert(DXGI_FMT_R8G8B8A8_UNORM == 28 && DXGI_FMT_D24_UNORM_S8_UINT == 45 && DXGI_FMT_D16_UNORM == 55 &&
               DXGI_FMT_BC1_UNORM == 71 && DXGI_FMT_B8G8R8A8_UNORM == 87 && DXGI_FMT_BC7_UNORM_SRGB == 99,
               "DXGI's numbers");

#define T(f, n) .tex = GFX_FMT_##f, .bytes = n, .block = 1
#define V(f) .vf = GFX_VF_##f + 1
#define BC(f, n) .tex = GFX_FMT_##f, .bytes = n, .block = 4
static const d3d11_fmt g_fmt[DXGI_FMT_COUNT] = {
    [DXGI_FMT_R32G32B32A32_TYPELESS] = { T(RGBA32F, 16), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_R32G32B32A32_FLOAT] = { T(RGBA32F, 16), V(FLOAT4) },
    [DXGI_FMT_R32G32B32A32_UINT] = { T(RGBA32UI, 16), V(UINT4) },
    [DXGI_FMT_R32G32B32A32_SINT] = { T(RGBA32I, 16), V(SINT4) },
    [DXGI_FMT_R32G32B32_TYPELESS] = { .bytes = 12, .block = 1, .flags = D3D11F_TYPELESS },
    [DXGI_FMT_R32G32B32_FLOAT] = { .bytes = 12, .block = 1, V(FLOAT3) },
    [DXGI_FMT_R32G32B32_UINT] = { .bytes = 12, .block = 1, V(UINT3) },
    [DXGI_FMT_R32G32B32_SINT] = { .bytes = 12, .block = 1, V(SINT3) },
    [DXGI_FMT_R16G16B16A16_TYPELESS] = { T(RGBA16F, 8), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_R16G16B16A16_FLOAT] = { T(RGBA16F, 8), V(HALF4) },
    [DXGI_FMT_R16G16B16A16_UNORM] = { T(RGBA16, 8), V(USHORT4N) },
    [DXGI_FMT_R16G16B16A16_UINT] = { T(RGBA16UI, 8), V(USHORT4I) },
    [DXGI_FMT_R16G16B16A16_SNORM] = { .bytes = 8, .block = 1, V(SHORT4N) },
    [DXGI_FMT_R16G16B16A16_SINT] = { .bytes = 8, .block = 1, V(SHORT4I) },
    [DXGI_FMT_R32G32_TYPELESS] = { T(RG32F, 8), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_R32G32_FLOAT] = { T(RG32F, 8), V(FLOAT2) },
    [DXGI_FMT_R32G32_UINT] = { T(RG32UI, 8), V(UINT2) },
    [DXGI_FMT_R32G32_SINT] = { .bytes = 8, .block = 1, V(SINT2) },
    [DXGI_FMT_R32G8X24_TYPELESS] = { .depth = GFX_FMT_D32FS8, .bytes = 8, .block = 1, .flags = D3D11F_TYPELESS },
    [DXGI_FMT_D32_FLOAT_S8X24_UINT] = { .depth = GFX_FMT_D32FS8, .bytes = 8, .block = 1 },
    [DXGI_FMT_R32_FLOAT_X8X24_TYPELESS] = { .depth = GFX_FMT_D32FS8, .bytes = 8, .block = 1, .flags = D3D11F_DEPTH_READ },
    [DXGI_FMT_X32_TYPELESS_G8X24_UINT] = { .depth = GFX_FMT_D32FS8, .bytes = 8, .block = 1, .flags = D3D11F_STENCIL_READ },
    [DXGI_FMT_R10G10B10A2_TYPELESS] = { T(RGB10A2, 4), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_R10G10B10A2_UNORM] = { T(RGB10A2, 4), V(RGB10A2N) },
    [DXGI_FMT_R10G10B10A2_UINT] = { .bytes = 4, .block = 1 },
    [DXGI_FMT_R11G11B10_FLOAT] = { T(R11G11B10F, 4) },
    [DXGI_FMT_R8G8B8A8_TYPELESS] = { T(RGBA8, 4), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_R8G8B8A8_UNORM] = { T(RGBA8, 4), V(UBYTE4N) },
    [DXGI_FMT_R8G8B8A8_UNORM_SRGB] = { T(RGBA8_SRGB, 4) },
    [DXGI_FMT_R8G8B8A8_UINT] = { T(RGBA8UI, 4), V(UBYTE4I) },
    [DXGI_FMT_R8G8B8A8_SNORM] = { T(RGBA8_SNORM, 4), V(BYTE4N) },
    [DXGI_FMT_R8G8B8A8_SINT] = { .bytes = 4, .block = 1, V(BYTE4I) },
    [DXGI_FMT_R16G16_TYPELESS] = { T(RG16F, 4), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_R16G16_FLOAT] = { T(RG16F, 4), V(HALF2) },
    [DXGI_FMT_R16G16_UNORM] = { T(RG16, 4), V(USHORT2N) },
    [DXGI_FMT_R16G16_UINT] = { .bytes = 4, .block = 1, V(USHORT2I) },
    [DXGI_FMT_R16G16_SNORM] = { .bytes = 4, .block = 1, V(SHORT2N) },
    [DXGI_FMT_R16G16_SINT] = { .bytes = 4, .block = 1, V(SHORT2I) },
    [DXGI_FMT_R32_TYPELESS] = { T(R32F, 4), .depth = GFX_FMT_D32F, .flags = D3D11F_TYPELESS },
    [DXGI_FMT_D32_FLOAT] = { .depth = GFX_FMT_D32F, .bytes = 4, .block = 1 },
    [DXGI_FMT_R32_FLOAT] = { T(R32F, 4), .depth = GFX_FMT_D32F, V(FLOAT1), .flags = D3D11F_DEPTH_READ },
    [DXGI_FMT_R32_UINT] = { T(R32UI, 4), V(UINT1), .index = 4 },
    [DXGI_FMT_R32_SINT] = { T(R32I, 4), V(SINT1) },
    [DXGI_FMT_R24G8_TYPELESS] = { .depth = GFX_FMT_D24S8, .bytes = 4, .block = 1, .flags = D3D11F_TYPELESS },
    [DXGI_FMT_D24_UNORM_S8_UINT] = { .depth = GFX_FMT_D24S8, .bytes = 4, .block = 1 },
    [DXGI_FMT_R24_UNORM_X8_TYPELESS] = { .depth = GFX_FMT_D24S8, .bytes = 4, .block = 1, .flags = D3D11F_DEPTH_READ },
    [DXGI_FMT_X24_TYPELESS_G8_UINT] = { .depth = GFX_FMT_D24S8, .bytes = 4, .block = 1, .flags = D3D11F_STENCIL_READ },
    [DXGI_FMT_R8G8_TYPELESS] = { T(RG8, 2), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_R8G8_UNORM] = { T(RG8, 2), V(UBYTE2N) },
    [DXGI_FMT_R8G8_UINT] = { .bytes = 2, .block = 1 },
    [DXGI_FMT_R8G8_SNORM] = { T(RG8_SNORM, 2) },
    [DXGI_FMT_R8G8_SINT] = { .bytes = 2, .block = 1 },
    [DXGI_FMT_R16_TYPELESS] = { T(R16F, 2), .depth = GFX_FMT_D16, .flags = D3D11F_TYPELESS },
    [DXGI_FMT_R16_FLOAT] = { T(R16F, 2) },
    [DXGI_FMT_D16_UNORM] = { .depth = GFX_FMT_D16, .bytes = 2, .block = 1 },
    [DXGI_FMT_R16_UNORM] = { T(R16, 2), .depth = GFX_FMT_D16, .flags = D3D11F_DEPTH_READ },
    [DXGI_FMT_R16_UINT] = { T(R16UI, 2), .index = 2 },
    [DXGI_FMT_R16_SNORM] = { .bytes = 2, .block = 1 },
    [DXGI_FMT_R16_SINT] = { .bytes = 2, .block = 1 },
    [DXGI_FMT_R8_TYPELESS] = { T(R8, 1), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_R8_UNORM] = { T(R8, 1) },
    [DXGI_FMT_R8_UINT] = { T(R8UI, 1) },
    [DXGI_FMT_R8_SNORM] = { .bytes = 1, .block = 1 },
    [DXGI_FMT_R8_SINT] = { .bytes = 1, .block = 1 },
    [DXGI_FMT_A8_UNORM] = { T(R8, 1), .flags = D3D11F_ALPHA8 },
    [DXGI_FMT_BC1_TYPELESS] = { BC(BC1, 8), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_BC1_UNORM] = { BC(BC1, 8) },
    [DXGI_FMT_BC1_UNORM_SRGB] = { BC(BC1_SRGB, 8) },
    [DXGI_FMT_BC2_TYPELESS] = { BC(BC2, 16), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_BC2_UNORM] = { BC(BC2, 16) },
    [DXGI_FMT_BC2_UNORM_SRGB] = { BC(BC2_SRGB, 16) },
    [DXGI_FMT_BC3_TYPELESS] = { BC(BC3, 16), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_BC3_UNORM] = { BC(BC3, 16) },
    [DXGI_FMT_BC3_UNORM_SRGB] = { BC(BC3_SRGB, 16) },
    [DXGI_FMT_BC4_TYPELESS] = { BC(BC4, 8), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_BC4_UNORM] = { BC(BC4, 8) },
    [DXGI_FMT_BC4_SNORM] = { .bytes = 8, .block = 4 },
    [DXGI_FMT_BC5_TYPELESS] = { BC(BC5, 16), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_BC5_UNORM] = { BC(BC5, 16) },
    [DXGI_FMT_BC5_SNORM] = { .bytes = 16, .block = 4 },
    [DXGI_FMT_B5G6R5_UNORM] = { .bytes = 2, .block = 1 },
    [DXGI_FMT_B5G5R5A1_UNORM] = { .bytes = 2, .block = 1 },
    [DXGI_FMT_B8G8R8A8_UNORM] = { T(BGRA8, 4), V(UBYTE4N), .flags = D3D11F_BGRA },
    [DXGI_FMT_B8G8R8X8_UNORM] = { T(BGRA8, 4), .flags = D3D11F_NO_ALPHA },
    [DXGI_FMT_B8G8R8A8_TYPELESS] = { T(BGRA8, 4), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_B8G8R8A8_UNORM_SRGB] = { T(BGRA8_SRGB, 4) },
    [DXGI_FMT_B8G8R8X8_TYPELESS] = { T(BGRA8, 4), .flags = D3D11F_TYPELESS | D3D11F_NO_ALPHA },
    [DXGI_FMT_B8G8R8X8_UNORM_SRGB] = { T(BGRA8_SRGB, 4), .flags = D3D11F_NO_ALPHA },
    [DXGI_FMT_BC6H_TYPELESS] = { BC(BC6H, 16), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_BC6H_UF16] = { BC(BC6H, 16) },
    [DXGI_FMT_BC6H_SF16] = { .bytes = 16, .block = 4 },
    [DXGI_FMT_BC7_TYPELESS] = { BC(BC7, 16), .flags = D3D11F_TYPELESS },
    [DXGI_FMT_BC7_UNORM] = { BC(BC7, 16) },
    [DXGI_FMT_BC7_UNORM_SRGB] = { BC(BC7_SRGB, 16) },
};
#undef T
#undef V
#undef BC

const d3d11_fmt *d3d11_format(uint32_t dxgi) {
    if (dxgi == 0 || dxgi >= DXGI_FMT_COUNT || !g_fmt[dxgi].bytes) return NULL;
    return &g_fmt[dxgi];
}
#endif /* HLE_WITH_D3D11 */
