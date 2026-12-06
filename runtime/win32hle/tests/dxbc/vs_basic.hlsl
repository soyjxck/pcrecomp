// Constant buffers, input and output semantics, matrix math, an array indexed at run time.
cbuffer Frame : register(b0) { float4x4 world_view_proj; float4 tint; float4 bones[32]; };
struct VIn { float3 pos : POSITION; float3 n : NORMAL; float2 uv : TEXCOORD0; uint bone : BLENDINDICES; };
struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; float fog : FOG; };
VOut main(VIn v, uint id : SV_VertexID) {
    VOut o;
    float3 p = v.pos + bones[v.bone].xyz;
    o.pos = mul(float4(p, 1.0), world_view_proj);
    o.uv = v.uv * (id & 1 ? 2.0 : 1.0);
    o.col = tint * saturate(dot(normalize(v.n), float3(0.3, 0.5, 0.8)));
    o.fog = length(o.pos.xyz) * 0.01;
    return o;
}
