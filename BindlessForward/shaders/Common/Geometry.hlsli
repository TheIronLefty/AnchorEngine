// Packed vertex decoding and camera-space vertex processing.
// Included by Forward.hlsl; shared bindings and entry points remain unchanged.

struct VSOut
{
    float4 pos : SV_Position;
    float3 worldPos : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float2 uv : TEXCOORD2;
};

static const uint kVertexStride = 20; // float3 position, packed snorm10 normal, packed half2 UV
static const uint kFlatNormalTexture = 1;

float DecodeSnorm10(uint bits)
{
    // Sign-extend a 10-bit two's-complement value, then convert SNORM to float.
    int signedValue = (int)(bits << 22) >> 22;
    return max((float)signedValue * (1.0f / 511.0f), -1.0f);
}

float3x3 NormalMatrix(float3x3 m)
{
    // Inverse-transpose for row-vector transforms, including non-uniform node scale.
    float3 c0 = cross(m[1], m[2]);
    float3 c1 = cross(m[2], m[0]);
    float3 c2 = cross(m[0], m[1]);
    float det = dot(m[0], c0);
    if (abs(det) < 1e-8f)
        return m;
    return float3x3(c0, c1, c2) / det;
}

// Identical clip-space expression in depth and shading VS. Prevent reassociation.
float4 CameraWorldPosition(float3 pos)
{
    precise float4 wp = mul(float4(pos, 1.0f), gDraw.world);
    return wp;
}

float4 CameraClipPosition(float4 wp)
{
    precise float4 cp = mul(wp, gViewProj);
    return cp;
}

VSOut VSMain(uint vid : SV_VertexID)
{
    // 20-byte vertex: 12-byte position, 4-byte snorm10 normal, 4-byte half2 UV.
    // The first load returns position.xyz + packed normal; the second returns UV.
    // SV_VertexID remains local to this primitive's index buffer. Add its packed-page byte offset.
    uint base = gDraw.vertexByteOffset + vid * kVertexStride;

    ByteAddressBuffer vb = gBuffers[gDraw.vbIndex];
    uint4 a = vb.Load4(base);
    uint packedUV = vb.Load(base + 16);

    float3 pos = asfloat(a.xyz);
    float3 normal = float3(DecodeSnorm10(a.w & 0x3FFu), DecodeSnorm10((a.w >> 10) & 0x3FFu),
                           DecodeSnorm10((a.w >> 20) & 0x3FFu));
    float2 uv = float2(f16tof32(packedUV & 0xFFFFu), f16tof32(packedUV >> 16));

    float4 wp = CameraWorldPosition(pos);

    VSOut o;
    o.pos = CameraClipPosition(wp);
    o.worldPos = wp.xyz;
    o.normal = mul(normal, NormalMatrix((float3x3)gDraw.world));
    o.uv = uv;
    return o;
}

// Inverted hull: expand along world normals by approximately two screen pixels.
float4 VSSelectionOutline(uint vid : SV_VertexID) : SV_Position
{
    VSOut vertex = VSMain(vid);
    float3 normal = normalize(vertex.normal);
    float amount = max(vertex.pos.w, 0.0f) * asfloat(gDraw.shadowCascade);
    return CameraClipPosition(float4(vertex.worldPos + normal * amount, 1.0f));
}
float4 PSSelectionOutline() : SV_Target
{
    return float4(1.0f, 0.32f, 0.035f, 1.0f);
}
