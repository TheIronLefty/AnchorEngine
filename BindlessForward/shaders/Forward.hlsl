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
    float3 gCamPos;     float _p0;
    float3 gLightDir;   float gLightIntensity; // direction light rays travel + direct-light multiplier
    float3 gLightColor; float gAmbient;
    row_major float4x4 gShadowMatrices[4];
    float4 gShadowSplits;
    float4 gShadowDepthPerTexel;
    float4 gShadowParams; // inv resolution, depth bias, slope bias, strength
    uint gShadowCascadeCount; uint gShadowFilterMode; float gShadowBlend; float gShadowFade;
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

    float4 wp = mul(float4(pos, 1.0), gDraw.world);

    VSOut o;
    o.pos      = mul(wp, gViewProj);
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
    float hemi = 0.5f + 0.5f * N.y;
    float3 ambient = (albedo * (1.0f - metallic) * hemi + F0 * 0.25f) * (gAmbient * ao);
    float3 emissive = m.emissiveFactor * gTextures[m.emissiveTexture].Sample(gSampler, i.uv).rgb;

    float3 directRadiance = gLightColor * gLightIntensity;
    float visibility = 1.0f;
    [branch] if (NdotL > 0.0f && gLightIntensity > 0.0f)
        visibility = DirectionalShadow(i.worldPos, dot(geometricN, L));
    float3 color = (diffuse + specular) * directRadiance * (NdotL * visibility) + ambient + emissive;
    // BLEND materials use base-color alpha with the source-over blend PSO.
    float outputAlpha = m.alphaMode == 2u ? baseColor.a : 1.0f;
    return float4(color, outputAlpha);
}
