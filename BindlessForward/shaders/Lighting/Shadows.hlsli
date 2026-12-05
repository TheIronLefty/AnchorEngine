// Cascaded shadow sampling, receiver bias, PCF and cascade blending.
// Included by Forward.hlsl; shared bindings and entry points remain unchanged.

float SampleShadowCascade(uint cascade, float3 worldPos, float geometricNdotL)
{
    float4 clipPos = mul(float4(worldPos, 1.0f), gShadowMatrices[cascade]);
    float3 shadow = clipPos.xyz / clipPos.w;
    float2 uv = shadow.xy * float2(0.5f, -0.5f) + 0.5f;
    if (any(uv < 0.0f) || any(uv > 1.0f) || shadow.z < 0.0f || shadow.z > 1.0f)
        return 1.0f;

    // Approximate receiver slope in texel units; use geometric, not normal-mapped N.
    float cosine = saturate(geometricNdotL);
    float slope = min(sqrt(max(0.0f, 1.0f - cosine * cosine)) / max(cosine, 0.1f), 4.0f);
    float bias = (gShadowParams.y + gShadowParams.z * slope) * gShadowDepthPerTexel[cascade];
    float refDepth = shadow.z - bias;
    [branch] if (gShadowFilterMode == 0u) return gShadowMap.SampleCmpLevelZero(gShadowPoint,
                                                                               float3(uv, cascade), refDepth);
    [branch] if (gShadowFilterMode == 1u) return gShadowMap.SampleCmpLevelZero(gShadowPCF,
                                                                               float3(uv, cascade), refDepth);

    // Exact separable 6x6 tent PCF using nine bilinear comparison lookups.
    // Pair adjacent texels and place each sample at their weighted centroid.
    // Unlike a fixed two-texel stride, this preserves continuous sub-texel weights.
    float invRes = gShadowParams.x;
    float2 texelPos = uv / invRes - 0.5f;
    float2 base = floor(texelPos);
    float2 f = frac(texelPos);
    // Six 1D weights at indices [-2,-1,0,1,2,3]:
    // [1-f, 2-f, 3-f, 2+f, 1+f, f]. Sum = 9 on either axis.
    float3 wx = float3(3.0f - 2.0f * f.x, 5.0f, 1.0f + 2.0f * f.x);
    float3 wy = float3(3.0f - 2.0f * f.y, 5.0f, 1.0f + 2.0f * f.y);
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
    [unroll] for (uint c = 0u; c < 3u; ++c) if (c < last && viewDepth > gShadowSplits[c]) cascade = c + 1u;
    float visibility = SampleShadowCascade(cascade, worldPos, geometricNdotL);
    [branch] if (cascade < last && gShadowBlend > 0.0f)
    {
        float prev = cascade > 0u ? gShadowSplits[cascade - 1u] : 0.1f;
        float endDepth = gShadowSplits[cascade];
        float width = max((endDepth - prev) * gShadowBlend, 1e-5f);
        float t = saturate((viewDepth - (endDepth - width)) / width);
        [branch] if (t > 0.0f) visibility =
            lerp(visibility, SampleShadowCascade(cascade + 1u, worldPos, geometricNdotL), t);
    }
    [branch] if (gShadowFade > 0.0f)
    {
        float fadeWidth = max(maxDepth * gShadowFade, 1e-5f);
        visibility = lerp(visibility, 1.0f, saturate((viewDepth - (maxDepth - fadeWidth)) / fadeWidth));
    }
    return lerp(1.0f, visibility, gShadowParams.w);
}
