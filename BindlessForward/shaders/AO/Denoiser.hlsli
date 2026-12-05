// Scalar/bent AO generation wrappers and separable pixel/compute filtering.
// Included by Forward.hlsl; shared bindings and entry points remain unchanged.

float4 PSSolidAngle(float4 pos : SV_Position) : SV_Target
{
    return SA_EvaluateAngle(int2(pos.xy));
}

float SA_Raw(int2 p)
{
    return saVisibilityAtlas.Load(int3(SA_AOAtlas(clamp(p, int2(0, 0), SA_HalfSize() - 1)), 0));
}

float SA_HalfZ(int2 p)
{
    return SA_Z(SA_Representative(clamp(p, int2(0, 0), SA_HalfSize() - 1)));
}
// Measure separation perpendicular to the receiver plane, not along camera Z.
// A perspective-projected plane is linear in reciprocal depth, not in depth.
float SA_PlaneWeight(float residual, float tolerance)
{
    float t = saturate(residual / max(tolerance, 1e-6f));
    return 1.0f - t * t * (3.0f - 2.0f * t);
}

float SA_Filter(int2 p, int2 axis, bool horizontal)
{
    int2 sp = SA_Representative(p);
    float z = SA_Z(sp);
    if (z >= saFar)
        return 1;
    float3 P = SA_Position(sp, z);
    float3 N = SA_Normal(sp, P, normalize(-P));
    float footprint = 4.0f * saTanHalf.y * z / saSize.y;
    float tolerance = max(0.002f, max(footprint * 1.5f, z * 0.001f));
    int radius = int(saFilterRadius);
    float sum = 0, weight = 0;
    [loop] for (int k = -radius; k <= radius; ++k)
    {
        int2 q = p + axis * k;
        if (!SA_HalfInside(q))
            continue;
        int2 sq = SA_Representative(q);
        float d = SA_Z(sq);
        if (d >= saFar)
            continue;
        float residual = abs(dot(N, SA_Position(sq, d) - P));
        float edge = SA_PlaneWeight(residual, tolerance * (1.0f + 0.15f * abs(k)));
        float w = float(radius + 1 - abs(k)) * edge;
        float v = horizontal ? SA_Raw(q) : saHorizontal.Load(int3(q, 0));
        sum += v * w;
        weight += w;
    }
    return weight > 1e-6f ? sum / weight : 1.0f;
}
// Tiled separable denoising. The 8x8 output tile cooperatively loads a
// one-dimensional halo (maximum radius 5). Keep the original receiver-plane
// weight, normal reconstruction and R8 quantization in both passes.
RWTexture2D<unorm float> saFilterOutput : register(u0, space5);
groupshared float saSharedZ[144];
groupshared float saSharedAO[144];
[numthreads(8, 8, 1)]
void CSSolidFilter(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID,
                                         uint index : SV_GroupIndex)
{
    bool vertical = saPad.x > 0.5f;
    int radius = clamp(int(saFilterRadius), 0, 5);
    int pitch = 8 + 2 * radius;
    int2 origin = int2(group.xy) * 8;
    for (uint j = index; j < uint(pitch * 8); j += 64u)
    {
        int along = int(j) % pitch - radius;
        int across = int(j) / pitch;
        int2 q = origin + (vertical ? int2(across, along) : int2(along, across));
        float d = saFar, v = 1.0f;
        if (SA_HalfInside(q))
        {
            d = SA_Z(SA_Representative(q));
            if (d < saFar)
                v = vertical ? saHorizontal.Load(int3(q, 0)) : SA_Raw(q);
        }
        saSharedZ[j] = d;
        saSharedAO[j] = v;
    }
    // All lanes, including out-of-bounds lanes at the screen edge, must arrive.
    GroupMemoryBarrierWithGroupSync();
    int2 p = origin + int2(local.xy);
    if (!SA_HalfInside(p))
        return;
    int center =
        (vertical ? int(local.x) : int(local.y)) * pitch + (vertical ? int(local.y) : int(local.x)) + radius;
    float z = saSharedZ[center];
    if (z >= saFar)
    {
        saFilterOutput[p] = 1.0f;
        return;
    }
    int2 sp = SA_Representative(p);
    float3 P = SA_Position(sp, z);
    float3 N = SA_Normal(sp, P, normalize(-P));
    float footprint = 4.0f * saTanHalf.y * z / saSize.y;
    float tolerance = max(0.002f, max(footprint * 1.5f, z * 0.001f));
    int2 axis = vertical ? int2(0, 1) : int2(1, 0);
    float sum = 0, weight = 0;
    [loop] for (int k = -radius; k <= radius; ++k)
    {
        float d = saSharedZ[center + k];
        if (d >= saFar)
            continue;
        int2 sq = SA_Representative(p + axis * k);
        float residual = abs(dot(N, SA_Position(sq, d) - P));
        float edge = SA_PlaneWeight(residual, tolerance * (1.0f + 0.15f * abs(k)));
        float w = float(radius + 1 - abs(k)) * edge;
        sum += saSharedAO[center + k] * w;
        weight += w;
    }
    saFilterOutput[p] = weight > 1e-6f ? sum / weight : 1.0f;
}
// Optional directional compute resources; scalar AO keeps its original R8 path.
RWTexture2D<unorm float4> saBentOutput : register(u4, space5);
[numthreads(8, 8, 1)]
void CSSolidBentAngle(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    if (any(p >= SA_AOTile() * 4))
        return;
    saBentOutput[p] = SA_EvaluateBentAngle(p);
} groupshared float saBentSharedZ[144];
groupshared float4 saBentSharedAO[144];
[numthreads(8, 8, 1)]
void CSSolidBentFilter(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID,
                                             uint index : SV_GroupIndex)
{
    bool vertical = saPad.x > 0.5f;
    int radius = clamp(int(saFilterRadius), 0, 5);
    int pitch = 8 + 2 * radius;
    int2 origin = int2(group.xy) * 8;
    for (uint j = index; j < uint(pitch * 8); j += 64u)
    {
        int along = int(j) % pitch - radius;
        int across = int(j) / pitch;
        int2 q = origin + (vertical ? int2(across, along) : int2(along, across));
        float d = saFar;
        float4 v = SA_BentNeutral();
        if (SA_HalfInside(q))
        {
            d = SA_Z(SA_Representative(q));
            if (d < saFar)
                v = saBentInput.Load(int3(vertical ? q : SA_AOAtlas(q), 0));
        }
        saBentSharedZ[j] = d;
        saBentSharedAO[j] = v;
    }
    // All lanes, including out-of-bounds lanes at the screen edge, must arrive.
    GroupMemoryBarrierWithGroupSync();
    int2 p = origin + int2(local.xy);
    if (!SA_HalfInside(p))
        return;
    int center =
        (vertical ? int(local.x) : int(local.y)) * pitch + (vertical ? int(local.y) : int(local.x)) + radius;
    float z = saBentSharedZ[center];
    if (z >= saFar)
    {
        saBentOutput[p] = SA_BentNeutral();
        return;
    }
    int2 sp = SA_Representative(p);
    float3 P = SA_Position(sp, z);
    float3 N = SA_Normal(sp, P, normalize(-P));
    float footprint = 4.0f * saTanHalf.y * z / saSize.y;
    float tolerance = max(0.002f, max(footprint * 1.5f, z * 0.001f));
    int2 axis = vertical ? int2(0, 1) : int2(1, 0);
    float4 sum = 0;
    float weight = 0;
    [loop] for (int k = -radius; k <= radius; ++k)
    {
        float d = saBentSharedZ[center + k];
        if (d >= saFar)
            continue;
        int2 sq = SA_Representative(p + axis * k);
        float residual = abs(dot(N, SA_Position(sq, d) - P));
        float edge = SA_PlaneWeight(residual, tolerance * (1.0f + 0.15f * abs(k)));
        float w = float(radius + 1 - abs(k)) * edge;
        sum += saBentSharedAO[center + k] * w;
        weight += w;
    }
    saBentOutput[p] = weight > 1e-6f ? sum / weight : SA_BentNeutral();
} float4 PSSolidHorizontal(float4 pos : SV_Position)
    : SV_Target
{
    return SA_Filter(int2(pos.xy), int2(1, 0), true);
}

float4 PSSolidVertical(float4 pos : SV_Position) : SV_Target
{
    return SA_Filter(int2(pos.xy), int2(0, 1), false);
}
