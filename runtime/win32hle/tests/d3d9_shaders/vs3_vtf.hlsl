// Vertex texture fetch: a height map and a wind map move each vertex (shader model 3 has four vertex samplers).
sampler2D height : register(s0);
sampler2D wind : register(s1);
float4x4 wvp : register(c0);
struct VOut { float4 pos : POSITION; float2 uv : TEXCOORD0; float4 col : COLOR0; };
VOut main(float4 p : POSITION, float2 uv : TEXCOORD0) {
    VOut o;
    float h = tex2Dlod(height, float4(uv, 0, 0)).r;
    float2 w = tex2Dlod(wind, float4(uv * 0.5, 0, 1)).xy;
    o.pos = mul(p + float4(w.x, h, w.y, 0), wvp);
    o.uv = uv;
    o.col = float4(h, h, h, 1);
    return o;
}
