// Forward.hlsl - bindless forward shader (SM 5.1, compiled at runtime with FXC).
//
// Everything the draw needs is reached through indices:
//   * geometry : vertex data lives in raw buffers (gBuffers[]), pulled by SV_VertexID (no input layout).
//                Indices use a regular index buffer, so the GPU's post-transform vertex cache dedups shared vertices.
//   * materials: one StructuredBuffer, indexed by the draw's materialIndex.
//   * textures : gTextures[], indexed by the material's albedoSlot.
// Per draw the CPU only sends 20 root constants (world matrix + 3 indices).

struct PerDraw
{
    row_major float4x4 world;
    uint vbIndex;       // index into gBuffers[]
    uint materialIndex; // index into gMaterials
    uint _pad0;
    uint _pad1;
};
ConstantBuffer<PerDraw> gDraw : register(b0);

cbuffer Frame : register(b1)
{
    row_major float4x4 gViewProj;
    float3 gCamPos;     float _p0;
    float3 gLightDir;   float _p1; // direction the light travels
    float3 gLightColor; float gAmbient;
};

struct Material
{
    float4 baseColor;
    uint   albedoSlot; // index into gTextures[]
    float  shininess;
    float2 _pad;
};

StructuredBuffer<Material> gMaterials   : register(t0, space0);
Texture2D                  gTextures[256] : register(t0, space1);
ByteAddressBuffer          gBuffers[256]  : register(t0, space2);
SamplerState               gSampler     : register(s0);

struct VSOut
{
    float4 pos      : SV_Position;
    float3 worldPos : TEXCOORD0;
    float3 normal   : TEXCOORD1;
    float2 uv       : TEXCOORD2;
};

static const uint kVertexStride = 32; // float3 pos, float3 normal, float2 uv

VSOut VSMain(uint vid : SV_VertexID)
{
    // SV_VertexID is the (already fetched) index value. Vertex = 32 bytes, fetched as two aligned 16-byte loads.
    uint base = vid * kVertexStride;

    ByteAddressBuffer vb = gBuffers[gDraw.vbIndex];
    uint4 a = vb.Load4(base);      // pos.xyz, normal.x
    uint4 b = vb.Load4(base + 16); // normal.yz, uv.xy
    float3 pos    = asfloat(a.xyz);
    float3 normal = float3(asfloat(a.w), asfloat(b.x), asfloat(b.y));
    float2 uv     = asfloat(b.zw);

    float4 wp = mul(float4(pos, 1.0), gDraw.world);

    VSOut o;
    o.pos      = mul(wp, gViewProj);
    o.worldPos = wp.xyz;
    o.normal   = mul(normal, (float3x3)gDraw.world); // uniform scale assumed
    o.uv       = uv;
    return o;
}

float4 PSMain(VSOut i) : SV_Target
{
    Material m = gMaterials[gDraw.materialIndex];

    // Slot 0 is a 1x1 white texture, so untextured materials need no branch.
    // (If the slot could vary per pixel you'd wrap it in NonUniformResourceIndex.)
    float3 albedo = m.baseColor.rgb * gTextures[m.albedoSlot].Sample(gSampler, i.uv).rgb;

    float3 N = normalize(i.normal);
    float3 L = normalize(-gLightDir);
    float3 V = normalize(gCamPos - i.worldPos);
    float3 H = normalize(L + V);

    float ndl  = saturate(dot(N, L));
    float spec = pow(saturate(dot(N, H)), m.shininess) * ndl;
    float hemi = 0.5 + 0.5 * N.y; // cheap sky/ground ambient

    float3 color = albedo * (gAmbient * hemi + gLightColor * ndl) + gLightColor * spec * 0.35;
    return float4(color, 1.0); // RTV is *_SRGB, so the hardware encodes to gamma
}
