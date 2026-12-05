// Forward.hlsl - bindless forward shader (SM 5.1, compiled at runtime with FXC).
//
// Everything the draw needs is reached through indices:
//   * geometry : mesh primitives share large raw geometry pages in gBuffers[]; each draw supplies a page index
//                and byte offset. Vertices are pulled by SV_VertexID; each primitive retains its own index buffer.
//   * materials: one StructuredBuffer, indexed by the draw's materialIndex.
//   * textures : gTextures[], indexed by the material's albedoSlot.
// Per draw the CPU sends 20 root constants (world matrix + geometry page/byte offset/material).

struct PerDraw
{
    row_major float4x4 world;
    uint vbIndex;           // shared geometry page index into gBuffers[]
    uint vertexByteOffset;  // start of this primitive's vertices inside the page
    uint materialIndex;     // index into gMaterials
    uint shadowCascade; // unused by the main pass
};
ConstantBuffer<PerDraw> gDraw : register(b0);

cbuffer Frame : register(b1)
{
    row_major float4x4 gViewProj;
    float3 gCamPos;     float gGlassReflections;
    float3 gLightDir;   float gLightIntensity; // direction light rays travel + direct-light multiplier
    float3 gLightColor; float gAmbient;
    row_major float4x4 gShadowMatrices[4];
    float4 gShadowSplits;
    float4 gShadowDepthPerTexel;
    float4 gShadowParams; // inv resolution, depth bias, slope bias, strength
    uint gShadowCascadeCount; uint gShadowFilterMode; float gShadowBlend; float gShadowFade;
    float4 gSkyZenith, gSkyHorizon, gSkyGround, gSkySun;
    float4 gSkyParams;
    float4 gSkyRight, gSkyUp, gSkyForward;
};

struct Material
{
    float4 baseColorFactor;
    float3 emissiveFactor; float metallicFactor;
    float roughnessFactor; float normalScale; float occlusionStrength; float alphaCutoff;
    uint baseColorTexture; uint metallicRoughnessTexture; uint normalTexture; uint emissiveTexture;
    uint occlusionTexture; uint alphaMode; uint _pad0; uint _pad1;
};

StructuredBuffer<Material> gMaterials   : register(t0, space0);
Texture2D                  gTextures[256] : register(t0, space1);
ByteAddressBuffer          gBuffers[256]  : register(t0, space2);
SamplerState               gSampler     : register(s0);
Texture2DArray<float>      gShadowMap   : register(t0, space3);
SamplerComparisonState     gShadowPCF   : register(s1);
SamplerComparisonState     gShadowPoint : register(s2);

struct VSOut
{
    float4 pos      : SV_Position;
    float3 worldPos : TEXCOORD0;
    float3 normal   : TEXCOORD1;
    float2 uv       : TEXCOORD2;
};

static const uint kVertexStride = 20; // float3 position, packed snorm10 normal, packed half2 UV
static const uint kFlatNormalTexture = 1;

float DecodeSnorm10(uint bits)
{
    // Sign-extend a 10-bit two's-complement value, then convert SNORM to float.
    int signedValue = (int)(bits << 22) >> 22;
    return max((float)signedValue * (1.0f / 511.0f), -1.0f);
}

float3x3 NormalMatrix(float3x3 m)
{
    // Inverse-transpose for row-vector transforms, including non-uniform node scale.
    float3 c0 = cross(m[1], m[2]);
    float3 c1 = cross(m[2], m[0]);
    float3 c2 = cross(m[0], m[1]);
    float det = dot(m[0], c0);
    if (abs(det) < 1e-8f) return m;
    return float3x3(c0, c1, c2) / det;
}

// Identical clip-space expression in depth and shading VS. Prevent reassociation.
float4 CameraWorldPosition(float3 pos)
{
    precise float4 wp = mul(float4(pos, 1.0f), gDraw.world);
    return wp;
}

float4 CameraClipPosition(float4 wp)
{
    precise float4 cp = mul(wp, gViewProj);
    return cp;
}

VSOut VSMain(uint vid : SV_VertexID)
{
    // 20-byte vertex: 12-byte position, 4-byte snorm10 normal, 4-byte half2 UV.
    // The first load returns position.xyz + packed normal; the second returns UV.
    // SV_VertexID remains local to this primitive's index buffer. Add its packed-page byte offset.
    uint base = gDraw.vertexByteOffset + vid * kVertexStride;

    ByteAddressBuffer vb = gBuffers[gDraw.vbIndex];
    uint4 a = vb.Load4(base);
    uint packedUV = vb.Load(base + 16);

    float3 pos = asfloat(a.xyz);
    float3 normal = float3(
        DecodeSnorm10(a.w & 0x3FFu),
        DecodeSnorm10((a.w >> 10) & 0x3FFu),
        DecodeSnorm10((a.w >> 20) & 0x3FFu));
    float2 uv = float2(
        f16tof32(packedUV & 0xFFFFu),
        f16tof32(packedUV >> 16));

    float4 wp = CameraWorldPosition(pos);

    VSOut o;
    o.pos      = CameraClipPosition(wp);
    o.worldPos = wp.xyz;
    o.normal   = mul(normal, NormalMatrix((float3x3)gDraw.world));
    o.uv       = uv;
    return o;
}

// Depth-only shadow pass uses the same packed geometry and per-primitive indices.
struct ShadowVSOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

float4 VSDepthOpaque(uint vid : SV_VertexID) : SV_Position
{
    uint base = gDraw.vertexByteOffset + vid * kVertexStride;
    return CameraClipPosition(CameraWorldPosition(asfloat(gBuffers[gDraw.vbIndex].Load3(base))));
}

ShadowVSOut VSDepthMask(uint vid : SV_VertexID)
{
    uint base = gDraw.vertexByteOffset + vid * kVertexStride;
    ByteAddressBuffer vb = gBuffers[gDraw.vbIndex];
    ShadowVSOut o;
    o.pos = CameraClipPosition(CameraWorldPosition(asfloat(vb.Load3(base))));
    uint packedUV = vb.Load(base + 16);
    o.uv = float2(f16tof32(packedUV & 0xFFFFu), f16tof32(packedUV >> 16));
    return o;
}

