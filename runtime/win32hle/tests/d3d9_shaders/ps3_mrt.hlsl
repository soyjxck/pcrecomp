// Two render targets, and a cube and a volume texture beside a 2D one.
sampler2D base : register(s0);
samplerCUBE env : register(s1);
sampler3D grade : register(s2);
struct PS_OUT { float4 c0 : COLOR0; float4 c1 : COLOR1; };
PS_OUT main(float4 uv : TEXCOORD0, float3 n : TEXCOORD1) {
    PS_OUT o;
    float4 b = tex2D(base, uv.xy);
    float4 e = texCUBE(env, normalize(n));
    o.c0 = float4(tex3D(grade, saturate(b.rgb * e.rgb)).rgb, b.a);
    o.c1 = float4(n * 0.5 + 0.5, 1.0);
    return o;
}
