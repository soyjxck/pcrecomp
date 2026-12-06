// Geometry: two output streams and instancing.
struct GIn { float4 pos : POSITION; };
struct GOut { float4 pos : SV_Position; uint layer : SV_RenderTargetArrayIndex; };
struct SOut { float4 pos : POSITION; };
[maxvertexcount(3)] [instance(2)]
void main(triangle GIn t[3], uint inst : SV_GSInstanceID, inout PointStream<GOut> a, inout PointStream<SOut> b) {
    for (int i = 0; i < 3; i++) {
        GOut o; o.pos = t[i].pos; o.layer = inst; a.Append(o);
        SOut q; q.pos = t[i].pos * 2; b.Append(q);
    }
}
