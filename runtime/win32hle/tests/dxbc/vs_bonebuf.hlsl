// Skinning from a typed buffer of bone rows (three float4 a bone).
Buffer<float4> bones : register(t0);
float4 main(float3 p : POSITION, uint b : BLENDINDICES) : SV_Position {
    float4 q = float4(p, 1.0);
    return float4(dot(bones[b * 3], q), dot(bones[b * 3 + 1], q), dot(bones[b * 3 + 2], q), 1.0);
}
