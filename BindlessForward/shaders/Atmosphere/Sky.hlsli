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

// Cube capture uses the same cloud shader, without the visual sun disk.
// Direct GGX already supplies the solar specular highlight.
struct EnvironmentVSOut
{
    float4 pos : SV_Position;
    float2 ndc : TEXCOORD0;
    nointerpolation uint face : TEXCOORD1;
};
EnvironmentVSOut VSEnvironment(uint id : SV_VertexID)
{
    EnvironmentVSOut o;
    float2 uv = float2((id << 1u) & 2u, id & 2u);
    o.ndc = uv * float2(2.f,-2.f) + float2(-1.f,1.f);
    o.pos = float4(o.ndc,0.f,1.f);
    o.face = gDraw.shadowCascade;
    return o;
}
struct EnvironmentArrayVSOut
{
    float4 pos : SV_Position;
    float2 ndc : TEXCOORD0;
    nointerpolation uint face : TEXCOORD1;
    uint slice : SV_RenderTargetArrayIndex;
};
EnvironmentArrayVSOut VSEnvironmentArray(uint id : SV_VertexID, uint face : SV_InstanceID)
{
    EnvironmentArrayVSOut o;
    float2 uv = float2((id << 1u) & 2u, id & 2u);
    o.ndc = uv * float2(2.f,-2.f) + float2(-1.f,1.f);
    o.pos = float4(o.ndc,0.f,1.f);
    o.face = face;
    o.slice = face;
    return o;
}
float3 EnvironmentDirection(float2 p, uint face)
{
    if (face == 0) return float3(1,p.y,-p.x);
    if (face == 1) return float3(-1,p.y,p.x);
    if (face == 2) return float3(p.x,1,-p.y);
    if (face == 3) return float3(p.x,-1,p.y);
    if (face == 4) return float3(p.x,p.y,1);
    return float3(-p.x,p.y,-1);
}
float3 EnvironmentRadiance(float3 dir)
{
    return ApplyClouds(SkyRadiance(dir,-gLightDir,0.f),dir,-gLightDir);
}
float4 PSEnvironment(EnvironmentVSOut i) : SV_Target
{
    float3 d = normalize(EnvironmentDirection(i.ndc,i.face));
    uint mip = gDraw.materialIndex;
    if (mip == 0) return float4(EnvironmentRadiance(d),1.f);
    // Approximate angular convolution; not a full GGX importance-sampled filter.
    float3 t = normalize(cross(abs(d.y) < .99f ? float3(0,1,0) : float3(1,0,0),d));
    float3 b = cross(d,t);
    float spread = float(mip) * .17f;
    float3 c = EnvironmentRadiance(d)*.25f;
    c += EnvironmentRadiance(normalize(d+t*spread))*.1875f;
    c += EnvironmentRadiance(normalize(d-t*spread))*.1875f;
    c += EnvironmentRadiance(normalize(d+b*spread))*.1875f;
    c += EnvironmentRadiance(normalize(d-b*spread))*.1875f;
    return float4(c,1.f);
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
    sky += gSkySun.rgb * (gSkySun.w * disk);
    return float4(ApplyClouds(sky, dir, sun), 1.0f);
}
