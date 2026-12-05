// Directional moment encoding and bent-normal horizon evaluation.
// Included by Forward.hlsl; shared bindings and entry points remain unchanged.

// RGBA8: R = scalar visibility, GBA = signed directional moment correction.
// Code 128 is exactly neutral; the affine encoding makes averaging valid.
float3 SA_EncodeDelta(float3 delta)
{
    return (128.0f + 127.0f * clamp(delta, -1.0f, 1.0f)) / 255.0f;
}

float3 SA_DecodeDelta(float3 encoded)
{
    return (255.0f * encoded - 128.0f) / 127.0f;
}

float4 SA_BentNeutral()
{
    return float4(1.0f, 128.0f / 255.0f, 128.0f / 255.0f, 128.0f / 255.0f);
}

float4 SA_EvaluateBentAngle(int2 atlasPixel)
{
    int2 halfPixel = SA_AOScreen(atlasPixel);
    if (!SA_HalfInside(halfPixel))
        return SA_BentNeutral();
    int2 receiverPixel = SA_Representative(halfPixel);
    float receiverDepth = SA_Z(receiverPixel);
    if (receiverDepth >= saFar || receiverDepth >= saFade)
        return SA_BentNeutral();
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
        return SA_BentNeutral();
    float inverseRadiusSquared = rcp(worldRadius * worldRadius),
          receiverBias = min(worldRadius * 0.01f, unitsPerPixel * 0.5f);
    int quality = int(saQuality);
    int sliceCount = quality == 2 ? 3 : 2;
    int stepCount = quality == 0 ? 2 : (quality == 1 ? 4 : 8);
    float2 samplePhase = SA_Phase(halfPixel);
    float visibilitySum = 0, totalSliceWeight = 0;
    float3 momentDelta = 0;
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
        // Integral of the unit direction over the visible arc [-acos(horizonNegative), acos(horizonPositive)].
        // Subtract the unoccluded arc in the same slice: no phase-dependent tilt
        // on a completely open plane, even with only two angular slices.
        float openArcSin = sqrt(saturate(1.0f - tangentCos * tangentCos));
        float positiveArcSin = sqrt(saturate(1.0f - horizonPositive * horizonPositive));
        float negativeArcSin = sqrt(saturate(1.0f - horizonNegative * horizonNegative));
        momentDelta += sliceWeight * (
            viewDirection * (positiveArcSin + negativeArcSin - 2.0f * openArcSin) +
            sliceTangent * (horizonNegative - horizonPositive - 2.0f * tangentCos));
        totalSliceWeight += sliceWeight;
    }
    float visibility = totalSliceWeight > 1e-5f ? saturate(visibilitySum / totalSliceWeight) : 1;
    visibility = lerp(visibility, 1.0f, smoothstep(saFade * 0.75f, saFade, receiverDepth));
    visibility = lerp(1.0f, pow(visibility, saPower), saturate(saStrength));
    float footprintFade = saturate(radiusPixels - 1.0f);
    float fade = (1.0f - smoothstep(saFade * 0.75f, saFade, receiverDepth)) * saturate(saStrength) * footprintFade;
    float3 directionalDelta = momentDelta * (0.5f * fade / max(totalSliceWeight, 1e-5f));
    return float4(lerp(1.0f, visibility, footprintFade), SA_EncodeDelta(directionalDelta));
}