float4 VSShadowOpaque(uint vid : SV_VertexID) : SV_Position
{
    uint base = gDraw.vertexByteOffset + vid * kVertexStride;
    ByteAddressBuffer vb = gBuffers[gDraw.vbIndex];
    float3 pos = asfloat(vb.Load3(base));
    return mul(mul(float4(pos, 1.0f), gDraw.world), gShadowMatrices[gDraw.shadowCascade]);
}

ShadowVSOut VSShadow(uint vid : SV_VertexID)
{
    uint base = gDraw.vertexByteOffset + vid * kVertexStride;
    ByteAddressBuffer vb = gBuffers[gDraw.vbIndex];
    float3 pos = asfloat(vb.Load3(base));
    uint packedUV = vb.Load(base + 16);
    ShadowVSOut o;
    o.pos = mul(mul(float4(pos, 1.0f), gDraw.world), gShadowMatrices[gDraw.shadowCascade]);
    o.uv = float2(f16tof32(packedUV & 0xFFFFu), f16tof32(packedUV >> 16));
    return o;
}

void PSShadowMask(ShadowVSOut i)
{
    Material m = gMaterials[gDraw.materialIndex];
    float alpha = m.baseColorFactor.a * gTextures[m.baseColorTexture].Sample(gSampler, i.uv).a;
    clip(alpha - m.alphaCutoff);
}

float SampleShadowCascade(uint cascade, float3 worldPos, float geometricNdotL)
{
    float4 clipPos = mul(float4(worldPos, 1.0f), gShadowMatrices[cascade]);
    float3 shadow = clipPos.xyz / clipPos.w;
    float2 uv = shadow.xy * float2(0.5f, -0.5f) + 0.5f;
    if (any(uv < 0.0f) || any(uv > 1.0f) || shadow.z < 0.0f || shadow.z > 1.0f)
        return 1.0f;

    // Approximate receiver slope in texel units; use geometric, not normal-mapped N.
    float cosine = saturate(geometricNdotL);
    float slope = min(sqrt(max(0.0f, 1.0f - cosine*cosine)) / max(cosine, 0.1f), 4.0f);
    float bias = (gShadowParams.y + gShadowParams.z * slope) * gShadowDepthPerTexel[cascade];
    float refDepth = shadow.z - bias;
    [branch] if (gShadowFilterMode == 0u)
        return gShadowMap.SampleCmpLevelZero(gShadowPoint, float3(uv, cascade), refDepth);
    [branch] if (gShadowFilterMode == 1u)
        return gShadowMap.SampleCmpLevelZero(gShadowPCF, float3(uv, cascade), refDepth);

    // Exact separable 6x6 tent PCF using nine bilinear comparison lookups.
    // Pair adjacent texels and place each sample at their weighted centroid.
    // Unlike a fixed two-texel stride, this preserves continuous sub-texel weights.
    float invRes = gShadowParams.x;
    float2 texelPos = uv / invRes - 0.5f;
    float2 base = floor(texelPos);
    float2 f = frac(texelPos);
    // Six 1D weights at indices [-2,-1,0,1,2,3]:
    // [1-f, 2-f, 3-f, 2+f, 1+f, f]. Sum = 9 on either axis.
    float3 wx = float3(3.0f - 2.0f*f.x, 5.0f, 1.0f + 2.0f*f.x);
    float3 wy = float3(3.0f - 2.0f*f.y, 5.0f, 1.0f + 2.0f*f.y);
    float3 ox = float3(2.0f - f.x, 2.0f + f.x, f.x) / wx;
    float3 oy = float3(2.0f - f.y, 2.0f + f.y, f.y) / wy;
    float3 sx = (base.x + float3(-2.0f, 0.0f, 2.0f) + ox + 0.5f) * invRes;
    float3 sy = (base.y + float3(-2.0f, 0.0f, 2.0f) + oy + 0.5f) * invRes;
    float visibility = 0.0f;
    [unroll] for (int y = 0; y < 3; ++y)
    {
        [unroll] for (int x = 0; x < 3; ++x)
        {
            float pcf = gShadowMap.SampleCmpLevelZero(gShadowPCF, float3(sx[x], sy[y], cascade), refDepth);
            visibility += wx[x] * wy[y] * pcf;
        }
    }
    return visibility * (1.0f / 81.0f);
}

float DirectionalShadow(float3 worldPos, float geometricNdotL)
{
    [branch] if (gShadowCascadeCount == 0u) return 1.0f;
    // Perspective projection clip.w equals positive LH camera-space Z.
    float viewDepth = mul(float4(worldPos, 1.0f), gViewProj).w;
    uint last = gShadowCascadeCount - 1u;
    float maxDepth = gShadowSplits[last];
    [branch] if (viewDepth >= maxDepth) return 1.0f;
    uint cascade = 0u;
    [unroll] for (uint c = 0u; c < 3u; ++c)
        if (c < last && viewDepth > gShadowSplits[c]) cascade = c + 1u;
    float visibility = SampleShadowCascade(cascade, worldPos, geometricNdotL);
    [branch] if (cascade < last && gShadowBlend > 0.0f)
    {
        float prev = cascade > 0u ? gShadowSplits[cascade - 1u] : 0.1f;
        float endDepth = gShadowSplits[cascade];
        float width = max((endDepth - prev) * gShadowBlend, 1e-5f);
        float t = saturate((viewDepth - (endDepth - width)) / width);
        [branch] if (t > 0.0f)
            visibility = lerp(visibility, SampleShadowCascade(cascade + 1u, worldPos, geometricNdotL), t);
    }
    [branch] if (gShadowFade > 0.0f)
    {
        float fadeWidth = max(maxDepth * gShadowFade, 1e-5f);
        visibility = lerp(visibility, 1.0f, saturate((viewDepth - (maxDepth - fadeWidth)) / fadeWidth));
    }
    return lerp(1.0f, visibility, gShadowParams.w);
}

// Analytical sky radiance: no LUTs, raymarching, or environment textures.
// Blur the gradient and solar lobe analytically for rough reflections.
float3 SkyRadiance(float3 dir, float3 sunDir, float blur)
{
    float h = saturate(dir.y);
    float3 upper = lerp(gSkyHorizon.rgb, gSkyZenith.rgb, h * (2.0f - h));
    float3 sky = lerp(upper, gSkyGround.rgb, saturate(-dir.y * 3.0f));
    sky = lerp(sky, (gSkyZenith.rgb + gSkyHorizon.rgb + gSkyGround.rgb) * (1.0f/3.0f), blur);
    float s = saturate(dot(dir, sunDir));
    float s2 = s*s;
    float s4 = s2*s2;
    float s8 = s4*s4;
    float s16 = s8*s8;
    return sky + gSkySun.rgb * (gSkyParams.w * lerp(s16, s4 * 0.25f, blur));
}

