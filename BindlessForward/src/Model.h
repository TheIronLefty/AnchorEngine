#pragma once
// CPU-side model description + procedural content + a tiny OBJ loader.
// No external dependencies; the renderer turns this into bindless GPU resources.
#include <DirectXMath.h>
#include <meshoptimizer.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <unordered_map>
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

struct TextureData // RGBA8, mip 0 only (renderer builds the chain)
{
    uint32_t              width = 0, height = 0;
    std::vector<uint32_t> pixels; // 0xAABBGGRR
};

struct MaterialData
{
    DirectX::XMFLOAT4 baseColor = { 1, 1, 1, 1 }; // linear
    int               texture   = -1;             // index into ModelData::textures, -1 = white
    float             shininess = 32.0f;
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

    auto mat = [&](float r, float g, float b, int tex, float shin) {
        MaterialData m;
        m.baseColor = { r, g, b, 1 };
        m.texture   = tex;
        m.shininess = shin;
        md.materials.push_back(m);
    };
    mat(1, 1, 1, 0, 16);          // 0 ground
    mat(1, 1, 1, 1, 64);          // 1
    mat(1, 1, 1, 2, 128);         // 2
    mat(1, 1, 1, 3, 16);          // 3
    mat(1.0f, 0.35f, 0.3f, 0, 256); // 4 tinted checker, tight highlight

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

// Minimal OBJ: v / vt / vn / f (polygons are fan-triangulated). Recentred on XZ, sitting on y=0, 2 units tall.
inline bool LoadObj(const std::filesystem::path& path, MeshData& out)
{
    std::ifstream f(path);
    if (!f) return false;

    std::vector<XMFLOAT3> P, N;
    std::vector<XMFLOAT2> T;
    std::unordered_map<std::string, uint32_t> cache;
    std::string line;

    auto fix = [](int i, size_t n) { return i > 0 ? i - 1 : (i < 0 ? int(n) + i : -1); };

    while (std::getline(f, line)) {
        std::istringstream ss(line);
        std::string tag;
        ss >> tag;
        if (tag == "v")       { XMFLOAT3 p; ss >> p.x >> p.y >> p.z; P.push_back(p); }
        else if (tag == "vn") { XMFLOAT3 n; ss >> n.x >> n.y >> n.z; N.push_back(n); }
        else if (tag == "vt") { XMFLOAT2 t; ss >> t.x >> t.y; t.y = 1.0f - t.y; T.push_back(t); }
        else if (tag == "f") {
            std::vector<uint32_t> face;
            std::string tok;
            while (ss >> tok) {
                auto it = cache.find(tok);
                if (it == cache.end()) {
                    int idx[3] = { 0, 0, 0 };
                    size_t s = 0;
                    for (int k = 0; k < 3 && s <= tok.size(); ++k) {
                        size_t e = tok.find('/', s);
                        std::string part = tok.substr(s, e == std::string::npos ? std::string::npos : e - s);
                        if (!part.empty()) idx[k] = std::stoi(part);
                        if (e == std::string::npos) break;
                        s = e + 1;
                    }
                    const int pi = fix(idx[0], P.size()), ti = fix(idx[1], T.size()), ni = fix(idx[2], N.size());
                    if (pi < 0) return false;
                    const XMFLOAT2 uv = ti >= 0 ? T[ti] : XMFLOAT2{ 0, 0 };
                    const XMFLOAT3 normal = ni >= 0 ? N[ni] : XMFLOAT3{ 0, 0, 0 };
                    Vertex v(P[pi], normal, uv);
                    it = cache.emplace(tok, (uint32_t)out.vertices.size()).first;
                    out.vertices.push_back(v);
                }
                face.push_back(it->second);
            }
            for (size_t k = 2; k < face.size(); ++k)
                out.indices.insert(out.indices.end(), { face[0], face[k - 1], face[k] });
        }
    }
    if (out.vertices.empty() || out.indices.empty()) return false;

    // Smooth normals if the file had none. Accumulate in float precision and
    // quantize once after normalization; never accumulate into packed values.
    if (N.empty()) {
        std::vector<XMFLOAT3> normalAccum(out.vertices.size(), XMFLOAT3{ 0, 0, 0 });
        for (size_t i = 0; i + 2 < out.indices.size(); i += 3) {
            const uint32_t ia = out.indices[i];
            const uint32_t ib = out.indices[i + 1];
            const uint32_t ic = out.indices[i + 2];
            const XMFLOAT3& a = out.vertices[ia].pos;
            const XMFLOAT3& b = out.vertices[ib].pos;
            const XMFLOAT3& c = out.vertices[ic].pos;
            const XMVECTOR faceNormal = XMVector3Cross(XMLoadFloat3(&b) - XMLoadFloat3(&a), XMLoadFloat3(&c) - XMLoadFloat3(&a));
            XMFLOAT3 fn;
            XMStoreFloat3(&fn, faceNormal);
            for (uint32_t index : { ia, ib, ic }) {
                normalAccum[index].x += fn.x;
                normalAccum[index].y += fn.y;
                normalAccum[index].z += fn.z;
            }
        }
        for (size_t i = 0; i < out.vertices.size(); ++i) {
            XMFLOAT3 normal;
            XMStoreFloat3(&normal, XMVector3Normalize(XMLoadFloat3(&normalAccum[i])));
            out.vertices[i].SetNormal(normal);
        }
    }

    // Normalise placement/size.
    XMFLOAT3 mn = out.vertices[0].pos, mx = mn;
    for (const Vertex& v : out.vertices) {
        mn = { std::min(mn.x, v.pos.x), std::min(mn.y, v.pos.y), std::min(mn.z, v.pos.z) };
        mx = { std::max(mx.x, v.pos.x), std::max(mx.y, v.pos.y), std::max(mx.z, v.pos.z) };
    }
    const float h = std::max(mx.y - mn.y, 1e-6f), s = 2.0f / h;
    const float cx = 0.5f * (mn.x + mx.x), cz = 0.5f * (mn.z + mx.z);
    for (Vertex& v : out.vertices) v.pos = { (v.pos.x - cx) * s, (v.pos.y - mn.y) * s, (v.pos.z - cz) * s };

    // Optimize triangle order first for the post-transform vertex cache, then
    // reorder the interleaved vertex buffer for linear vertex-fetch locality.
    // meshopt_optimizeVertexFetch also remaps the index buffer to the new order.
    // Run this once after all vertex attributes and final positions are ready.
    if (out.indices.size() >= 3 && (out.indices.size() % 3) == 0 && !out.vertices.empty()) {
        meshopt_optimizeVertexCache(
            out.indices.data(), out.indices.data(), out.indices.size(), out.vertices.size());

        const size_t optimizedVertexCount = meshopt_optimizeVertexFetch(
            out.vertices.data(),
            out.indices.data(),
            out.indices.size(),
            out.vertices.data(),
            out.vertices.size(),
            sizeof(Vertex));

        // Unreferenced vertices are removed by the fetch optimizer.
        out.vertices.resize(optimizedVertexCount);
    }

    return true;
}
} // namespace procedural
