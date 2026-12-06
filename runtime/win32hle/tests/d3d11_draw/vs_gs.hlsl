// Before a geometry shader: a point's position and colour. The colour comes as B, G, R, A bytes
// (B8G8R8A8_UNORM), the offset once per instance.
struct VIn { float3 pos : POSITION; float4 col : COLOR; float4 off : INSTOFS; };
struct VOut { float4 pos : POSITION; float4 col : COLOR; };
VOut main(VIn v) {
    VOut o;
    o.pos = float4(v.pos + v.off.xyz, 1.0);
    o.col = v.col;
    return o;
}