struct SkyVSOut { float4 pos : SV_Position; float3 ray : TEXCOORD0; };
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

float3 FresnelSchlick(float cosTheta, float3 F0)
{
    return F0 + (1.0f - F0) * pow(1.0f - saturate(cosTheta), 5.0f);
}

float DistributionGGX(float NdotH, float roughness)
{
    const float PI = 3.14159265359f;
    float a = roughness * roughness;
    float a2 = a * a;
    float d = NdotH * NdotH * (a2 - 1.0f) + 1.0f;
    return a2 / max(PI * d * d, 1e-6f);
}

float GeometrySchlickGGX(float NdotV, float roughness)
{
    float r = roughness + 1.0f;
    float k = (r * r) * 0.125f;
    return NdotV / max(NdotV * (1.0f - k) + k, 1e-6f);
}

float GeometrySmith(float NdotV, float NdotL, float roughness)
{
    return GeometrySchlickGGX(NdotV, roughness) * GeometrySchlickGGX(NdotL, roughness);
}

float3 ApplyNormalMap(float3 N, float3 worldPos, float2 uv, float3 sampleNormal)
{
    float3 dp1 = ddx(worldPos);
    float3 dp2 = ddy(worldPos);
    float2 duv1 = ddx(uv);
    float2 duv2 = ddy(uv);
    float3 T = dp1 * duv2.y - dp2 * duv1.y;
    float3 B = -dp1 * duv2.x + dp2 * duv1.x;
    T = T - N * dot(N, T);
    float tLen = length(T);
    if (tLen < 1e-8f) return N;
    T /= tLen;
    float handedness = dot(cross(N, T), B) < 0.0f ? -1.0f : 1.0f;
    B = normalize(cross(N, T)) * handedness;
    return normalize(T * sampleNormal.x + B * sampleNormal.y + N * sampleNormal.z);
}

// Compile-time variants prevent unused AO bindings even in FXC debug builds.
#ifndef ANCHOR_INDIRECT_AO
#define ANCHOR_INDIRECT_AO 0
#endif
#if ANCHOR_INDIRECT_AO != 0
float4 SA_ReadIndirect(int2 p);
int SA_IndirectMode();
#endif
float4 PSMain(VSOut i) : SV_Target
{
    const float PI = 3.14159265359f;
    Material m = gMaterials[gDraw.materialIndex];

    float4 baseSample = gTextures[m.baseColorTexture].Sample(gSampler, i.uv);
    float4 baseColor = m.baseColorFactor * baseSample;
    if (m.alphaMode == 1u) clip(baseColor.a - m.alphaCutoff); // MASK

    float4 mrSample = gTextures[m.metallicRoughnessTexture].Sample(gSampler, i.uv);
    float metallic = saturate(m.metallicFactor * mrSample.b);
    float roughness = clamp(m.roughnessFactor * mrSample.g, 0.045f, 1.0f);

    float3 geometricN = normalize(i.normal);
    float3 N = geometricN;
    if (m.normalTexture != kFlatNormalTexture)
    {
        float3 mapped = gTextures[m.normalTexture].Sample(gSampler, i.uv).xyz * 2.0f - 1.0f;
        mapped.xy *= m.normalScale;
        N = ApplyNormalMap(N, i.worldPos, i.uv, normalize(mapped));
    }

    float3 L = normalize(-gLightDir);
    float3 V = normalize(gCamPos - i.worldPos);
    float3 H = normalize(V + L);
    float NdotL = saturate(dot(N, L));
    float NdotV = max(saturate(dot(N, V)), 1e-4f);
    float NdotH = saturate(dot(N, H));
    float HdotV = saturate(dot(H, V));

    float3 albedo = baseColor.rgb;
    float3 F0 = lerp(float3(0.04f, 0.04f, 0.04f), albedo, metallic);
    float3 F = FresnelSchlick(HdotV, F0);
    float D = DistributionGGX(NdotH, roughness);
    float G = GeometrySmith(NdotV, NdotL, roughness);
    float3 specular = (D * G * F) / max(4.0f * NdotV * NdotL, 1e-4f);
    float3 diffuseWeight = (1.0f - F) * (1.0f - metallic);
    float3 diffuse = diffuseWeight * albedo / PI;

    float aoSample = gTextures[m.occlusionTexture].Sample(gSampler, i.uv).r;
    float ao = lerp(1.0f, aoSample, saturate(m.occlusionStrength));
    #if ANCHOR_INDIRECT_AO != 0
    float screenAO = 1.0f, screenSpecAO = 1.0f;
    float3 bentN = N;
    {
        float4 visibility = SA_ReadIndirect(int2(i.pos.xy));
        screenAO = saturate(visibility.x);
        int mode = SA_IndirectMode();
        #if ANCHOR_INDIRECT_AO == 2
        {
            // View-space missing-arc moment -> world-space correction. Project
            // onto the shading normal's tangent plane to preserve normal maps.
            float3 delta = visibility.y * normalize(gSkyRight.xyz) +
                           visibility.z * normalize(gSkyUp.xyz) +
                           visibility.w * normalize(gSkyForward.xyz);
            delta -= N * dot(N, delta);
            bentN = normalize(N + 2.0f * delta);
        }
        #endif
        if (mode == 2 || mode == 4 || mode == 6)
        {
            // Lagarde / Frostbite scalar approximation; perceptual roughness.
            screenSpecAO = saturate(pow(max(NdotV + screenAO, 1e-4f),
                               exp2(-16.0f * roughness - 1.0f)) - 1.0f + screenAO);
        }
        if (mode == 5) return float4(bentN * 0.5f + 0.5f, 1.0f);
        if (mode == 6) return float4(screenSpecAO, screenSpecAO, screenSpecAO, 1.0f);
    }
    float hemi = 0.5f + 0.5f * bentN.y;
    #else
    float hemi = 0.5f + 0.5f * N.y;
    #endif
    float3 ambientDiffuse = albedo * (1.0f - metallic) * hemi * (gAmbient * ao);
    float3 ambientSpecular = F0 * 0.25f * (gAmbient * ao);
    [branch] if (gSkyParams.x > 0.5f)
    {
        // Approximate hemispherical diffuse irradiance and roughness-filtered sky specular.
        float3 irradiance = lerp(gSkyGround.rgb, (gSkyZenith.rgb + gSkyHorizon.rgb)*0.5f, hemi);
        float grazing = 1.0f - NdotV;
        float grazing2 = grazing * grazing;
        float3 envF = F0 + (1.0f - F0) * (grazing2 * grazing2 * grazing);
        float3 R = reflect(-V, N);
        float3 env = SkyRadiance(R, L, roughness * roughness);
        float3 diffuseSky = irradiance * albedo * (1.0f - metallic) * (1.0f - envF) * gSkyParams.y;
        float3 specSky = env * envF * (1.0f - 0.5f * roughness) * gSkyParams.z;
        ambientDiffuse = diffuseSky * ao;
        ambientSpecular = specSky * ao;
    }
    #if ANCHOR_INDIRECT_AO != 0
    // Screen-space occlusion affects indirect light only. Material AO remains
    // independent; direct sunlight, its specular lobe and emissive are untouched.
    ambientDiffuse *= screenAO;
    ambientSpecular *= screenSpecAO;
    #endif
    float3 emissive = m.emissiveFactor * gTextures[m.emissiveTexture].Sample(gSampler, i.uv).rgb;

    float3 directRadiance = gLightColor * gLightIntensity;
    float visibility = 1.0f;
    [branch] if (NdotL > 0.0f && gLightIntensity > 0.0f)
        visibility = DirectionalShadow(i.worldPos, dot(geometricN, L));
    float3 directScale = directRadiance * (NdotL * visibility);
    float3 diffuseLighting = diffuse * directScale + ambientDiffuse;
    float3 specularLighting = specular * directScale + ambientSpecular;
    float3 color = diffuseLighting + specularLighting + emissive;
    if (m.alphaMode == 2u)
    {
        float opacity = saturate(baseColor.a);
        // Standard glTF coverage, expressed as premultiplied RGB.
        if (gGlassReflections < 0.5f)
            return float4(color * opacity, opacity);

        // Artistic dielectric glass: preserve specular reflection even at low opacity.
        // Metallic alpha remains coverage rather than dielectric transmission.
        float grazing = 1.0f - NdotV;
        float grazing2 = grazing * grazing;
        float fresnel = 0.04f + 0.96f * grazing2 * grazing2 * grazing;
        float dielectric = 1.0f - metallic;
        float reflectionWeight = lerp(opacity, 1.0f, dielectric);
        float outputAlpha = opacity + (1.0f - opacity) * fresnel * dielectric;
        return float4((diffuseLighting + emissive) * opacity +
                      specularLighting * reflectionWeight, outputAlpha);
    }
    return float4(color, 1.0f);
}

