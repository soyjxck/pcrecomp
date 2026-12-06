// A shadow map read through hardware comparison (projected and at a level), beside an ordinary texture.
sampler2D shadowmap : register(s0);
sampler2D albedo : register(s1);
float4 main(float4 sc : TEXCOORD0, float2 uv : TEXCOORD1) : COLOR {
    float lit = tex2Dproj(shadowmap, sc).r;
    float lit2 = tex2Dlod(shadowmap, float4(sc.xyz / sc.w, 0)).r;
    return tex2D(albedo, uv) * lit * lit2;
}
