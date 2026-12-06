// Compute: typed and raw UAVs, every kind of atomic, an append buffer, group ids.
RWTexture2D<uint> grid : register(u0);
RWByteAddressBuffer raw : register(u1);
AppendStructuredBuffer<uint2> found : register(u2);
RWBuffer<float> fb : register(u3);
groupshared uint counts[16];
[numthreads(8, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint3 id : SV_DispatchThreadID) {
    if (tid.x == 0 && tid.y == 0) counts[gid.x & 15] = 0;
    GroupMemoryBarrierWithGroupSync();
    uint v = grid[id.xy], old;
    InterlockedMax(counts[v & 15], v);
    InterlockedCompareExchange(counts[(v >> 4) & 15], 0, 1, old);
    if (tid.x == 1) InterlockedCompareStore(counts[gid.y & 15], 5, 6);
    raw.InterlockedOr(4, v);
    raw.InterlockedExchange(8, v, old);
    raw.Store2(16 + 8 * (id.x & 63), uint2(v, old));
    uint2 x = raw.Load2(16);
    if ((v & 255) == 7) found.Append(id.xy + x);
    fb[id.x] = fb[id.y] + 1.0;
    DeviceMemoryBarrier();
    grid[id.xy] = v + counts[tid.x & 15];
}