// Depth is read-only and stencil is disabled: early testing is safe even for MASK.
[earlydepthstencil]
float4 PSMainPrepass(VSOut i) : SV_Target
{
    return PSMain(i);
}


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

// Solid-angle ambient visibility. Independent implementation of the geometric
// method, inspired by the documented iMMERSE MXAO solid-angle mode.
// D3D LH camera, +Z forward. Half-resolution AO with full-resolution phase depth.
Texture2D<float> saDeviceDepth : register(t0, space5);
Texture2D<float> saLinearAtlas : register(t1, space5);
Texture2D<float> saVisibilityAtlas : register(t2, space5);
Texture2D<float> saHorizontal : register(t3, space5);
Texture2D<float4> saBentInput : register(t4, space5);
cbuffer SolidAngleConstants : register(b3)
{
    float2 saSize; float2 saTanHalf;
    float saNear; float saFar; float saRadius; float saPower;
    float saStrength; float saFade; float saQuality; float saFilterRadius;
    float saDistanceScale; float saDebug; float2 saPad;
};
static const float SA_PI = 3.14159265359f;
int2 SA_Size() { return int2(saSize); }
int2 SA_Tile() { return (SA_Size() + 3) / 4; }
int2 SA_HalfSize() { return (SA_Size()+1)/2; }
int2 SA_AOTile() { return (SA_HalfSize()+3)/4; }
int2 SA_AOAtlas(int2 p) { return (p % 4)*SA_AOTile()+p/4; }
int2 SA_AOScreen(int2 a) { return (a % SA_AOTile())*4+a/SA_AOTile(); }
bool SA_HalfInside(int2 p) { return all(p>=0) && all(p<SA_HalfSize()); }
int2 SA_Representative(int2 p) { return min(p*2,SA_Size()-1); }
bool SA_Inside(int2 p) { return all(p >= 0) && all(p < SA_Size()); }
int2 SA_Clamp(int2 p) { return clamp(p, int2(0,0), SA_Size()-1); }
int2 SA_Atlas(int2 p) { return (p % 4) * SA_Tile() + p / 4; }
int2 SA_Screen(int2 a) { return (a % SA_Tile()) * 4 + a / SA_Tile(); }
float SA_Z(int2 p) { return saLinearAtlas.Load(int3(SA_Atlas(SA_Clamp(p)),0)); }
float3 SA_Position(int2 p, float z)
{
    float2 uv = (float2(p)+0.5f)/saSize;
    return float3((uv*float2(2,-2)+float2(-1,1))*saTanHalf*z,z);
}
float SA_EvaluateDepth(int2 atlasPixel)
{
    int2 p=SA_Screen(atlasPixel);
    if (!SA_Inside(p)) return saFar;
    float d=saDeviceDepth.Load(int3(p,0));
    return d >= 1.0f ? saFar : saNear / max(1.0f-d*(1.0f-saNear/saFar),1e-8f);
}
float4 PSSolidDepth(float4 pos:SV_Position):SV_Target
{
    return SA_EvaluateDepth(int2(pos.xy));
}
float3 SA_Normal(int2 p,float3 center,float3 viewDir)
{
    int2 l=SA_Clamp(p-int2(1,0)), r=SA_Clamp(p+int2(1,0));
    int2 u=SA_Clamp(p-int2(0,1)), b=SA_Clamp(p+int2(0,1));
    float3 dl=center-SA_Position(l,SA_Z(l)), dr=SA_Position(r,SA_Z(r))-center;
    float3 du=center-SA_Position(u,SA_Z(u)), db=SA_Position(b,SA_Z(b))-center;
    float3 dx=(p.x==0 || (p.x<SA_Size().x-1 && abs(dr.z)<abs(dl.z)))?dr:dl;
    float3 dy=(p.y==0 || (p.y<SA_Size().y-1 && abs(db.z)<abs(du.z)))?db:du;
    float3 n=cross(dx,dy); float n2=dot(n,n);
    if(n2<1e-20f) return viewDir;
    n*=rsqrt(n2); return dot(n,viewDir)<0?-n:n;
}
// Static stratification: 16 angle phases and a separate radial phase. No frame noise.
float2 SA_Phase(int2 p)
{
    uint phase=uint((p.x&3)+4*(p.y&3));
    return (float2((phase*5u+3u)&15u,(phase*9u+7u)&15u)+0.5f)/16.0f;
}
float SA_Horizon(int2 p,float3 origin,float3 viewDir,float tangentCos,float invRadius2,float bias)
{
    if(!SA_Inside(p)) return tangentCos;
    float z=SA_Z(p); if(z>=saFar) return tangentCos;
    float3 offset=SA_Position(p,z)-origin-viewDir*bias;
    float d2=dot(offset,offset);
    if(d2<1e-10f) return tangentCos;
    float candidate=dot(offset,viewDir)*rsqrt(d2);
    // Smooth distance attenuation; no hard world-space cut-off at the horizon.
    return tangentCos+max(0.0f,candidate-tangentCos)/(1.0f+d2*invRadius2);
}
float SA_EvaluateAngle(int2 atlasPixel)
{
    int2 halfPixel=SA_AOScreen(atlasPixel);
    if(!SA_HalfInside(halfPixel)) return 1;
    int2 p=SA_Representative(halfPixel);
    float z=SA_Z(p); if(z>=saFar || z>=saFade) return 1;
    float3 P=SA_Position(p,z), V=normalize(-P), N=SA_Normal(p,P,V);
    float unitsPerPixel=2.0f*saTanHalf.y*z/saSize.y;
    float R=max(saRadius,0.001f);
    // Optional distance scaling preserves the projected footprint, anchored at 5 scene units.
    if(saDistanceScale>0.5f) R*=z/5.0f;
    float projected=min(R/max(unitsPerPixel,1e-8f),length(saSize));
    if(projected<1.0f) return 1;
    float invR2=rcp(R*R), bias=min(R*0.01f,unitsPerPixel*0.5f);
    int quality=int(saQuality);
    int slices=quality==2?3:2;
    int steps=quality==0?2:(quality==1?4:8);
    float2 phase=SA_Phase(halfPixel);
    float sum=0, norm=0;
    [loop] for(int i=0;i<slices;++i)
    {
        float sn,cs; sincos(SA_PI*(float(i)+phase.x)/float(slices),sn,cs);
        float2 screenDir=float2(cs,-sn);
        float3 T=float3(cs,sn,0); T-=V*dot(T,V); T*=rsqrt(max(dot(T,T),1e-8f));
        float normalV=max(dot(N,V),0.0f), normalT=dot(N,T);
        float w=sqrt(normalV*normalV+normalT*normalT);
        if(w<1e-5f) continue;
        // Unoccluded arc in this plane spans PI; each side starts at its tangent.
        float tangent=clamp(normalT/w,-1.0f,1.0f);
        float hp=-tangent, hm=tangent;
        int2 last=int2(0,0);
        [loop] for(int j=0;j<steps;++j)
        {
            float t=(float(j)+phase.y)/float(steps);
            float distance=max(1.0f,projected*t*t);
            int2 delta=int2(round(screenDir*distance));
            if(all(delta==0) || all(delta==last)) continue;
            last=delta;
            hp=max(hp,SA_Horizon(p+delta,P,V,-tangent,invR2,bias));
            hm=max(hm,SA_Horizon(p-delta,P,V, tangent,invR2,bias));
        }
        // Uniform angular visibility rather than cosine-weighted integration.
        sum+=w*(acos(clamp(hp,-1.0f,1.0f))+acos(clamp(hm,-1.0f,1.0f)))/SA_PI;
        norm+=w;
    }
    float visibility=norm>1e-5f?saturate(sum/norm):1;
    visibility=lerp(visibility,1.0f,smoothstep(saFade*0.75f,saFade,z));
    visibility=lerp(1.0f,pow(visibility,saPower),saturate(saStrength));
    return lerp(1.0f,visibility,saturate(projected-1.0f));
}
// RGBA8: R = scalar visibility, GBA = signed directional moment correction.
// Code 128 is exactly neutral; the affine encoding makes averaging valid.
float3 SA_EncodeDelta(float3 delta) { return (128.0f+127.0f*clamp(delta,-1.0f,1.0f))/255.0f; }
float3 SA_DecodeDelta(float3 encoded) { return (255.0f*encoded-128.0f)/127.0f; }
float4 SA_BentNeutral() { return float4(1.0f,128.0f/255.0f,128.0f/255.0f,128.0f/255.0f); }
float4 SA_EvaluateBentAngle(int2 atlasPixel)
{
    int2 halfPixel=SA_AOScreen(atlasPixel);
    if(!SA_HalfInside(halfPixel)) return SA_BentNeutral();
    int2 p=SA_Representative(halfPixel);
    float z=SA_Z(p); if(z>=saFar || z>=saFade) return SA_BentNeutral();
    float3 P=SA_Position(p,z), V=normalize(-P), N=SA_Normal(p,P,V);
    float unitsPerPixel=2.0f*saTanHalf.y*z/saSize.y;
    float R=max(saRadius,0.001f);
    // Optional distance scaling preserves the projected footprint, anchored at 5 scene units.
    if(saDistanceScale>0.5f) R*=z/5.0f;
    float projected=min(R/max(unitsPerPixel,1e-8f),length(saSize));
    if(projected<1.0f) return SA_BentNeutral();
    float invR2=rcp(R*R), bias=min(R*0.01f,unitsPerPixel*0.5f);
    int quality=int(saQuality);
    int slices=quality==2?3:2;
    int steps=quality==0?2:(quality==1?4:8);
    float2 phase=SA_Phase(halfPixel);
    float sum=0, norm=0;
    float3 momentDelta=0;
    [loop] for(int i=0;i<slices;++i)
    {
        float sn, cs;
        sincos(SA_PI * (float(i) + phase.x) / float(slices), sn, cs);
        float2 screenDir=float2(cs,-sn);
        float3 T=float3(cs,sn,0); T-=V*dot(T,V); T*=rsqrt(max(dot(T,T),1e-8f));
        float normalV=max(dot(N,V),0.0f), normalT=dot(N,T);
        float w=sqrt(normalV*normalV+normalT*normalT);
        if(w<1e-5f) continue;
        // Unoccluded arc in this plane spans PI; each side starts at its tangent.
        float tangent=clamp(normalT/w,-1.0f,1.0f);
        float hp=-tangent, hm=tangent;
        int2 last=int2(0,0);
        [loop] for(int j=0;j<steps;++j)
        {
            float t=(float(j)+phase.y)/float(steps);
            float distance=max(1.0f,projected*t*t);
            int2 delta=int2(round(screenDir*distance));
            if(all(delta==0) || all(delta==last)) continue;
            last=delta;
            hp=max(hp,SA_Horizon(p+delta,P,V,-tangent,invR2,bias));
            hm=max(hm,SA_Horizon(p-delta,P,V, tangent,invR2,bias));
        }
        // Uniform angular visibility rather than cosine-weighted integration.
        sum += w * (
    acos(clamp(hp, -1.0f, 1.0f)) +
    acos(clamp(hm, -1.0f, 1.0f))
) / SA_PI;
        // Integral of the unit direction over the visible arc [-acos(hm),acos(hp)].
        // Subtract the unoccluded arc in the same slice: no phase-dependent tilt
        // on a completely open plane, even with only two angular slices.
        float openSin = sqrt(saturate(1.0f-tangent*tangent));
        float sinP = sqrt(saturate(1.0f-hp*hp));
        float sinM = sqrt(saturate(1.0f-hm*hm));
        momentDelta += w * (V * (sinP+sinM-2.0f*openSin) +
                           T * (hm-hp-2.0f*tangent));
        norm+=w;
    }
    float visibility=norm>1e-5f?saturate(sum/norm):1;
    visibility=lerp(visibility,1.0f,smoothstep(saFade*0.75f,saFade,z));
    visibility=lerp(1.0f,pow(visibility,saPower),saturate(saStrength));
    float footprintFade = saturate(projected-1.0f);
    float fade = (1.0f-smoothstep(saFade*0.75f,saFade,z))*saturate(saStrength)*footprintFade;
    float3 delta = momentDelta * (0.5f*fade/max(norm,1e-5f));
    return float4(lerp(1.0f,visibility,footprintFade), SA_EncodeDelta(delta));
}
float4 PSSolidAngle(float4 pos:SV_Position):SV_Target
{
    return SA_EvaluateAngle(int2(pos.xy));
}
float SA_Raw(int2 p) { return saVisibilityAtlas.Load(int3(SA_AOAtlas(clamp(p,int2(0,0),SA_HalfSize()-1)),0)); }
float SA_HalfZ(int2 p) { return SA_Z(SA_Representative(clamp(p,int2(0,0),SA_HalfSize()-1))); }
// Measure separation perpendicular to the receiver plane, not along camera Z.
// A perspective-projected plane is linear in reciprocal depth, not in depth.
float SA_PlaneWeight(float residual,float tolerance)
{
    float t=saturate(residual/max(tolerance,1e-6f));
    return 1.0f-t*t*(3.0f-2.0f*t);
}
float SA_Filter(int2 p,int2 axis,bool horizontal)
{
    int2 sp=SA_Representative(p);
    float z=SA_Z(sp); if(z>=saFar) return 1;
    float3 P=SA_Position(sp,z);
    float3 N=SA_Normal(sp,P,normalize(-P));
    float footprint=4.0f*saTanHalf.y*z/saSize.y;
    float tolerance=max(0.002f,max(footprint*1.5f,z*0.001f));
    int radius=int(saFilterRadius);
    float sum=0,weight=0;
    [loop] for(int k=-radius;k<=radius;++k)
    {
        int2 q=p+axis*k; if(!SA_HalfInside(q)) continue;
        int2 sq=SA_Representative(q);
        float d=SA_Z(sq); if(d>=saFar) continue;
        float residual=abs(dot(N,SA_Position(sq,d)-P));
        float edge=SA_PlaneWeight(residual,tolerance*(1.0f+0.15f*abs(k)));
        float w=float(radius+1-abs(k))*edge;
        float v=horizontal?SA_Raw(q):saHorizontal.Load(int3(q,0));
        sum+=v*w; weight+=w;
    }
    return weight>1e-6f?sum/weight:1.0f;
}
// Tiled separable denoising. The 8x8 output tile cooperatively loads a
// one-dimensional halo (maximum radius 5). Keep the original receiver-plane
// weight, normal reconstruction and R8 quantization in both passes.
RWTexture2D<unorm float> saFilterOutput : register(u0, space5);
groupshared float saSharedZ[144];
groupshared float saSharedAO[144];
[numthreads(8,8,1)]
void CSSolidFilter(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID,
                   uint index : SV_GroupIndex)
{
    bool vertical = saPad.x > 0.5f;
    int radius = clamp(int(saFilterRadius),0,5);
    int pitch = 8 + 2*radius;
    int2 origin = int2(group.xy)*8;
    for (uint j=index; j<uint(pitch*8); j+=64u)
    {
        int along=int(j)%pitch-radius;
        int across=int(j)/pitch;
        int2 q=origin+(vertical?int2(across,along):int2(along,across));
        float d=saFar, v=1.0f;
        if(SA_HalfInside(q))
        {
            d=SA_Z(SA_Representative(q));
            if(d<saFar) v=vertical?saHorizontal.Load(int3(q,0)):SA_Raw(q);
        }
        saSharedZ[j]=d;
        saSharedAO[j]=v;
    }
    // All lanes, including out-of-bounds lanes at the screen edge, must arrive.
    GroupMemoryBarrierWithGroupSync();
    int2 p=origin+int2(local.xy);
    if(!SA_HalfInside(p)) return;
    int center=(vertical?int(local.x):int(local.y))*pitch+
               (vertical?int(local.y):int(local.x))+radius;
    float z=saSharedZ[center];
    if(z>=saFar) { saFilterOutput[p]=1.0f; return; }
    int2 sp=SA_Representative(p);
    float3 P=SA_Position(sp,z);
    float3 N=SA_Normal(sp,P,normalize(-P));
    float footprint=4.0f*saTanHalf.y*z/saSize.y;
    float tolerance=max(0.002f,max(footprint*1.5f,z*0.001f));
    int2 axis=vertical?int2(0,1):int2(1,0);
    float sum=0,weight=0;
    [loop] for(int k=-radius;k<=radius;++k)
    {
        float d=saSharedZ[center+k];
        if(d>=saFar) continue;
        int2 sq=SA_Representative(p+axis*k);
        float residual=abs(dot(N,SA_Position(sq,d)-P));
        float edge=SA_PlaneWeight(residual,tolerance*(1.0f+0.15f*abs(k)));
        float w=float(radius+1-abs(k))*edge;
        sum+=saSharedAO[center+k]*w; weight+=w;
    }
    saFilterOutput[p]=weight>1e-6f?sum/weight:1.0f;
}
// Optional directional compute resources; scalar AO keeps its original R8 path.
RWTexture2D<unorm float4> saBentOutput : register(u4, space5);
[numthreads(8,8,1)]
void CSSolidBentAngle(uint3 id : SV_DispatchThreadID)
{
    int2 p=int2(id.xy);
    if(any(p>=SA_AOTile()*4)) return;
    saBentOutput[p]=SA_EvaluateBentAngle(p);
}
groupshared float saBentSharedZ[144];
groupshared float4 saBentSharedAO[144];
[numthreads(8,8,1)]
void CSSolidBentFilter(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID,
                   uint index : SV_GroupIndex)
{
    bool vertical = saPad.x > 0.5f;
    int radius = clamp(int(saFilterRadius),0,5);
    int pitch = 8 + 2*radius;
    int2 origin = int2(group.xy)*8;
    for (uint j=index; j<uint(pitch*8); j+=64u)
    {
        int along=int(j)%pitch-radius;
        int across=int(j)/pitch;
        int2 q=origin+(vertical?int2(across,along):int2(along,across));
        float d=saFar; float4 v=SA_BentNeutral();
        if(SA_HalfInside(q))
        {
            d=SA_Z(SA_Representative(q));
            if(d<saFar) v=saBentInput.Load(int3(vertical?q:SA_AOAtlas(q),0));
        }
        saBentSharedZ[j]=d;
        saBentSharedAO[j]=v;
    }
    // All lanes, including out-of-bounds lanes at the screen edge, must arrive.
    GroupMemoryBarrierWithGroupSync();
    int2 p=origin+int2(local.xy);
    if(!SA_HalfInside(p)) return;
    int center=(vertical?int(local.x):int(local.y))*pitch+
               (vertical?int(local.y):int(local.x))+radius;
    float z=saBentSharedZ[center];
    if(z>=saFar) { saBentOutput[p]=SA_BentNeutral(); return; }
    int2 sp=SA_Representative(p);
    float3 P=SA_Position(sp,z);
    float3 N=SA_Normal(sp,P,normalize(-P));
    float footprint=4.0f*saTanHalf.y*z/saSize.y;
    float tolerance=max(0.002f,max(footprint*1.5f,z*0.001f));
    int2 axis=vertical?int2(0,1):int2(1,0);
    float4 sum=0; float weight=0;
    [loop] for(int k=-radius;k<=radius;++k)
    {
        float d=saBentSharedZ[center+k];
        if(d>=saFar) continue;
        int2 sq=SA_Representative(p+axis*k);
        float residual=abs(dot(N,SA_Position(sq,d)-P));
        float edge=SA_PlaneWeight(residual,tolerance*(1.0f+0.15f*abs(k)));
        float w=float(radius+1-abs(k))*edge;
        sum+=saBentSharedAO[center+k]*w; weight+=w;
    }
    saBentOutput[p]=weight>1e-6f?sum/weight:SA_BentNeutral();
}
float4 PSSolidHorizontal(float4 pos:SV_Position):SV_Target
{
    return SA_Filter(int2(pos.xy),int2(1,0),true);
}
float4 PSSolidVertical(float4 pos:SV_Position):SV_Target
{
    return SA_Filter(int2(pos.xy),int2(0,1),false);
}
// Filtered AO is in ordinary half-resolution screen order in t3.
// Equivalent receiver plane in screen coordinates. Inverse view Z is affine
// on a perspective-projected plane. Scale by center Z to avoid tiny gradients.
float3 SA_ReciprocalPlane(int2 p,float z,out float2 gradient)
{
    int2 size=SA_Size();
    float zl=SA_Z(p-int2(1,0)), zr=SA_Z(p+int2(1,0));
    float zu=SA_Z(p-int2(0,1)), zd=SA_Z(p+int2(0,1));
    // Same one-sided derivative selection as SA_Normal.
    bool right=p.x==0 || (p.x<size.x-1 && abs(zr-z)<abs(z-zl));
    bool down=p.y==0 || (p.y<size.y-1 && abs(zd-z)<abs(z-zu));
    float zx=right?zr:zl, zy=down?zd:zu;
    gradient=float2((right?1.0f:-1.0f)*(z-zx)/zx,
                    (down?1.0f:-1.0f)*(z-zy)/zy);
    float2 rayStep=float2(2.0f,-2.0f)*saTanHalf/saSize;
    float2 ray=(float2(p)+0.5f)*rayStep+float2(-1,1)*saTanHalf;
    float2 nxy=gradient/rayStep;
    return float3(nxy,1.0f-dot(nxy,ray));
}
float4 SA_EvaluateComposite(int2 p)
{
    float z=SA_Z(p); if(z>=saFar) return 1;
    if(saDebug==2.0f) return SA_Raw(p/2);
    if(saDebug==3.0f) return z/saFar;
    // saPad.y is the runtime A/B switch; normals debug keeps the reference.
    bool fast=saPad.y>0.5f && saDebug!=4.0f && all(SA_Size()>1);
    float3 P=0, N=0;
    float2 gradient=0;
    float invPlaneLength=0;
    [branch] if(fast)
    {
        float3 plane=SA_ReciprocalPlane(p,z,gradient);
        invPlaneLength=rsqrt(dot(plane,plane));
    }
    else
    {
        P=SA_Position(p,z);
        N=SA_Normal(p,P,normalize(-P));
    }
    if(saDebug==4.0f) return float4(N*0.5f+0.5f,1);
    float2 hp=float2(p)*0.5f;
    int2 center=int2(floor(hp+0.5f));
    float footprint=2.0f*saTanHalf.y*z/saSize.y;
    float tolerance=max(0.002f,max(footprint*1.5f,z*0.001f));
    float sum=0,weight=0;
    // Wider tent support avoids alternating exact/averaged half-resolution rows.
    // Reject unrelated receiver planes before blending, including foreground edges.
    [unroll] for(int y=-1;y<=1;++y)
    [unroll] for(int x=-1;x<=1;++x)
    {
        int2 q=center+int2(x,y);
        if(!SA_HalfInside(q)) continue;
        float2 offset=abs(float2(q)-hp);
        float2 tent=saturate(1.0f-offset/1.5f);
        float spatial=tent.x*tent.y;
        if(spatial<=0.0f) continue;
        int2 sp=SA_Representative(q);
        float sz=SA_Z(sp); if(sz>=saFar) continue;
        // Algebraically equivalent to abs(dot(unitNormal, sampleP-centerP)).
        float residual;
        [branch] if(fast)
            residual=abs((sz-z)+sz*dot(gradient,float2(sp-p)))*invPlaneLength;
        else
            residual=abs(dot(N,SA_Position(sp,sz)-P));
        float w=spatial*SA_PlaneWeight(residual,tolerance);
        sum+=saHorizontal.Load(int3(q,0))*w; weight+=w;
    }
    // Gracefully fade out if no reliable representative exists for a thin surface.
    return lerp(1.0f,sum/max(weight,1e-6f),smoothstep(0.0f,0.05f,weight));
}

