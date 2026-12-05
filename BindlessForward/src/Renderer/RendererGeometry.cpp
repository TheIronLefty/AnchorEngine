#include "RendererInternal.h"

namespace
{
// Periodic value noise, baked once on CPU. All frequencies are integer periods.
float CloudNoise(float u, float v, unsigned period, unsigned seed)
{
    const float x = u * period, y = v * period;
    const unsigned ix = unsigned(x), iy = unsigned(y);
    float fx = x - ix, fy = y - iy;
    fx = fx * fx * (3.f - 2.f * fx);
    fy = fy * fy * (3.f - 2.f * fy);
    auto hash = [&](unsigned a, unsigned b)
    {
        uint32_t h = (a % period) * 374761393u + (b % period) * 668265263u + seed * 2246822519u;
        h = (h ^ (h >> 13)) * 1274126177u;
        return float((h ^ (h >> 16)) & 65535u) / 65535.f;
    };
    const float a = hash(ix, iy), b = hash(ix + 1, iy);
    const float c = hash(ix, iy + 1), d = hash(ix + 1, iy + 1);
    return (a + (b-a)*fx)*(1.f-fy) + (c+(d-c)*fx)*fy;
}
// Periodic cellular noise: distance to the nearest jittered feature point.
float CloudWorley(float u, float v, int period, unsigned seed)
{
    const float x = u * period, y = v * period;
    const int ix = int(x), iy = int(y);
    float nearest = 10.f;
    auto hash = [&](int a, int b, unsigned salt)
    {
        uint32_t h = uint32_t((a % period + period) % period) * 374761393u
                   + uint32_t((b % period + period) % period) * 668265263u
                   + (seed + salt) * 2246822519u;
        h = (h ^ (h >> 13)) * 1274126177u;
        return float((h ^ (h >> 16)) & 65535u) / 65535.f;
    };
    for (int j=-1; j<=1; ++j)
        for (int i=-1; i<=1; ++i)
        {
            float dx = ix+i+.15f+.7f*hash(ix+i,iy+j,0)-x;
            float dy = iy+j+.15f+.7f*hash(ix+i,iy+j,17)-y;
            nearest = std::min(nearest, dx*dx+dy*dy);
        }
    return 1.f-std::min(1.f, std::sqrt(nearest));
}
const TextureData& CloudTexture()
{
    static const TextureData texture = [] {
        TextureData t;
        t.width = t.height = 512;
        t.srgb = false;
        t.pixels.resize(size_t(t.width)*t.height);
        for (unsigned y=0; y<t.height; ++y)
            for (unsigned x=0; x<t.width; ++x)
            {
                const float u=float(x)/t.width, v=float(y)/t.height;
                auto byte = [](float f) { return uint32_t(255.f*f + .5f); };
                // Broad weather mask, cellular billows, and independent edge detail.
                const float weather = .75f*CloudNoise(u,v,3,1)+.25f*CloudNoise(u,v,6,2);
                const float cells = .65f*CloudWorley(u,v,8,3)+.35f*CloudWorley(u,v,16,4);
                const float r = .70f*weather+.30f*cells;
                const float g = .65f*CloudWorley(u,v,24,5)+.35f*CloudWorley(u,v,48,6);
                const float b = CloudWorley(u,v,64,7);
                const float a = CloudNoise(u,v,96,8);
                t.pixels[size_t(y)*t.width+x] = byte(r)|(byte(g)<<8)|(byte(b)<<16)|(byte(a)<<24);
            }
        return t;
    }();
    return texture;
}
}

