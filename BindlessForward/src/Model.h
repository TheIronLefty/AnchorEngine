#pragma once
// CPU-side model description + procedural content + a tiny OBJ loader.
// No external dependencies; the renderer turns this into bindless GPU resources.
#include <DirectXMath.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

struct Vertex // 32 bytes - must match the byte offsets used in Forward.hlsl
{
    DirectX::XMFLOAT3 pos;
    DirectX::XMFLOAT3 normal;
    DirectX::XMFLOAT2 uv;
};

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
                    Vertex v{};
                    v.pos    = P[pi];
                    v.uv     = ti >= 0 ? T[ti] : XMFLOAT2{ 0, 0 };
                    v.normal = ni >= 0 ? N[ni] : XMFLOAT3{ 0, 0, 0 };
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

    // Smooth normals if the file had none.
    if (N.empty()) {
        for (size_t i = 0; i + 2 < out.indices.size(); i += 3) {
            Vertex& a = out.vertices[out.indices[i]];
            Vertex& b = out.vertices[out.indices[i + 1]];
            Vertex& c = out.vertices[out.indices[i + 2]];
            XMVECTOR fn = XMVector3Cross(XMLoadFloat3(&b.pos) - XMLoadFloat3(&a.pos), XMLoadFloat3(&c.pos) - XMLoadFloat3(&a.pos));
            for (Vertex* v : { &a, &b, &c }) {
                XMFLOAT3 cur = v->normal;
                XMStoreFloat3(&v->normal, XMLoadFloat3(&cur) + fn);
            }
        }
        for (Vertex& v : out.vertices) XMStoreFloat3(&v.normal, XMVector3Normalize(XMLoadFloat3(&v.normal)));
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
    return true;
}
} // namespace procedural