#if ANCHOR_INDIRECT_AO != 0
float4 SA_ReconstructIndirect(int2 p)
{
    float z=SA_Z(p); if(z>=saFar) return SA_BentNeutral();
    // Preserve the existing fast/reference receiver-plane switch.
    bool fast=saPad.y>0.5f && all(SA_Size()>1);
    float3 P=0, N=0;
    float2 gradient=0;
    float invPlaneLength=0;
    [branch] if(fast)
    {
        float3 plane=SA_ReciprocalPlane(p,z,gradient);
        invPlaneLength=rsqrt(dot(plane,plane));
    }
    else
    {
        P=SA_Position(p,z);
        N=SA_Normal(p,P,normalize(-P));
    }
    float2 hp=float2(p)*0.5f;
    int2 center=int2(floor(hp+0.5f));
    float footprint=2.0f*saTanHalf.y*z/saSize.y;
    float tolerance=max(0.002f,max(footprint*1.5f,z*0.001f));
    #if ANCHOR_INDIRECT_AO == 2
    float4 sum=0;
    #else
    float sum=0;
    #endif
    float weight=0;
    // Wider tent support avoids alternating exact/averaged half-resolution rows.
    // Reject unrelated receiver planes before blending, including foreground edges.
    [unroll] for(int y=-1;y<=1;++y)
    [unroll] for(int x=-1;x<=1;++x)
    {
        int2 q=center+int2(x,y);
        if(!SA_HalfInside(q)) continue;
        float2 offset=abs(float2(q)-hp);
        float2 tent=saturate(1.0f-offset/1.5f);
        float spatial=tent.x*tent.y;
        if(spatial<=0.0f) continue;
        int2 sp=SA_Representative(q);
        float sz=SA_Z(sp); if(sz>=saFar) continue;
        // Algebraically equivalent to abs(dot(unitNormal, sampleP-centerP)).
        float residual;
        [branch] if(fast)
            residual=abs((sz-z)+sz*dot(gradient,float2(sp-p)))*invPlaneLength;
        else
            residual=abs(dot(N,SA_Position(sp,sz)-P));
        float w=spatial*SA_PlaneWeight(residual,tolerance);
        #if ANCHOR_INDIRECT_AO == 2
        sum+=saBentInput.Load(int3(q,0))*w;
        #else
        sum+=saHorizontal.Load(int3(q,0))*w;
        #endif
        weight+=w;
    }
    // Gracefully fade out if no reliable representative exists for a thin surface.
    #if ANCHOR_INDIRECT_AO == 2
    return lerp(SA_BentNeutral(),sum/max(weight,1e-6f),smoothstep(0.0f,0.05f,weight));
    #else
    return float4(lerp(1.0f,sum/max(weight,1e-6f),smoothstep(0.0f,0.05f,weight)),0,0,0);
    #endif
}