// ------------------------------------------------------------------------------------------------
// Model upload
// ------------------------------------------------------------------------------------------------
void Renderer::LoadModel(const ModelData& m)
{
    WaitIdle();
    InvalidateShadowCache();
    environmentValid_ = false;

    // Drop the previous scene (GPU is idle, so releasing is safe) and reset all bindless slots.
    resources_.clear();
    materialBuf_.Reset();
    draws_.clear();
    texCount_ = bufCount_ = 0;
    ClearBindlessSlots();

    CHECK(frames_[0].alloc->Reset());
    CHECK(cmd_->Reset(frames_[0].alloc.Get(), nullptr));

    Uploads uploads;

    // Slot 0 is white for color/data maps. Slot 1 is a neutral tangent-space normal.
    TextureData white;
    white.width = white.height = 1;
    white.pixels = {0xFFFFFFFFu};
    white.srgb = true;
    const UINT whiteSlot = CreateTexture(white, uploads);

    TextureData flatNormal;
    flatNormal.width = flatNormal.height = 1;
    flatNormal.pixels = {0xFFFF8080u}; // RGBA = (128, 128, 255, 255)
    flatNormal.srgb = false;
    const UINT flatNormalSlot = CreateTexture(flatNormal, uploads);

    std::vector<UINT> texSlots;
    texSlots.reserve(m.textures.size());
    // A shared image must retain every channel needed by its consumers.
    std::vector<unsigned> roles(m.textures.size(), 0);
    auto mark = [&](int index, unsigned role)
    {
        if (index >= 0 && size_t(index) < roles.size()) roles[index] |= role;
    };
    for (const auto& material : m.materials)
    {
        mark(material.baseColorTexture, 1);
        mark(material.emissiveTexture, 1);
        mark(material.metallicRoughnessTexture, 2);
        mark(material.normalTexture, 4);
        mark(material.occlusionTexture, 8);
    }
    for (size_t i = 0; i < m.textures.size(); ++i)
    {
        const auto& texture = m.textures[i];
        DXGI_FORMAT format = texture.srgb ? DXGI_FORMAT_BC7_UNORM_SRGB : DXGI_FORMAT_BC7_UNORM;
        if (!texture.srgb && roles[i] == 4) format = DXGI_FORMAT_BC5_UNORM;
        if (!texture.srgb && roles[i] == 8) format = DXGI_FORMAT_BC4_UNORM;
        texSlots.push_back(CreateTexture(texture, uploads, format));
    }

    // Reserve a spare material-table descriptor for the sky, without changing
    // existing material indices. If the table is full, clouds are disabled.
    cloudSlot_ = texCount_ < kMaxTextures ? CreateTexture(CloudTexture(), uploads, DXGI_FORMAT_BC7_UNORM) : 0;
    editorTextureSlots_ = texSlots;
    editorOcclusionSlots_.assign(texSlots.size(), kMaxTextures);
    // All material textures have been allocated. Use spare slots for editor-only
    // channel views of the same resources, without copying texture memory.
    for (const MaterialData& material : m.materials)
    {
        const int index = material.occlusionTexture;
        if (index < 0 || size_t(index) >= texSlots.size() ||
            editorOcclusionSlots_[index] != kMaxTextures || texCount_ >= kMaxTextures)
            continue;
        // At this point resources_ contains only textures, in slot order.
        ID3D12Resource* texture = resources_[texSlots[index]].Get();
        const auto desc = texture->GetDesc();
        D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
        view.Format = desc.Format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipLevels = desc.MipLevels;
        view.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
            D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
            D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
            D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
        const UINT slot = texCount_++;
        dev_->CreateShaderResourceView(texture, &view, SrvCpu(slot));
        editorOcclusionSlots_[index] = slot;
    }

    auto textureSlot = [&](int index, UINT fallback) -> UINT
    {
        if (index < 0)
            return fallback;
        if (static_cast<size_t>(index) >= texSlots.size())
            throw std::runtime_error("Material references an invalid texture index.");
        return texSlots[static_cast<size_t>(index)];
    };

    std::vector<GpuMaterial> mats;
    const size_t materialCount = std::max<size_t>(1, m.materials.size());
    mats.reserve(materialCount);
    for (size_t i = 0; i < materialCount; ++i)
    {
        const MaterialData md = i < m.materials.size() ? m.materials[i] : MaterialData{};
        GpuMaterial g = {};
        g.baseColorFactor = md.baseColorFactor;
        g.emissiveFactor = md.emissiveFactor;
        g.metallicFactor = md.metallicFactor;
        g.roughnessFactor = md.roughnessFactor;
        g.normalScale = md.normalScale;
        g.occlusionStrength = md.occlusionStrength;
        g.alphaCutoff = md.alphaCutoff;
        g.baseColorTexture = textureSlot(md.baseColorTexture, whiteSlot);
        g.metallicRoughnessTexture = textureSlot(md.metallicRoughnessTexture, whiteSlot);
        g.normalTexture = textureSlot(md.normalTexture, flatNormalSlot);
        g.emissiveTexture = textureSlot(md.emissiveTexture, whiteSlot);
        g.occlusionTexture = textureSlot(md.occlusionTexture, whiteSlot);
        g.alphaMode = static_cast<uint32_t>(md.alphaMode);
        g.pad0 = resources_[g.normalTexture]->GetDesc().Format == DXGI_FORMAT_BC5_UNORM ? 1u : 0u;
        mats.push_back(g);
    }
    materialBuf_ = CreateDefaultBuffer(mats.data(), mats.size() * sizeof(GpuMaterial), uploads);

    // Pack all primitive vertex streams into a small number of large raw-buffer pages.
    // A normal-sized scene uses one gBuffers[] descriptor regardless of primitive count.
    // Pages cap byte offsets and raw SRV element counts well below their 32-bit limits.
    constexpr UINT64 kGeometryPageBytes = 256ull * 1024ull * 1024ull;
    constexpr UINT64 kMaxRawBufferBytes = static_cast<UINT64>(UINT_MAX) & ~UINT64(3);
    struct MeshGeometryLocation
    {
        UINT pageIndex = 0;
        UINT vertexByteOffset = 0;
    };
    std::vector<MeshGeometryLocation> geometryLocations(m.meshes.size());
    std::vector<std::vector<size_t>> pageMeshes;
    std::vector<UINT64> pageByteSizes;

    for (size_t meshIndex = 0; meshIndex < m.meshes.size(); ++meshIndex)
    {
        const MeshData& md = m.meshes[meshIndex];
        if (md.vertices.empty())
            throw std::runtime_error("Cannot upload mesh " + std::to_string(meshIndex) +
                                     ": it has no vertices.");

        const UINT64 meshBytes = static_cast<UINT64>(md.vertices.size()) * sizeof(Vertex);
        if (meshBytes > kMaxRawBufferBytes)
            throw std::runtime_error("Mesh " + std::to_string(meshIndex) +
                                     " exceeds the 32-bit ByteAddressBuffer address range.");

        bool startNewPage = pageMeshes.empty();
        if (!startNewPage)
        {
            const UINT64 used = pageByteSizes.back();
            startNewPage = used >= kGeometryPageBytes || meshBytes > kGeometryPageBytes - used;
        }
        if (startNewPage)
        {
            pageMeshes.emplace_back();
            pageByteSizes.push_back(0);
        }

        const UINT64 byteOffset = pageByteSizes.back();
        if (byteOffset > UINT_MAX || meshBytes > kMaxRawBufferBytes - byteOffset)
            throw std::runtime_error("Geometry page exceeds the 32-bit ByteAddressBuffer address range.");
        geometryLocations[meshIndex] = {static_cast<UINT>(pageMeshes.size() - 1),
                                        static_cast<UINT>(byteOffset)};
        pageMeshes.back().push_back(meshIndex);
        pageByteSizes.back() += meshBytes;
    }

    // Create one GPU raw SRV per page. Staging copies directly from the source MeshData arrays,
    // avoiding a second scene-sized CPU vertex array during large GLTF imports.
    std::vector<UINT> geometryPageSlots;
    geometryPageSlots.reserve(pageMeshes.size());
    for (size_t pageIndex = 0; pageIndex < pageMeshes.size(); ++pageIndex)
    {
        const UINT64 pageBytes = pageByteSizes[pageIndex];
        if (pageBytes == 0 || (pageBytes & 3u) != 0 || pageBytes / 4 > UINT_MAX)
            throw std::runtime_error("Invalid packed geometry page size.");
        if (bufCount_ >= kMaxBuffers)
            throw std::runtime_error(
                "Out of geometry page descriptor slots. Increase kMaxBuffers or reduce the geometry page size.");

        ComPtr<ID3D12Resource> buffer;
        D3D12_HEAP_PROPERTIES defaultHeap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
        D3D12_RESOURCE_DESC bufferDesc = BufferDesc(pageBytes);
        CHECK(dev_->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)));

        ComPtr<ID3D12Resource> upload = CreateUploadBuffer(pageBytes);
        uint8_t* mapped = nullptr;
        CHECK(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped)));
        for (size_t meshIndex : pageMeshes[pageIndex])
        {
            const MeshData& md = m.meshes[meshIndex];
            const UINT64 byteOffset = geometryLocations[meshIndex].vertexByteOffset;
            const UINT64 meshBytes = static_cast<UINT64>(md.vertices.size()) * sizeof(Vertex);
            std::memcpy(mapped + byteOffset, md.vertices.data(), static_cast<size_t>(meshBytes));
        }
        upload->Unmap(0, nullptr);

        cmd_->CopyBufferRegion(buffer.Get(), 0, upload.Get(), 0, pageBytes);
        D3D12_RESOURCE_BARRIER pageBarrier = Transition(buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cmd_->ResourceBarrier(1, &pageBarrier);
        uploads.push_back(upload);

        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.NumElements = static_cast<UINT>(pageBytes / 4);
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        const UINT local = bufCount_++;
        dev_->CreateShaderResourceView(buffer.Get(), &srv, SrvCpu(kMaxTextures + local));
        resources_.push_back(buffer);
        geometryPageSlots.push_back(local);
    }

    struct GpuMesh
    {
        UINT vb;
        UINT vertexByteOffset;
        D3D12_INDEX_BUFFER_VIEW ibv;
        UINT indexCount;
        XMFLOAT3 boundsCenter, boundsExtent;
    };
    std::vector<GpuMesh> meshes;
    meshes.reserve(m.meshes.size());
    for (size_t meshIndex = 0; meshIndex < m.meshes.size(); ++meshIndex)
    {
        const MeshData& md = m.meshes[meshIndex];
        GpuMesh g{};
        g.vb = geometryPageSlots[geometryLocations[meshIndex].pageIndex];
        g.vertexByteOffset = geometryLocations[meshIndex].vertexByteOffset;
        {
            XMFLOAT3 lo = md.vertices.front().pos;
            XMFLOAT3 hi = md.vertices.front().pos;
            for (const Vertex& v : md.vertices)
            {
                lo.x = std::min(lo.x, v.pos.x);
                lo.y = std::min(lo.y, v.pos.y);
                lo.z = std::min(lo.z, v.pos.z);
                hi.x = std::max(hi.x, v.pos.x);
                hi.y = std::max(hi.y, v.pos.y);
                hi.z = std::max(hi.z, v.pos.z);
            }
            g.boundsCenter = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
            g.boundsExtent = {(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f};
        }
        {
            const UINT64 ibBytes = md.indices.size() * sizeof(uint32_t);
            ComPtr<ID3D12Resource> ib =
                CreateDefaultBuffer(md.indices.data(), ibBytes, uploads, D3D12_RESOURCE_STATE_INDEX_BUFFER);
            g.ibv = {ib->GetGPUVirtualAddress(), (UINT)ibBytes, DXGI_FORMAT_R32_UINT};
            resources_.push_back(ib);
        }
        g.indexCount = (UINT)md.indices.size();
        meshes.push_back(g);
    }

    draws_.clear();
    for (const NodeData& n : m.nodes)
    {
        if (n.mesh < 0 || static_cast<size_t>(n.mesh) >= meshes.size())
            throw std::runtime_error("Node references an invalid mesh index.");
        if (n.material < 0 || static_cast<size_t>(n.material) >= materialCount)
            throw std::runtime_error("Node references an invalid material index.");
        const GpuMesh& g = meshes[static_cast<size_t>(n.mesh)];
        Draw draw{};
        draw.vb = g.vb;
        draw.vertexByteOffset = g.vertexByteOffset;
        draw.indexCount = g.indexCount;
        draw.material = static_cast<UINT>(n.material);
        draw.ibv = g.ibv;
        draw.world = n.world;
        draw.localCenter = g.boundsCenter;
        draw.localExtent = g.boundsExtent;
        const XMVECTOR worldCenter =
            XMVector3TransformCoord(XMLoadFloat3(&g.boundsCenter), XMLoadFloat4x4(&n.world));
        XMStoreFloat3(&draw.sortCenter, worldCenter);
        draw.boundsExtent = TransformExtents(g.boundsExtent, XMLoadFloat4x4(&n.world));
        draw.masked = n.material < static_cast<int>(m.materials.size()) &&
                      m.materials[static_cast<size_t>(n.material)].alphaMode == MaterialAlphaMode::Mask;
        draw.transparent = n.material < static_cast<int>(m.materials.size()) &&
                           m.materials[static_cast<size_t>(n.material)].alphaMode == MaterialAlphaMode::Blend;
        draws_.push_back(draw);
    }

    CHECK(cmd_->Close());
    ID3D12CommandList* lists[] = {cmd_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    WaitIdle(); // uploads can be released afterwards
}

// ------------------------------------------------------------------------------------------------
// Frame
// ------------------------------------------------------------------------------------------------
XMFLOAT4X4 Renderer::EditorWorld(size_t index) const
{
    return draws_.at(index).world;
}
XMFLOAT3 Renderer::EditorCenter(size_t index) const
{
    return draws_.at(index).sortCenter;
}
void Renderer::EditorSetWorld(size_t index, const XMFLOAT4X4& world)
{
    Draw& d = draws_.at(index);
    if (std::memcmp(&d.world, &world, sizeof(world)) == 0)
        return;
    d.world = world;
    const XMMATRIX m = XMLoadFloat4x4(&world);
    XMStoreFloat3(&d.sortCenter, XMVector3TransformCoord(XMLoadFloat3(&d.localCenter), m));
    d.boundsExtent = TransformExtents(d.localExtent, m);
    InvalidateShadowCache();
}
