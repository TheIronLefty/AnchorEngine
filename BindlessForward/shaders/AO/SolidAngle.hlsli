// Spatial sample phases, horizon search and scalar solid-angle visibility.
// Included by Forward.hlsl; shared bindings and entry points remain unchanged.

// Static stratification: 16 angle phases and a separate radial phase. No frame noise.
float2 SA_Phase(int2 p)
{
    uint phase = uint((p.x & 3) + 4 * (p.y & 3));
    return (float2((phase * 5u + 3u) & 15u, (phase * 9u + 7u) & 15u) + 0.5f) / 16.0f;
}

float SA_Horizon(int2 p, float3 origin, float3 viewDir, float tangentCos, float invRadius2, float bias)
{
    if (!SA_Inside(p))
        return tangentCos;
    float z = SA_Z(p);
    if (z >= saFar)
        return tangentCos;
    float3 offset = SA_Position(p, z) - origin - viewDir * bias;
    float d2 = dot(offset, offset);
    if (d2 < 1e-10f)
        return tangentCos;
    float candidate = dot(offset, viewDir) * rsqrt(d2);
    // Smooth distance attenuation; no hard world-space cut-off at the horizon.
    return tangentCos + max(0.0f, candidate - tangentCos) / (1.0f + d2 * invRadius2);
}

float SA_EvaluateAngle(int2 atlasPixel)
{
    int2 halfPixel = SA_AOScreen(atlasPixel);
    if (!SA_HalfInside(halfPixel))
        return 1;
    int2 receiverPixel = SA_Representative(halfPixel);
    float receiverDepth = SA_Z(receiverPixel);
    if (receiverDepth >= saFar || receiverDepth >= saFade)
        return 1;
    float3 receiverPosition = SA_Position(receiverPixel, receiverDepth),
           viewDirection = normalize(-receiverPosition),
           receiverNormal = SA_Normal(receiverPixel, receiverPosition, viewDirection);
    float unitsPerPixel = 2.0f * saTanHalf.y * receiverDepth / saSize.y;
    float worldRadius = max(saRadius, 0.001f);
    // Optional distance scaling preserves the projected footprint, anchored at 5 scene units.
    if (saDistanceScale > 0.5f)
        worldRadius *= receiverDepth / 5.0f;
    float radiusPixels = min(worldRadius / max(unitsPerPixel, 1e-8f), length(saSize));
    if (radiusPixels < 1.0f)
        return 1;
    float inverseRadiusSquared = rcp(worldRadius * worldRadius),
          receiverBias = min(worldRadius * 0.01f, unitsPerPixel * 0.5f);
    int quality = int(saQuality);
    int sliceCount = quality == 2 ? 3 : 2;
    int stepCount = quality == 0 ? 2 : (quality == 1 ? 4 : 8);
    float2 samplePhase = SA_Phase(halfPixel);
    float visibilitySum = 0, totalSliceWeight = 0;
    [loop] for (int sliceIndex = 0; sliceIndex < sliceCount; ++sliceIndex)
    {
        float sinAngle, cosAngle;
        sincos(SA_PI * (float(sliceIndex) + samplePhase.x) / float(sliceCount), sinAngle, cosAngle);
        float2 screenDirection = float2(cosAngle, -sinAngle);
        float3 sliceTangent = float3(cosAngle, sinAngle, 0);
        sliceTangent -= viewDirection * dot(sliceTangent, viewDirection);
        sliceTangent *= rsqrt(max(dot(sliceTangent, sliceTangent), 1e-8f));
        float normalAlongView = max(dot(receiverNormal, viewDirection), 0.0f),
              normalAlongTangent = dot(receiverNormal, sliceTangent);
        float sliceWeight = sqrt(normalAlongView * normalAlongView + normalAlongTangent * normalAlongTangent);
        if (sliceWeight < 1e-5f)
            continue;
        // Unoccluded arc in this plane spans PI; each side starts at its tangent.
        float tangentCos = clamp(normalAlongTangent / sliceWeight, -1.0f, 1.0f);
        float horizonPositive = -tangentCos, horizonNegative = tangentCos;
        int2 lastOffset = int2(0, 0);
        [loop] for (int stepIndex = 0; stepIndex < stepCount; ++stepIndex)
        {
            float radialFraction = (float(stepIndex) + samplePhase.y) / float(stepCount);
            float sampleDistance = max(1.0f, radiusPixels * radialFraction * radialFraction);
            int2 sampleOffset = int2(round(screenDirection * sampleDistance));
            if (all(sampleOffset == 0) || all(sampleOffset == lastOffset))
                continue;
            lastOffset = sampleOffset;
            horizonPositive = max(horizonPositive,
                SA_Horizon(receiverPixel + sampleOffset, receiverPosition, viewDirection,
                           -tangentCos, inverseRadiusSquared, receiverBias));
            horizonNegative = max(horizonNegative,
                SA_Horizon(receiverPixel - sampleOffset, receiverPosition, viewDirection,
                           tangentCos, inverseRadiusSquared, receiverBias));
        }
        // Uniform angular visibility rather than cosine-weighted integration.
        visibilitySum += sliceWeight * (acos(clamp(horizonPositive, -1.0f, 1.0f)) +
                                       acos(clamp(horizonNegative, -1.0f, 1.0f))) / SA_PI;
        totalSliceWeight += sliceWeight;
    }
    float visibility = totalSliceWeight > 1e-5f ? saturate(visibilitySum / totalSliceWeight) : 1;
    visibility = lerp(visibility, 1.0f, smoothstep(saFade * 0.75f, saFade, receiverDepth));
    visibility = lerp(1.0f, pow(visibility, saPower), saturate(saStrength));
    return lerp(1.0f, visibility, saturate(radiusPixels - 1.0f));
}
