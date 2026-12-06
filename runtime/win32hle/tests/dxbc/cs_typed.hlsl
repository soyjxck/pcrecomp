// Typed buffers: read as texels, written as an image, an atomic on one, their size.
Buffer<float4> src : register(t0);
Buffer<uint> idx : register(t1);
RWBuffer<float4> dst : register(u0);
RWBuffer<uint> counts : register(u1);
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint n;
    src.GetDimensions(n);
    if (id.x >= n) return;
    dst[id.x] = src[idx[id.x]] * 2.0;
    uint old;
    InterlockedAdd(counts[0], 1, old);
}
