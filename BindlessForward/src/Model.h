#pragma once
// CPU-side model description + procedural content + glTF importer interface.
// The renderer turns this data into bindless GPU resources.
#include <DirectXMath.h>
#include <meshoptimizer.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace vertex_packing
{
// Signed 10-bit normalized component. The upper two bits of the packed
// normal word are unused (zero).
inline uint32_t PackSnorm10(float value) noexcept
{
    const float clamped = std::max(-1.0f, std::min(value, 1.0f));
    const int32_t signedValue = static_cast<int32_t>(std::lround(clamped * 511.0f));
    return static_cast<uint32_t>(signedValue) & 0x3FFu;
}

inline uint32_t PackNormal(const DirectX::XMFLOAT3& normal) noexcept
{
    return PackSnorm10(normal.x)
        | (PackSnorm10(normal.y) << 10)
        | (PackSnorm10(normal.z) << 20);
}

// IEEE-754 binary32 to binary16, round-to-nearest-even.
inline uint16_t FloatToHalf(float value) noexcept
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));

    const uint32_t sign = (bits >> 16) & 0x8000u;
    const uint32_t exponent = (bits >> 23) & 0xFFu;
    const uint32_t mantissa = bits & 0x7FFFFFu;

    if (exponent == 0xFFu) {
        if (mantissa == 0)
            return static_cast<uint16_t>(sign | 0x7C00u); // infinity
        const uint32_t payload = std::max(1u, mantissa >> 13);
        return static_cast<uint16_t>(sign | 0x7C00u | payload); // NaN
    }

    int32_t halfExponent = static_cast<int32_t>(exponent) - 127 + 15;
    if (halfExponent >= 31)
        return static_cast<uint16_t>(sign | 0x7C00u); // overflow to infinity

    if (halfExponent <= 0) {
        if (halfExponent < -10)
            return static_cast<uint16_t>(sign); // too small even for a half subnormal

        const uint32_t significand = mantissa | 0x800000u;
        const uint32_t shift = static_cast<uint32_t>(14 - halfExponent);
        uint32_t halfMantissa = significand >> shift;
        const uint32_t remainderMask = (1u << shift) - 1u;
        const uint32_t remainder = significand & remainderMask;
        const uint32_t halfway = 1u << (shift - 1u);
        if (remainder > halfway || (remainder == halfway && (halfMantissa & 1u)))
            ++halfMantissa;
        return static_cast<uint16_t>(sign | halfMantissa);
    }

    uint32_t halfMantissa = mantissa >> 13;
    const uint32_t remainder = mantissa & 0x1FFFu;
    if (remainder > 0x1000u || (remainder == 0x1000u && (halfMantissa & 1u))) {
        ++halfMantissa;
        if (halfMantissa == 0x400u) {
            halfMantissa = 0;
            ++halfExponent;
            if (halfExponent >= 31)
                return static_cast<uint16_t>(sign | 0x7C00u);
        }
    }

    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(halfExponent) << 10) | halfMantissa);
}

inline uint32_t PackHalf2(const DirectX::XMFLOAT2& uv) noexcept
{
    return static_cast<uint32_t>(FloatToHalf(uv.x))
        | (static_cast<uint32_t>(FloatToHalf(uv.y)) << 16);
}
} // namespace vertex_packing

struct Vertex // 20 bytes: float3 position, packed snorm10 normal, packed half2 UV
{
    DirectX::XMFLOAT3 pos{};
    uint32_t packedNormal = 0;
    uint32_t packedUV = 0;

    Vertex() = default;
    Vertex(const DirectX::XMFLOAT3& position, const DirectX::XMFLOAT3& normal, const DirectX::XMFLOAT2& uv) noexcept
        : pos(position), packedNormal(vertex_packing::PackNormal(normal)), packedUV(vertex_packing::PackHalf2(uv))
    {
    }

    void SetNormal(const DirectX::XMFLOAT3& normal) noexcept
    {
        packedNormal = vertex_packing::PackNormal(normal);
    }
};
static_assert(sizeof(Vertex) == 20, "Packed Vertex must be exactly 20 bytes");

struct MeshData
{
    std::vector<Vertex>   vertices;
    std::vector<uint32_t> indices;
};

struct TextureData // RGBA8, mip 0 only; renderer builds a color-space-correct mip chain
{
    uint32_t              width = 0, height = 0;
    std::vector<uint32_t> pixels; // 0xAABBGGRR
    bool                  srgb = true; // base-color/emissive = true; data maps = false
};

