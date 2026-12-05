// Analytical sky radiance and background rendering.
// Included by Forward.hlsl; shared bindings and entry points remain unchanged.

// Analytical sky radiance: no LUTs, raymarching, or environment textures.
// Blur the gradient and solar lobe analytically for rough reflections.
float3 SkyRadiance(float3 dir, float3 sunDir, float blur)
{
    float h = saturate(dir.y);
    float3 upper = lerp(gSkyHorizon.rgb, gSkyZenith.rgb, h * (2.0f - h));
    float3 sky = lerp(upper, gSkyGround.rgb, saturate(-dir.y * 3.0f));
    sky = lerp(sky, (gSkyZenith.rgb + gSkyHorizon.rgb + gSkyGround.rgb) * (1.0f / 3.0f), blur);
    float s = saturate(dot(dir, sunDir));
    float s2 = s * s;
    float s4 = s2 * s2;
    float s8 = s4 * s4;
    float s16 = s8 * s8;
    return sky + gSkySun.rgb * (gSkyParams.w * lerp(s16, s4 * 0.25f, blur));
}

struct SkyVSOut
{
    float4 pos : SV_Position;
    float3 ray : TEXCOORD0;
};
SkyVSOut VSSky(uint id : SV_VertexID)
{
    float2 uv = float2((id << 1u) & 2u, id & 2u);
    float2 ndc = uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f);
    SkyVSOut o;
    o.pos = float4(ndc, 1.0f, 1.0f);
    o.ray = gSkyForward.xyz + ndc.x * gSkyRight.xyz + ndc.y * gSkyUp.xyz;
    return o;
}

[earlydepthstencil]
float4 PSSky(SkyVSOut i) : SV_Target
{
    float3 dir = normalize(i.ray);
    float3 sun = -gLightDir;
    float3 sky = SkyRadiance(dir, sun, 0.0f);
    // Small visual sun disk; direct GGX already represents the solar specular lobe.
    float c = dot(dir, sun);
    float aa = max(fwidth(c), 0.000002f);
    float disk = smoothstep(0.99996f - aa, 0.99996f + aa, c);
    return float4(sky + gSkySun.rgb * (gSkySun.w * disk), 1.0f);
}
