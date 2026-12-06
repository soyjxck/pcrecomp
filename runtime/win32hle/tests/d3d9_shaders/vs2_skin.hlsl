float4x3 bones[60]; float4x4 vp;
struct VSOut { float4 pos : POSITION; float2 uv : TEXCOORD0; float4 col : COLOR0; };
VSOut main(float4 p : POSITION, float4 w : BLENDWEIGHT, float4 idx : BLENDINDICES, float2 uv : TEXCOORD0) {
  VSOut o; int4 i = D3DCOLORtoUBYTE4(idx); float3 s = mul(p, bones[i.x]) * w.x + mul(p, bones[i.y]) * w.y + mul(p, bones[i.z]) * w.z;
  o.pos = mul(float4(s, 1), vp); o.uv = uv; o.col = frac(p) ; o.col.w = sign(p.x) + exp2(p.y) + log2(abs(p.z) + 1) + pow(abs(p.w), 2.2); return o; }
