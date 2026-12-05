// Compute entry points for depth, scalar AO and in-place HDR composition.
// Included by Forward.hlsl; shared bindings and entry points remain unchanged.

// The full-compute path shares the exact pixel-shader evaluation functions.
// Distinct typed UAVs match the underlying resource formats.
RWTexture2D<float3> saHdrPacked : register(u1, space5);
RWTexture2D<float> saDepthOutput : register(u2, space5);
RWTexture2D<float4> saHdrRGBA : register(u3, space5);
[numthreads(8, 8, 1)]
void CSSolidDepth(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    if (any(p >= SA_Tile() * 4))
        return;
    saDepthOutput[p] = SA_EvaluateDepth(p);
}[numthreads(8, 8, 1)] void CSSolidAngle(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    if (any(p >= SA_AOTile() * 4))
        return;
    saFilterOutput[p] = SA_EvaluateAngle(p);
}

[numthreads(8, 8, 1)]
void CSSolidCompositePacked(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    if (!SA_Inside(p))
        return;
    float4 ao = SA_EvaluateComposite(p);
    if (saDebug != 0.0f)
        saHdrPacked[p] = ao.rgb;
    else if (ao.r < 1.0f)
        saHdrPacked[p] = saHdrPacked[p] * ao.rgb;
}[numthreads(8, 8, 1)] void CSSolidCompositeRGBA(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    if (!SA_Inside(p))
        return;
    float4 ao = SA_EvaluateComposite(p);
    if (saDebug != 0.0f)
        saHdrRGBA[p] = ao;
    else
        saHdrRGBA[p] = float4(saHdrRGBA[p].rgb * ao.rgb, ao.a);
}
