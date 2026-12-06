// The rest of the pixel instructions: offsets, gathers, gradients, bias, MSAA loads, LOD, buffers,
// an immediate constant buffer, an indexable temp, bit and half instructions, doubles, evaluation.
Texture2D t2 : register(t0);
Texture2DMS<float4, 4> ms : register(t1);
Buffer<float4> buf : register(t2);
Texture3D vol : register(t3);
SamplerState s : register(s0);
SamplerComparisonState sc : register(s1);
cbuffer K : register(b0) { uint sel; float bias; double dk; int shift; };
static const float4 table[4] = { float4(1, 0, 0, 1), float4(0, 1, 0, 1), float4(0, 0, 1, 1), float4(1, 1, 1, 0) };
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, nointerpolation uint id : TEXCOORD1,
            centroid float4 c : COLOR0, uint si : SV_SampleIndex) : SV_Target {
    float4 r = t2.Sample(s, uv, int2(1, -2));
    r += t2.Gather(s, uv);
    r += t2.GatherCmp(sc, uv, 0.5, int2(-1, 0));
    r += t2.SampleGrad(s, uv, ddx_fine(uv), ddy_fine(uv));
    r += t2.SampleBias(s, uv, bias);
    r += ms.Load(int2(pos.xy), si);
    r += buf.Load(id);
    r += vol.SampleLevel(s, float3(uv, 0.5), 1, int3(0, 1, 0));
    r.x += t2.CalculateLevelOfDetail(s, uv);
    uint bw; buf.GetDimensions(bw);
    float4 tmp[3];
    tmp[0] = r; tmp[1] = c; tmp[2] = table[sel & 3];
    r = tmp[id % 3];
    uint bits = asuint(r.x);
    bits = countbits(bits) + firstbithigh(bits) + firstbitlow(bits) + reversebits(bits);
    bits += (bits >> shift) & 0xFF;
    bits = (bits & ~0xF0u) | ((sel << 4) & 0xF0u);
    float h = f16tof32(f32tof16(r.y));
    double d = dk * (double)r.z + 1.0;
    float2 sc2; sincos(r.w, sc2.x, sc2.y);
    uint q = id / 7, m = id % 7;
    float4 e = EvaluateAttributeAtSample(c, 1) + EvaluateAttributeSnapped(c, int2(1, 1)) + EvaluateAttributeCentroid(c);
    return r + float4(bits, h, (float)d, bw) + float4(sc2, q, m) + e + GetRenderTargetSamplePosition(si).xyxy;
}
