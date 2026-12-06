// Geometry: a point made a quad.
cbuffer C : register(b0) { float4x4 vp; float size; };
struct GIn { float4 pos : POSITION; float4 col : COLOR; };
struct GOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR; };
[maxvertexcount(4)]
void main(point GIn p[1], inout TriangleStream<GOut> s) {
    for (int i = 0; i < 4; i++) {
        GOut o;
        float2 c = float2(i & 1, i >> 1);
        o.pos = mul(p[0].pos + float4((c - 0.5) * size, 0, 0), vp);
        o.uv = c, o.col = p[0].col;
        s.Append(o);
    }
    s.RestartStrip();
}
