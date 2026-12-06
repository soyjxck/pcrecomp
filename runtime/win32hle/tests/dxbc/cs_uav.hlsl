// Compute: structured and raw buffers, a typed UAV, groupshared memory, atomics, barriers.
struct Particle { float3 p; float3 v; uint flags; };
RWStructuredBuffer<Particle> parts : register(u0);
RWByteAddressBuffer counters : register(u1);
RWTexture2D<float4> image : register(u2);
StructuredBuffer<float4> forces : register(t0);
groupshared float4 shared_f[64];
cbuffer Step : register(b0) { float dt; uint n; };
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    shared_f[gi] = forces[gi];
    GroupMemoryBarrierWithGroupSync();
    if (id.x >= n) return;
    Particle q = parts[id.x];
    q.v += shared_f[(gi + 1) & 63].xyz * dt;
    q.p += q.v * dt;
    parts[id.x] = q;
    uint old;
    counters.InterlockedAdd(0, 1, old);
    image[uint2(id.x & 255, id.x >> 8)] = float4(q.p, asfloat(old));
}