enum class MaterialAlphaMode : uint32_t
{
    Opaque = 0,
    Mask = 1,
    Blend = 2, // source-over alpha blending; rendered after opaque/masked geometry
};

// glTF 2.0 metallic-roughness material subset. Texture indices refer to
// ModelData::textures; -1 selects the renderer's default texture.
struct MaterialData
{
    DirectX::XMFLOAT4 baseColorFactor = { 1, 1, 1, 1 };
    DirectX::XMFLOAT3 emissiveFactor = { 0, 0, 0 };
    float metallicFactor = 1.0f;
    float roughnessFactor = 1.0f;
    float normalScale = 1.0f;
    float occlusionStrength = 1.0f;
    float alphaCutoff = 0.5f;
    int baseColorTexture = -1;
    int metallicRoughnessTexture = -1;
    int normalTexture = -1;
    int emissiveTexture = -1;
    int occlusionTexture = -1;
    MaterialAlphaMode alphaMode = MaterialAlphaMode::Opaque;
};

struct NodeData
{
    int                 mesh;
    int                 material;
    DirectX::XMFLOAT4X4 world;
};

struct ModelData
{
    std::vector<MeshData>     meshes;
    std::vector<MaterialData> materials;
    std::vector<TextureData>  textures;
    std::vector<NodeData>     nodes;
};

namespace procedural
{
using namespace DirectX;

inline uint32_t Rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a = 255) { return r | (g << 8) | (b << 16) | (a << 24); }

inline TextureData MakeTexture(uint32_t size, const std::function<uint32_t(uint32_t, uint32_t)>& fn)
{
    TextureData t;
    t.width = t.height = size;
    t.pixels.resize(size_t(size) * size);
    for (uint32_t y = 0; y < size; ++y)
        for (uint32_t x = 0; x < size; ++x)
            t.pixels[size_t(y) * size + x] = fn(x, y);
    return t;
}

inline TextureData MakeChecker(uint32_t size, uint32_t cells, uint32_t c0, uint32_t c1)
{
    const uint32_t cell = size / cells;
    return MakeTexture(size, [=](uint32_t x, uint32_t y) { return (((x / cell) + (y / cell)) & 1) ? c1 : c0; });
}

inline TextureData MakeStripes(uint32_t size, uint32_t stripes, uint32_t c0, uint32_t c1)
{
    const uint32_t w = size / stripes;
    return MakeTexture(size, [=](uint32_t x, uint32_t y) { return (((x + y) / w) & 1) ? c1 : c0; });
}

inline TextureData MakeGrid(uint32_t size, uint32_t cells, uint32_t bg, uint32_t line)
{
    const uint32_t cell = size / cells;
    return MakeTexture(size, [=](uint32_t x, uint32_t y) { return ((x % cell) < 3 || (y % cell) < 3) ? line : bg; });
}

// Winding convention everywhere: cross(v1-v0, v2-v0) == outward normal
// (this is clockwise-front in D3D's left-handed system, i.e. D3D12 default culling).
inline MeshData MakePlane(float half, float uvTiles)
{
    MeshData m;
    const XMFLOAT3 n = { 0, 1, 0 };
    m.vertices = {
        { { -half, 0, -half }, n, { 0, uvTiles } },
        { { half, 0, -half }, n, { uvTiles, uvTiles } },
        { { half, 0, half }, n, { uvTiles, 0 } },
        { { -half, 0, half }, n, { 0, 0 } },
    };
    m.indices = { 0, 3, 2, 0, 2, 1 };
    return m;
}

inline MeshData MakeSphere(uint32_t stacks, uint32_t slices)
{
    MeshData m;
    for (uint32_t i = 0; i <= stacks; ++i) {
        const float th = XM_PI * float(i) / float(stacks);
        for (uint32_t j = 0; j <= slices; ++j) {
            const float ph = XM_2PI * float(j) / float(slices);
            const XMFLOAT3 p = { sinf(th) * cosf(ph), cosf(th), sinf(th) * sinf(ph) };
            m.vertices.push_back({ p, p, { float(j) / slices * 2.0f, float(i) / stacks } });
        }
    }
    for (uint32_t i = 0; i < stacks; ++i)
        for (uint32_t j = 0; j < slices; ++j) {
            const uint32_t a = i * (slices + 1) + j, b = a + slices + 1, c = b + 1, d = a + 1;
            m.indices.insert(m.indices.end(), { a, c, b, a, d, c });
        }
    return m;
}

