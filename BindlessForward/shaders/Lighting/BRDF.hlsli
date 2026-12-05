// PBR BRDF and tangent-space normal reconstruction.
// Included by Forward.hlsl; shared bindings and entry points remain unchanged.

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
    if (tLen < 1e-8f)
        return N;
    T /= tLen;
    float handedness = dot(cross(N, T), B) < 0.0f ? -1.0f : 1.0f;
    B = normalize(cross(N, T)) * handedness;
    return normalize(T * sampleNormal.x + B * sampleNormal.y + N * sampleNormal.z);
}
