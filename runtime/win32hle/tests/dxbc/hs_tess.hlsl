// Hull: patch constants and control points.
struct CP { float3 p : POSITION; float2 uv : TEXCOORD0; };
struct PC { float edge[3] : SV_TessFactor; float inside : SV_InsideTessFactor; float3 mid : MIDPOINT; };
cbuffer T : register(b0) { float amount; };
PC patch_main(InputPatch<CP, 3> ip, uint pid : SV_PrimitiveID) {
    PC o;
    for (int i = 0; i < 3; i++) o.edge[i] = amount * (1 + (pid & 1));
    o.inside = amount;
    o.mid = (ip[0].p + ip[1].p + ip[2].p) / 3;
    return o;
}
[domain("tri")] [partitioning("fractional_odd")] [outputtopology("triangle_cw")] [outputcontrolpoints(3)]
[patchconstantfunc("patch_main")] [maxtessfactor(32.0)]
CP main(InputPatch<CP, 3> ip, uint i : SV_OutputControlPointID) {
    CP o = ip[i];
    o.p *= 1.0 + amount * 0.01;
    return o;
}