inline MeshData MakeCube()
{
    struct Face { XMFLOAT3 n, u, v; }; // u x v == n
    const Face faces[6] = {
        { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } },  { { -1, 0, 0 }, { 0, 0, 1 }, { 0, 1, 0 } },
        { { 0, 1, 0 }, { 0, 0, 1 }, { 1, 0, 0 } },  { { 0, -1, 0 }, { 1, 0, 0 }, { 0, 0, 1 } },
        { { 0, 0, 1 }, { 1, 0, 0 }, { 0, 1, 0 } },  { { 0, 0, -1 }, { 0, 1, 0 }, { 1, 0, 0 } },
    };
    MeshData m;
    for (const Face& f : faces) {
        const uint32_t base = (uint32_t)m.vertices.size();
        const float sx[4] = { -1, 1, 1, -1 }, sy[4] = { -1, -1, 1, 1 };
        const XMFLOAT2 uv[4] = { { 0, 1 }, { 1, 1 }, { 1, 0 }, { 0, 0 } };
        for (int k = 0; k < 4; ++k) {
            XMFLOAT3 p = { f.n.x + sx[k] * f.u.x + sy[k] * f.v.x, f.n.y + sx[k] * f.u.y + sy[k] * f.v.y,
                           f.n.z + sx[k] * f.u.z + sy[k] * f.v.z };
            m.vertices.push_back({ p, f.n, uv[k] });
        }
        m.indices.insert(m.indices.end(), { base, base + 1, base + 2, base, base + 2, base + 3 });
    }
    return m;
}

inline void AddNode(ModelData& md, int mesh, int material, float scale, float rotY, float x, float y, float z)
{
    NodeData n;
    n.mesh     = mesh;
    n.material = material;
    XMStoreFloat4x4(&n.world, XMMatrixScaling(scale, scale, scale) * XMMatrixRotationY(rotY) * XMMatrixTranslation(x, y, z));
    md.nodes.push_back(n);
}

inline ModelData MakeDemoScene()
{
    ModelData md;
    md.textures.push_back(MakeChecker(256, 8, Rgba(215, 215, 215), Rgba(80, 84, 92)));    // 0
    md.textures.push_back(MakeChecker(256, 6, Rgba(240, 130, 40), Rgba(60, 30, 20)));     // 1
    md.textures.push_back(MakeStripes(256, 8, Rgba(60, 110, 220), Rgba(235, 240, 250)));  // 2
    md.textures.push_back(MakeGrid(256, 4, Rgba(25, 70, 80), Rgba(120, 230, 220)));       // 3

    auto mat = [&](float r, float g, float b, int tex, float roughness, float metallic) {
        MaterialData m;
        m.baseColorFactor = { r, g, b, 1 };
        m.baseColorTexture = tex;
        m.roughnessFactor = roughness;
        m.metallicFactor = metallic;
        md.materials.push_back(m);
    };
    mat(1, 1, 1, 0, 0.88f, 0.0f);         // ground
    mat(1, 1, 1, 1, 0.55f, 0.0f);         // dielectric
    mat(1, 1, 1, 2, 0.28f, 0.75f);        // metallic
    mat(1, 1, 1, 3, 0.82f, 0.0f);         // rough dielectric
    mat(1.0f, 0.35f, 0.3f, 0, 0.16f, 0.0f); // smooth red dielectric

    md.meshes.push_back(MakePlane(30.0f, 12.0f)); // 0
    md.meshes.push_back(MakeSphere(32, 64));      // 1
    md.meshes.push_back(MakeCube());              // 2

    AddNode(md, 0, 0, 1.0f, 0.0f, 0, 0, 0);
    for (int i = 0; i < 4; ++i)
        AddNode(md, 1, 1 + i, 1.0f, 0.0f, -4.5f + 3.0f * i, 1.0f, 0.0f);
    AddNode(md, 2, 1, 1.0f, 0.6f, 0.0f, 1.0f, 4.0f);
    AddNode(md, 2, 3, 0.7f, 0.2f, -3.0f, 0.7f, 4.5f);
    return md;
}

// Loads a glTF 2.0 scene (.gltf or .glb), including geometry, node transforms,
// core metallic-roughness materials and PNG/JPEG textures.
// Returns false and optionally writes a diagnostic to error on failure.
bool LoadGltf(const std::filesystem::path& path, ModelData& out, std::string* error = nullptr);

} // namespace procedural
