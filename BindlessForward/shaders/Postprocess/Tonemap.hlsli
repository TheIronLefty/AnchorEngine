// HDR-to-display tonemapping and full-screen triangle.
// Included by Forward.hlsl; shared bindings and entry points remain unchanged.

// ACES Filmic fit (Krzysztof Narkowicz), not the full ACES RRT/ODT.
// Linear Rec.709 input/output; the sRGB RTV performs display encoding.
Texture2D<float4> gHdrScene : register(t0, space4);
cbuffer TonemapSettings : register(b2)
{
    float gACESEnabled;
    float gExposureEV;
};
float4 VSTonemap(uint vid : SV_VertexID) : SV_Position
{
    float2 uv = float2((vid << 1) & 2, vid & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float3 ACESFilm(float3 x)
{
    const float a = 2.51f;
    const float b = 0.03f;
    const float c = 2.43f;
    const float d = 0.59f;
    const float e = 0.14f;
    return saturate((x * (a * x + b)) / (x * (c * x + d) + e));
}

float4 PSTonemap(float4 pos : SV_Position) : SV_Target
{
    float3 hdr = max(gHdrScene.Load(int3(int2(pos.xy), 0)).rgb, 0.0f);
    hdr = min(hdr * exp2(clamp(gExposureEV, -6.0f, 6.0f)), 65504.0f);
    [branch] if (gACESEnabled > 0.5f) hdr = ACESFilm(hdr);
    return float4(saturate(hdr), 1.0f); // sRGB RTV encodes exactly once.
}
