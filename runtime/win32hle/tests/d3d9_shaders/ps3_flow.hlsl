sampler2D tex : register(s0); sampler3D vol : register(s1); float4 kernel[16]; int taps; bool doBlur; float4 params;
float4 main(float2 uv : TEXCOORD0, float4 vp : VPOS, float face : VFACE, float3 w : TEXCOORD1) : COLOR0 {
  float4 acc = 0;
  [branch] if (doBlur) { [loop] for (int i = 0; i < taps; i++) { acc += tex2Dlod(tex, float4(uv + kernel[i].xy, 0, kernel[i].z)) * kernel[i].w; } }
  else { acc = tex2Dgrad(tex, uv, ddx(uv) * 2, ddy(uv) * 2); }
  [branch] if (acc.a < params.x) discard;
  acc.rgb += tex3D(vol, w).rgb * (face > 0 ? 1 : 0.5);
  acc.rg += frac(vp.xy * params.zw);
  return acc; }
