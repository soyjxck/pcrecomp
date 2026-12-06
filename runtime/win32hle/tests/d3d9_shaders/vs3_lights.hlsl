float4x4 wvp; float4x4 world; float4 lightPos[8]; float4 lightCol[8]; int nLights; bool useFog; float4 fogParams;
struct VSOut { float4 pos : POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; float3 n : TEXCOORD1; float fog : FOG; };
VSOut main(float4 p : POSITION, float3 n : NORMAL, float2 uv : TEXCOORD0, float4 c : COLOR0) {
  VSOut o; o.pos = mul(p, wvp); float3 wp = mul(p, world).xyz; float3 wn = normalize(mul(n, (float3x3)world));
  float3 acc = 0; [loop] for (int i = 0; i < nLights; i++) { float3 l = lightPos[i].xyz - wp; float d = length(l); acc += lightCol[i].rgb * saturate(dot(wn, l / d)) / (1 + d * lightPos[i].w); }
  o.col = float4(acc, 1) * c; o.uv = uv; o.n = wn;
  o.fog = useFog ? saturate((fogParams.y - o.pos.z) / (fogParams.y - fogParams.x)) : 1; return o; }
