// Cascaded shadow sampling, receiver bias, PCF and cascade blending.
// Included by Forward.hlsl; shared bindings and entry points remain unchanged.

// A directional orthographic cascade has a linear receiver depth plane.
// Derive its texel-space gradient from the actual triangle normal and the
// light basis; texture V is flipped relative to clip-space Y.
bool ShadowReceiverGradient(uint cascade, float3 planeNormal, out float2 gradient)
{
    gradient = 0.0f;
    float normalLengthSquared = dot(planeNormal, planeNormal);
    if (normalLengthSquared < 1e-20f)
        return false;
    float3 normal = planeNormal * rsqrt(normalLengthSquared);
    float facing = dot(normal, gLightDir);
    if (abs(facing) < 1e-4f)
        return false;

    float3 lightRight = normalize(float3(gShadowMatrices[cascade][0][0],
                                        gShadowMatrices[cascade][1][0],
                                        gShadowMatrices[cascade][2][0]));
    float3 lightUp = normalize(float3(gShadowMatrices[cascade][0][1],
                                     gShadowMatrices[cascade][1][1],
                                     gShadowMatrices[cascade][2][1]));
    float depthPerTexel = gShadowDepthPerTexel[cascade];
    gradient = float2(-dot(normal, lightRight), dot(normal, lightUp)) * (depthPerTexel / facing);
    float limit = gShadowBiasOptions.z * depthPerTexel;
    gradient = clamp(gradient, -limit, limit);
    return true;
}

float4 ShadowPlaneReferences(float receiverDepth, float4 corrections)
{
    // Optional conservative sign clamp from the receiver-plane discussion.
    if (gShadowBiasOptions.w > 0.5f)
        corrections = min(0.0f, corrections);
    return saturate(receiverDepth + corrections - gShadowBiasOptions.y);
}

// Gather at the exact center of a 2x2 block to avoid disagreements between
// fractional-coordinate arithmetic and hardware gather rounding. The white
// border matches the existing comparison samplers. D3D gather order is
// lower-left, lower-right, upper-right, upper-left.
float ShadowPlaneGather(uint cascade, float2 baseTexel, float2 receiverTexel,
                        float receiverDepth, float2 gradient, float2 wx, float2 wy)
{
    float2 gatherUV = (baseTexel + 1.0f) * gShadowParams.x;
    float4 depths = gShadowMap.GatherRed(gShadowGather, float3(gatherUV, cascade));
    float correction = dot(baseTexel - receiverTexel, gradient);
    float4 corrections = correction + float4(gradient.y, gradient.x + gradient.y, gradient.x, 0.0f);
    float4 references = ShadowPlaneReferences(receiverDepth, corrections);
    float4 visible = step(references, depths);
    return dot(visible, float4(wx.x * wy.y, wx.y * wy.y, wx.y * wy.x, wx.x * wy.x));
}

float SampleShadowReceiverPlane(uint cascade, float2 uv, float depth, float2 gradient)
{
    // Integer coordinates represent texel centers in this coordinate system.
    float2 receiverTexel = uv / gShadowParams.x - 0.5f;
    float2 base = floor(receiverTexel);
    float2 f = frac(receiverTexel);
    [branch] if (gShadowFilterMode == 0u)
    {
        float2 nearest = floor(receiverTexel + 0.5f);
        float reference = ShadowPlaneReferences(depth, dot(nearest - receiverTexel, gradient)).x;
        return gShadowMap.SampleCmpLevelZero(gShadowPoint,
            float3((nearest + 0.5f) * gShadowParams.x, cascade), reference);
    }
    [branch] if (gShadowFilterMode == 1u)
        return ShadowPlaneGather(cascade, base, receiverTexel, depth, gradient,
                                 float2(1.0f - f.x, f.x), float2(1.0f - f.y, f.y));

    // Same 6x6 separable tent as the original hardware PCF, but each of the
    // 36 depths gets its own plane reference. Nine gathers fetch the 36 taps.
    float2 wx[3] = {float2(1.0f - f.x, 2.0f - f.x), float2(3.0f - f.x, 2.0f + f.x), float2(1.0f + f.x, f.x)};
    float2 wy[3] = {float2(1.0f - f.y, 2.0f - f.y), float2(3.0f - f.y, 2.0f + f.y), float2(1.0f + f.y, f.y)};
    float visibility = 0.0f;
    [unroll] for (int y = 0; y < 3; ++y)
    {
        [unroll] for (int x = 0; x < 3; ++x)
        {
            float2 block = base + float2(2 * x - 2, 2 * y - 2);
            visibility += ShadowPlaneGather(cascade, block, receiverTexel, depth, gradient, wx[x], wy[y]);
        }
    }
    return visibility * (1.0f / 81.0f);
}

