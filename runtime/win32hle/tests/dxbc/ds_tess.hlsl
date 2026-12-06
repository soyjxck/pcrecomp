// Domain: a triangle's point from its corners.
struct CP { float3 p : POSITION; float2 uv : TEXCOORD0; };
struct PC { float edge[3] : SV_TessFactor; float inside : SV_InsideTessFactor; float3 mid : MIDPOINT; };
cbuffer D : register(b0) { float4x4 vp; };
struct DOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
[domain("tri")]
DOut main(PC pc, float3 b : SV_DomainLocation, const OutputPatch<CP, 3> cp) {
    DOut o;
    float3 p = cp[0].p * b.x + cp[1].p * b.y + cp[2].p * b.z + pc.mid * 0.1;
    o.pos = mul(float4(p, 1), vp);
    o.uv = cp[0].uv * b.x + cp[1].uv * b.y + cp[2].uv * b.z;
    return o;
}
