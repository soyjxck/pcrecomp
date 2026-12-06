// Twelve samplers in one pixel shader (shader model 3 has sixteen): ten 2D, a cube, a volume.
sampler2D s[10] : register(s0);
samplerCUBE env : register(s10);
sampler3D vol : register(s11);
float4 main(float2 uv : TEXCOORD0, float3 n : TEXCOORD1) : COLOR {
    float4 sum = 0;
    [unroll] for (int i = 0; i < 10; i++) sum += tex2D(s[i], uv * (i + 1));
    return sum * texCUBE(env, n) + tex3D(vol, n);
}