float SampleShadowCascade(uint cascade, float3 worldPos, float geometricNdotL, float3 receiverPlaneNormal)
{
    float4 clipPos = mul(float4(worldPos, 1.0f), gShadowMatrices[cascade]);
    float3 shadow = clipPos.xyz / clipPos.w;
    float2 uv = shadow.xy * float2(0.5f, -0.5f) + 0.5f;
    if (any(uv < 0.0f) || any(uv > 1.0f) || shadow.z < 0.0f || shadow.z > 1.0f)
        return 1.0f;

    [branch] if (gShadowBiasOptions.x == 1.0f)
    {
        float2 gradient;
        if (ShadowReceiverGradient(cascade, receiverPlaneNormal, gradient))
            return SampleShadowReceiverPlane(cascade, uv, shadow.z, gradient);
    }

    // Caster mode has already baked slope bias into the shadow map; only a
    // tiny precision margin remains. The legacy path also handles singular
    // receiver planes where extrapolating a finite slope is not meaningful.
    float refDepth = shadow.z - gShadowBiasOptions.y;
    [branch] if (gShadowBiasOptions.x != 2.0f)
    {
        float cosine = saturate(geometricNdotL);
        float slope = min(sqrt(max(0.0f, 1.0f - cosine * cosine)) / max(cosine, 0.1f), 4.0f);
        float bias = (gShadowParams.y + gShadowParams.z * slope) * gShadowDepthPerTexel[cascade];
        refDepth = shadow.z - bias;
    }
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

float DirectionalShadow(float3 worldPos, float geometricNdotL, float3 receiverPlaneNormal)
{
    [branch] if (gShadowCascadeCount == 0u) return 1.0f;
    // Perspective projection clip.w equals positive LH camera-space Z.
    float viewDepth = mul(float4(worldPos, 1.0f), gViewProj).w;
    uint last = gShadowCascadeCount - 1u;
    float maxDepth = gShadowSplits[last];
    [branch] if (viewDepth >= maxDepth) return 1.0f;
    uint cascade = 0u;
    [unroll] for (uint c = 0u; c < 3u; ++c) if (c < last && viewDepth > gShadowSplits[c]) cascade = c + 1u;
    float visibility = SampleShadowCascade(cascade, worldPos, geometricNdotL, receiverPlaneNormal);
    [branch] if (cascade < last && gShadowBlend > 0.0f)
    {
        float prev = cascade > 0u ? gShadowSplits[cascade - 1u] : 0.1f;
        float endDepth = gShadowSplits[cascade];
        float width = max((endDepth - prev) * gShadowBlend, 1e-5f);
        float t = saturate((viewDepth - (endDepth - width)) / width);
        [branch] if (t > 0.0f) visibility =
            lerp(visibility, SampleShadowCascade(cascade + 1u, worldPos, geometricNdotL, receiverPlaneNormal), t);
    }
    [branch] if (gShadowFade > 0.0f)
    {
        float fadeWidth = max(maxDepth * gShadowFade, 1e-5f);
        visibility = lerp(visibility, 1.0f, saturate((viewDepth - (maxDepth - fadeWidth)) / fadeWidth));
    }
    return lerp(1.0f, visibility, gShadowParams.w);
}