int SA_IndirectMode() { return int(-saDebug); }
float4 SA_ReadIndirect(int2 p)
{
    float4 data = SA_ReconstructIndirect(p);
    #if ANCHOR_INDIRECT_AO == 2
    return float4(data.r, SA_DecodeDelta(data.gba));
    #else
    return float4(data.r, 0, 0, 0);
    #endif
}
#endif

float4 PSSolidComposite(float4 pos:SV_Position):SV_Target
{
    return SA_EvaluateComposite(int2(pos.xy));
}

// The full-compute path shares the exact pixel-shader evaluation functions.
// Distinct typed UAVs match the underlying resource formats.
RWTexture2D<float3> saHdrPacked : register(u1, space5);
RWTexture2D<float> saDepthOutput : register(u2, space5);
RWTexture2D<float4> saHdrRGBA : register(u3, space5);
[numthreads(8,8,1)]
void CSSolidDepth(uint3 id : SV_DispatchThreadID)
{
    int2 p=int2(id.xy);
    if(any(p>=SA_Tile()*4)) return;
    saDepthOutput[p]=SA_EvaluateDepth(p);
}
[numthreads(8,8,1)]
void CSSolidAngle(uint3 id : SV_DispatchThreadID)
{
    int2 p=int2(id.xy);
    if(any(p>=SA_AOTile()*4)) return;
    saFilterOutput[p]=SA_EvaluateAngle(p);
}
[numthreads(8,8,1)]
void CSSolidCompositePacked(uint3 id : SV_DispatchThreadID)
{
    int2 p=int2(id.xy);
    if(!SA_Inside(p)) return;
    float4 ao=SA_EvaluateComposite(p);
    if(saDebug!=0.0f) saHdrPacked[p]=ao.rgb;
    else if(ao.r<1.0f) saHdrPacked[p]=saHdrPacked[p]*ao.rgb;
}
[numthreads(8,8,1)]
void CSSolidCompositeRGBA(uint3 id : SV_DispatchThreadID)
{
    int2 p=int2(id.xy);
    if(!SA_Inside(p)) return;
    float4 ao=SA_EvaluateComposite(p);
    if(saDebug!=0.0f) saHdrRGBA[p]=ao;
    else saHdrRGBA[p]=float4(saHdrRGBA[p].rgb*ao.rgb,ao.a);
}
