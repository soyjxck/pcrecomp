// A texture times the colour and a constant from a dynamic buffer.
Texture2D tex : register(t0);
SamplerState smp : register(s0);
cbuffer P : register(b2) { float4 scale; };
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 col : COLOR) : SV_Target {
    return tex.Sample(smp, uv) * col * scale;
}
