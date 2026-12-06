sampler2D t0 : register(s0); float4 a; float4 b;
float4 main(float2 uv : TEXCOORD0, float4 c : COLOR0) : COLOR0 {
  float4 x = tex2Dproj(t0, float4(uv, 1, c.w)); float4 y = tex2Dbias(t0, float4(uv, 0, a.w));
  [flatten] if (x.r > a.x) x.g = y.b; else x.b = rcp(y.r + 1e-3);
  return x * rsqrt(abs(b) + 1) + float4(sin(b.x), cos(b.y), 0, 0); }
