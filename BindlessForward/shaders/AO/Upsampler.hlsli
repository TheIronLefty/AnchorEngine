// Receiver-plane reconstruction, debug output and material AO sampling.
// Included by Forward.hlsl; shared bindings and entry points remain unchanged.

// Filtered AO is in ordinary half-resolution screen order in t3.
// Equivalent receiver plane in screen coordinates. Inverse view Z is affine
// on a perspective-projected plane. Scale by center Z to avoid tiny gradients.
float3 SA_ReciprocalPlane(int2 p, float z, out float2 gradient)
{
    int2 size = SA_Size();
    float zl = SA_Z(p - int2(1, 0)), zr = SA_Z(p + int2(1, 0));
    float zu = SA_Z(p - int2(0, 1)), zd = SA_Z(p + int2(0, 1));
    // Same one-sided derivative selection as SA_Normal.
    bool right = p.x == 0 || (p.x < size.x - 1 && abs(zr - z) < abs(z - zl));
    bool down = p.y == 0 || (p.y < size.y - 1 && abs(zd - z) < abs(z - zu));
    float zx = right ? zr : zl, zy = down ? zd : zu;
    gradient = float2((right ? 1.0f : -1.0f) * (z - zx) / zx, (down ? 1.0f : -1.0f) * (z - zy) / zy);
    float2 rayStep = float2(2.0f, -2.0f) * saTanHalf / saSize;
    float2 ray = (float2(p) + 0.5f) * rayStep + float2(-1, 1) * saTanHalf;
    float2 nxy = gradient / rayStep;
    return float3(nxy, 1.0f - dot(nxy, ray));
}

float4 SA_EvaluateComposite(int2 p)
{
    float z = SA_Z(p);
    if (z >= saFar)
        return 1;
    if (saDebug == 2.0f)
        return SA_Raw(p / 2);
    if (saDebug == 3.0f)
        return z / saFar;
    // saPad.y is the runtime A/B switch; normals debug keeps the reference.
    bool fast = saPad.y > 0.5f && saDebug != 4.0f && all(SA_Size() > 1);
    float3 P = 0, N = 0;
    float2 gradient = 0;
    float invPlaneLength = 0;
    [branch] if (fast)
    {
        float3 plane = SA_ReciprocalPlane(p, z, gradient);
        invPlaneLength = rsqrt(dot(plane, plane));
    }
    else
    {
        P = SA_Position(p, z);
        N = SA_Normal(p, P, normalize(-P));
    }
    if (saDebug == 4.0f)
        return float4(N * 0.5f + 0.5f, 1);
    float2 hp = float2(p) * 0.5f;
    int2 center = int2(floor(hp + 0.5f));
    float footprint = 2.0f * saTanHalf.y * z / saSize.y;
    float tolerance = max(0.002f, max(footprint * 1.5f, z * 0.001f));
    float sum = 0, weight = 0;
    // Wider tent support avoids alternating exact/averaged half-resolution rows.
    // Reject unrelated receiver planes before blending, including foreground edges.
    [unroll] for (int y = -1; y <= 1; ++y)[unroll] for (int x = -1; x <= 1; ++x)
    {
        int2 q = center + int2(x, y);
        if (!SA_HalfInside(q))
            continue;
        float2 offset = abs(float2(q) - hp);
        float2 tent = saturate(1.0f - offset / 1.5f);
        float spatial = tent.x * tent.y;
        if (spatial <= 0.0f)
            continue;
        int2 sp = SA_Representative(q);
        float sz = SA_Z(sp);
        if (sz >= saFar)
            continue;
        // Algebraically equivalent to abs(dot(unitNormal, sampleP-centerP)).
        float residual;
        [branch] if (fast) residual = abs((sz - z) + sz * dot(gradient, float2(sp - p))) * invPlaneLength;
        else residual = abs(dot(N, SA_Position(sp, sz) - P));
        float w = spatial * SA_PlaneWeight(residual, tolerance);
        sum += saHorizontal.Load(int3(q, 0)) * w;
        weight += w;
    }
    // Gracefully fade out if no reliable representative exists for a thin surface.
    return lerp(1.0f, sum / max(weight, 1e-6f), smoothstep(0.0f, 0.05f, weight));
}

#if ANCHOR_INDIRECT_AO != 0
float4 SA_ReconstructIndirect(int2 p)
{
    float z = SA_Z(p);
    if (z >= saFar)
        return SA_BentNeutral();
    // Preserve the existing fast/reference receiver-plane switch.
    bool fast = saPad.y > 0.5f && all(SA_Size() > 1);
    float3 P = 0, N = 0;
    float2 gradient = 0;
    float invPlaneLength = 0;
    [branch] if (fast)
    {
        float3 plane = SA_ReciprocalPlane(p, z, gradient);
        invPlaneLength = rsqrt(dot(plane, plane));
    }
    else
    {
        P = SA_Position(p, z);
        N = SA_Normal(p, P, normalize(-P));
    }
    float2 hp = float2(p) * 0.5f;
    int2 center = int2(floor(hp + 0.5f));
    float footprint = 2.0f * saTanHalf.y * z / saSize.y;
    float tolerance = max(0.002f, max(footprint * 1.5f, z * 0.001f));
#if ANCHOR_INDIRECT_AO == 2
    float4 sum = 0;
#else
    float sum = 0;
#endif
    float weight = 0;
    // Wider tent support avoids alternating exact/averaged half-resolution rows.
    // Reject unrelated receiver planes before blending, including foreground edges.
    [unroll] for (int y = -1; y <= 1; ++y)[unroll] for (int x = -1; x <= 1; ++x)
    {
        int2 q = center + int2(x, y);
        if (!SA_HalfInside(q))
            continue;
        float2 offset = abs(float2(q) - hp);
        float2 tent = saturate(1.0f - offset / 1.5f);
        float spatial = tent.x * tent.y;
        if (spatial <= 0.0f)
            continue;
        int2 sp = SA_Representative(q);
        float sz = SA_Z(sp);
        if (sz >= saFar)
            continue;
        // Algebraically equivalent to abs(dot(unitNormal, sampleP-centerP)).
        float residual;
        [branch] if (fast) residual = abs((sz - z) + sz * dot(gradient, float2(sp - p))) * invPlaneLength;
        else residual = abs(dot(N, SA_Position(sp, sz) - P));
        float w = spatial * SA_PlaneWeight(residual, tolerance);
#if ANCHOR_INDIRECT_AO == 2
        sum += saBentInput.Load(int3(q, 0)) * w;
#else
        sum += saHorizontal.Load(int3(q, 0)) * w;
#endif
        weight += w;
    }
// Gracefully fade out if no reliable representative exists for a thin surface.
#if ANCHOR_INDIRECT_AO == 2
    return lerp(SA_BentNeutral(), sum / max(weight, 1e-6f), smoothstep(0.0f, 0.05f, weight));
#else
    return float4(lerp(1.0f, sum / max(weight, 1e-6f), smoothstep(0.0f, 0.05f, weight)), 0, 0, 0);
#endif
}

int SA_IndirectMode()
{
    return int(-saDebug);
}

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

float4 PSSolidComposite(float4 pos : SV_Position) : SV_Target
{
    return SA_EvaluateComposite(int2(pos.xy));
}
