// Opaque, masked and transparent forward shading; indirect AO integration.
// Included by Forward.hlsl; shared bindings and entry points remain unchanged.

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
    // Evaluate derivatives before alpha discard or divergent lighting branches.
    // A face plane, not a smoothed/normal-mapped shading normal, represents
    // the actual depth rasterized into the shadow map.
    float3 receiverPlaneNormal = i.normal;
    [branch] if (gShadowCascadeCount != 0u && gShadowBiasOptions.x == 1.0f)
    {
        float3 faceNormal = cross(ddx_fine(i.worldPos), ddy_fine(i.worldPos));
        float lengthSquared = dot(faceNormal, faceNormal);
        if (lengthSquared > 1e-20f)
            receiverPlaneNormal = faceNormal * rsqrt(lengthSquared);
    }
    Material m = gMaterials[gDraw.materialIndex];

    float4 baseSample = gTextures[m.baseColorTexture].Sample(gSampler, i.uv);
    float4 baseColor = m.baseColorFactor * baseSample;
    if (m.alphaMode == 1u)
        clip(baseColor.a - m.alphaCutoff); // MASK

    float4 mrSample = gTextures[m.metallicRoughnessTexture].Sample(gSampler, i.uv);
    float metallic = saturate(m.metallicFactor * mrSample.b);
    float roughness = clamp(m.roughnessFactor * mrSample.g, 0.045f, 1.0f);

    float3 geometricN = normalize(i.normal);
    float3 N = geometricN;
    if (m.normalTexture != kFlatNormalTexture)
    {
        float3 mapped = gTextures[m.normalTexture].Sample(gSampler, i.uv).xyz * 2.0f - 1.0f;
        if (m._pad0 != 0)
            mapped.z = sqrt(saturate(1.0f - dot(mapped.xy, mapped.xy)));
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
            float3 delta = visibility.y * normalize(gSkyRight.xyz) + visibility.z * normalize(gSkyUp.xyz) +
                           visibility.w * normalize(gSkyForward.xyz);
            delta -= N * dot(N, delta);
            bentN = normalize(N + 2.0f * delta);
        }
#endif
        if (mode == 2 || mode == 4 || mode == 6)
        {
            // Lagarde / Frostbite scalar approximation; perceptual roughness.
            screenSpecAO = saturate(pow(max(NdotV + screenAO, 1e-4f), exp2(-16.0f * roughness - 1.0f)) -
                                    1.0f + screenAO);
        }
        if (mode == 5)
            return float4(bentN * 0.5f + 0.5f, 1.0f);
        if (mode == 6)
            return float4(screenSpecAO, screenSpecAO, screenSpecAO, 1.0f);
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
        float3 irradiance = lerp(gSkyGround.rgb, (gSkyZenith.rgb + gSkyHorizon.rgb) * 0.5f, hemi);
        float grazing = 1.0f - NdotV;
        float grazing2 = grazing * grazing;
        float3 envF = F0 + (1.0f - F0) * (grazing2 * grazing2 * grazing);
        float3 R = reflect(-V, N);
        float3 env = SkyRadiance(R, L, roughness * roughness);
        [branch] if (gCloudParams.x > .5f && gCloudParams.y > 0.f)
            env = gEnvironment.SampleLevel(gSampler, R, roughness * roughness * 5.f).rgb;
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
    [branch] if (NdotL > 0.0f && gLightIntensity > 0.0f) visibility =
        DirectionalShadow(i.worldPos, dot(geometricN, L), receiverPlaneNormal);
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
        return float4((diffuseLighting + emissive) * opacity + specularLighting * reflectionWeight,
                      outputAlpha);
    }
    return float4(color, 1.0f);
}

// Depth is read-only and stencil is disabled: early testing is safe even for MASK.
[earlydepthstencil]
float4 PSMainPrepass(VSOut i) : SV_Target
{
    return PSMain(i);
}
