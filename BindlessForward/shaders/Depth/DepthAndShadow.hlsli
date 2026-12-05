// Camera depth prepass and shadow-map vertex/alpha-mask shaders.
// Included by Forward.hlsl; shared bindings and entry points remain unchanged.

// Depth-only shadow pass uses the same packed geometry and per-primitive indices.
struct ShadowVSOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

float4 VSDepthOpaque(uint vid : SV_VertexID) : SV_Position
{
    uint base = gDraw.vertexByteOffset + vid * kVertexStride;
    return CameraClipPosition(CameraWorldPosition(asfloat(gBuffers[gDraw.vbIndex].Load3(base))));
}

ShadowVSOut VSDepthMask(uint vid : SV_VertexID)
{
    uint base = gDraw.vertexByteOffset + vid * kVertexStride;
    ByteAddressBuffer vb = gBuffers[gDraw.vbIndex];
    ShadowVSOut o;
    o.pos = CameraClipPosition(CameraWorldPosition(asfloat(vb.Load3(base))));
    uint packedUV = vb.Load(base + 16);
    o.uv = float2(f16tof32(packedUV & 0xFFFFu), f16tof32(packedUV >> 16));
    return o;
}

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
