// Textures and samplers, loops, branches, switch, integer math, discard, two targets.
Texture2D albedo : register(t0);
Texture2DArray layers : register(t1);
TextureCube env : register(t2);
SamplerState lin : register(s0);
SamplerComparisonState shadow : register(s1);
Texture2D<float> depth : register(t3);
cbuffer Light : register(b1) { float4 dir; int count; uint mode; float4 kernel[8]; };
struct PIn { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; float fog : FOG; };
struct POut { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };
POut main(PIn i, bool front : SV_IsFrontFace) {
    POut o;
    float4 a = albedo.Sample(lin, i.uv) * i.col;
    if (a.a < 0.1) discard;
    float4 sum = 0;
    [loop] for (int k = 0; k < count; k++) sum += layers.SampleLevel(lin, float3(i.uv, k), 0) * kernel[k & 7];
    switch (mode) {
    case 0: sum *= 2; break;
    case 1: sum = env.Sample(lin, dir.xyz); break;
    default: sum = float4(asfloat(asuint(sum.x) ^ 0x80000000u), sum.yzw); break;
    }
    float s = depth.SampleCmpLevelZero(shadow, i.uv, i.pos.z);
    uint w, h; albedo.GetDimensions(w, h);
    o.c0 = lerp(a, sum, i.fog) * s * (front ? 1 : 0.5);
    o.c1 = float4(ddx(i.uv), ddy(i.uv)) + float4(w, h, 0, 0) / albedo.Load(int3(i.pos.xy, 0));
    return o;
}
