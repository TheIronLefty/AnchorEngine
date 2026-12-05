// AO constants, atlas addressing, depth preparation and normal reconstruction.
// Included by Forward.hlsl; shared bindings and entry points remain unchanged.

// Solid-angle ambient visibility. Independent implementation of the geometric
// method, inspired by the documented iMMERSE MXAO solid-angle mode.
// D3D LH camera, +Z forward. Half-resolution AO with full-resolution phase depth.
Texture2D<float> saDeviceDepth : register(t0, space5);
Texture2D<float> saLinearAtlas : register(t1, space5);
Texture2D<float> saVisibilityAtlas : register(t2, space5);
Texture2D<float> saHorizontal : register(t3, space5);
Texture2D<float4> saBentInput : register(t4, space5);
cbuffer SolidAngleConstants : register(b3)
{
    float2 saSize;
    float2 saTanHalf;
    float saNear;
    float saFar;
    float saRadius;
    float saPower;
    float saStrength;
    float saFade;
    float saQuality;
    float saFilterRadius;
    float saDistanceScale;
    float saDebug;
    float2 saPad; // x: filter direction (0 = H, 1 = V); y: fast upsampler switch
};
static const float SA_PI = 3.14159265359f;
int2 SA_Size()
{
    return int2(saSize);
}

int2 SA_Tile()
{
    return (SA_Size() + 3) / 4;
}

int2 SA_HalfSize()
{
    return (SA_Size() + 1) / 2;
}

int2 SA_AOTile()
{
    return (SA_HalfSize() + 3) / 4;
}

int2 SA_AOAtlas(int2 p)
{
    return (p % 4) * SA_AOTile() + p / 4;
}

int2 SA_AOScreen(int2 a)
{
    return (a % SA_AOTile()) * 4 + a / SA_AOTile();
}

bool SA_HalfInside(int2 p)
{
    return all(p >= 0) && all(p < SA_HalfSize());
}

int2 SA_Representative(int2 p)
{
    return min(p * 2, SA_Size() - 1);
}

bool SA_Inside(int2 p)
{
    return all(p >= 0) && all(p < SA_Size());
}

int2 SA_Clamp(int2 p)
{
    return clamp(p, int2(0, 0), SA_Size() - 1);
}

int2 SA_Atlas(int2 p)
{
    return (p % 4) * SA_Tile() + p / 4;
}

int2 SA_Screen(int2 a)
{
    return (a % SA_Tile()) * 4 + a / SA_Tile();
}

float SA_Z(int2 p)
{
    return saLinearAtlas.Load(int3(SA_Atlas(SA_Clamp(p)), 0));
}

float3 SA_Position(int2 p, float z)
{
    float2 uv = (float2(p) + 0.5f) / saSize;
    return float3((uv * float2(2, -2) + float2(-1, 1)) * saTanHalf * z, z);
}

float SA_EvaluateDepth(int2 atlasPixel)
{
    int2 p = SA_Screen(atlasPixel);
    if (!SA_Inside(p))
        return saFar;
    float d = saDeviceDepth.Load(int3(p, 0));
    return d >= 1.0f ? saFar : saNear / max(1.0f - d * (1.0f - saNear / saFar), 1e-8f);
}

float4 PSSolidDepth(float4 pos : SV_Position) : SV_Target
{
    return SA_EvaluateDepth(int2(pos.xy));
}

float3 SA_Normal(int2 p, float3 center, float3 viewDir)
{
    int2 l = SA_Clamp(p - int2(1, 0)), r = SA_Clamp(p + int2(1, 0));
    int2 u = SA_Clamp(p - int2(0, 1)), b = SA_Clamp(p + int2(0, 1));
    float3 dl = center - SA_Position(l, SA_Z(l)), dr = SA_Position(r, SA_Z(r)) - center;
    float3 du = center - SA_Position(u, SA_Z(u)), db = SA_Position(b, SA_Z(b)) - center;
    float3 dx = (p.x == 0 || (p.x < SA_Size().x - 1 && abs(dr.z) < abs(dl.z))) ? dr : dl;
    float3 dy = (p.y == 0 || (p.y < SA_Size().y - 1 && abs(db.z) < abs(du.z))) ? db : du;
    float3 n = cross(dx, dy);
    float n2 = dot(n, n);
    if (n2 < 1e-20f)
        return viewDir;
    n *= rsqrt(n2);
    return dot(n, viewDir) < 0 ? -n : n;
}
