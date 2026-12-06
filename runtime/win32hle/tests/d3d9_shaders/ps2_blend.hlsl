sampler2D base : register(s0); sampler2D detail : register(s1); samplerCUBE env : register(s2); float4 tint; float4 params;
float4 main(float2 uv : TEXCOORD0, float3 n : TEXCOORD1, float4 col : COLOR0) : COLOR0 {
  float4 b = tex2D(base, uv); float4 d = tex2D(detail, uv * 4); float4 e = texCUBE(env, n);
  float4 r = lerp(b * d * 2, e, params.x) * col * tint; r.rgb = r.a > 0.5 ? r.rgb : r.bgr; clip(r.a - params.y);
  return float4(r.rgb, dot(n, float3(0.3, 0.6, 0.1)) * 0.5 + 0.5); }
