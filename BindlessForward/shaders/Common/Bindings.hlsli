// Shared shader constants, packed material data and bindless resource registers.
// Included by Forward.hlsl; shared bindings and entry points remain unchanged.

// Bindless forward shader interfaces (SM 5.1, compiled at runtime with FXC).
//
// Everything the draw needs is reached through indices:
//   * geometry : mesh primitives share large raw geometry pages in gBuffers[]; each draw supplies a page index
//                and byte offset. Vertices are pulled by SV_VertexID; each primitive retains its own index buffer.
//   * materials: one StructuredBuffer, indexed by the draw's materialIndex.
//   * textures : gTextures[], indexed by the material's albedoSlot.
// Per draw the CPU sends 20 root constants (world matrix + geometry page/byte offset/material).

struct PerDraw
{
    row_major float4x4 world;
    uint vbIndex;          // shared geometry page index into gBuffers[]
    uint vertexByteOffset; // start of this primitive's vertices inside the page
    uint materialIndex;    // index into gMaterials
    uint shadowCascade;    // unused by the main pass
};
ConstantBuffer<PerDraw> gDraw : register(b0);

cbuffer Frame : register(b1)
{
    row_major float4x4 gViewProj;
    float3 gCamPos;
    float gGlassReflections;
    float3 gLightDir;
    float gLightIntensity; // direction light rays travel + direct-light multiplier
    float3 gLightColor;
    float gAmbient;
    row_major float4x4 gShadowMatrices[4];
    float4 gShadowSplits;
    float4 gShadowDepthPerTexel;
    float4 gShadowParams; // inv resolution, depth bias, slope bias, strength
    uint gShadowCascadeCount;
    uint gShadowFilterMode;
    float gShadowBlend;
    float gShadowFade;
    float4 gSkyZenith, gSkyHorizon, gSkyGround, gSkySun;
    float4 gSkyParams;
    float4 gSkyRight, gSkyUp, gSkyForward;
    float4 gShadowBiasOptions; // mode, normalized epsilon, plane slope limit, toward-light-only
    float4 gCloudParams, gCloudShape, gCloudMotion;
};

struct Material
{
    float4 baseColorFactor;
    float3 emissiveFactor;
    float metallicFactor;
    float roughnessFactor;
    float normalScale;
    float occlusionStrength;
    float alphaCutoff;
    uint baseColorTexture;
    uint metallicRoughnessTexture;
    uint normalTexture;
    uint emissiveTexture;
    uint occlusionTexture;
    uint alphaMode;
    uint _pad0;
    uint _pad1;
};

StructuredBuffer<Material> gMaterials : register(t0, space0);
Texture2D gTextures[256] : register(t0, space1);
ByteAddressBuffer gBuffers[256] : register(t0, space2);
SamplerState gSampler : register(s0);
Texture2DArray<float> gShadowMap : register(t0, space3);
TextureCube<float4> gEnvironment : register(t1, space3);
SamplerComparisonState gShadowPCF : register(s1);
SamplerComparisonState gShadowPoint : register(s2);
SamplerState gShadowGather : register(s3); // unfiltered depth gather, white border
