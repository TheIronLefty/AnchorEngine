#include "RendererInternal.h"
#include <d3d11.h>
#include <DirectXTex.h>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "DirectXTex.lib")
#pragma comment(lib, "d3d11.lib")

namespace
{
// The importer is synchronous; the immediate context is used only here.
ID3D11Device* GetCompressionDevice(IDXGIFactory6* factory, ID3D12Device* rendererDevice)
{
    static ComPtr<ID3D11Device> device;
    static LUID adapterLuid = {};
    static bool attempted = false;
    const LUID luid = rendererDevice->GetAdapterLuid();
    if (!attempted || luid.LowPart != adapterLuid.LowPart || luid.HighPart != adapterLuid.HighPart)
    {
        device.Reset();
        attempted = true;
        adapterLuid = luid;
        ComPtr<IDXGIAdapter> adapter;
        HRESULT hr = factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter));
        if (SUCCEEDED(hr))
        {
            const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0 };
            hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   0, levels, 1, D3D11_SDK_VERSION,
                                   device.GetAddressOf(), nullptr, nullptr);
        }
        if (FAILED(hr))
        {
            device.Reset();
            OutputDebugStringA("Texture compression: D3D11 unavailable; using CPU.\n");
        }
    }
    return device.Get();
}

// Cache key includes the decoded pixels, dimensions, format and encoder revision.
std::filesystem::path TextureCachePath(const TextureData& t, DXGI_FORMAT format)
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        return {};
    BCRYPT_HASH_HANDLE hash = nullptr;
    unsigned char digest[32] = {};
    uint32_t header[] = {1, t.width, t.height, uint32_t(format), uint32_t(t.srgb)};
    bool ok = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    if (ok)
        ok = BCryptHashData(hash, reinterpret_cast<PUCHAR>(header), sizeof(header), 0) >= 0 &&
             t.pixels.size() <= ULONG_MAX / sizeof(uint32_t) &&
             BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<uint32_t*>(t.pixels.data())),
                            ULONG(t.pixels.size() * sizeof(uint32_t)), 0) >= 0 &&
             BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (!ok) return {};
    std::wstring name;
    for (unsigned char byte : digest)
    {
        constexpr wchar_t hex[] = L"0123456789abcdef";
        name += hex[byte >> 4];
        name += hex[byte & 15];
    }
    return std::filesystem::path(L"TextureCache") / (name + L".dds");
}
}


D3D12_CPU_DESCRIPTOR_HANDLE Renderer::SrvCpu(UINT heapSlot) const
{
    D3D12_CPU_DESCRIPTOR_HANDLE h = srvHeap_->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(heapSlot) * srvInc_;
    return h;
}

D3D12_CPU_DESCRIPTOR_HANDLE Renderer::ShadowDsv(UINT cascade) const
{
    auto h = dsvHeap_->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(1 + cascade) * dsvInc_;
    return h;
}

void Renderer::EnsureShadowMaps()
{
    const UINT resolution = static_cast<UINT>(shadowSettings_.resolution);
    const UINT count = static_cast<UINT>(shadowSettings_.cascadeCount);
    if (shadowMap_ && resolution == shadowResolution_ && count == shadowCascadeCount_)
        return;
    // Descriptor replacement must not race any previously submitted frames.
    if (shadowMap_)
        WaitIdle();
    shadowMap_.Reset();
    InvalidateShadowCache();
    D3D12_RESOURCE_DESC desc = Tex2DDesc(DXGI_FORMAT_R32_TYPELESS, resolution, resolution, 1,
                                         D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    desc.DepthOrArraySize = static_cast<UINT16>(count);
    D3D12_CLEAR_VALUE clear = {};
    clear.Format = DXGI_FORMAT_D32_FLOAT;
    clear.DepthStencil.Depth = 1.0f;
    const auto heap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    CHECK(dev_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &clear,
                                        IID_PPV_ARGS(&shadowMap_)));
    for (UINT c = 0; c < count; ++c)
    {
        D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {};
        dsv.Format = DXGI_FORMAT_D32_FLOAT;
        dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        dsv.Texture2DArray.FirstArraySlice = c;
        dsv.Texture2DArray.ArraySize = 1;
        dev_->CreateDepthStencilView(shadowMap_.Get(), &dsv, ShadowDsv(c));
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2DArray.MipLevels = 1;
    srv.Texture2DArray.ArraySize = count;
    // Also covers first allocation after frames with a null SRV were submitted.
    if (!shadowResolution_)
        WaitIdle();
    dev_->CreateShaderResourceView(shadowMap_.Get(), &srv, SrvCpu(kShadowSlot));
    shadowResolution_ = resolution;
    shadowCascadeCount_ = count;
}

void Renderer::CreateSizeDependent()
{
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < kFrames; ++i)
    {
        CHECK(swap_->GetBuffer(i, IID_PPV_ARGS(&backBuffers_[i])));
        D3D12_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        dev_->CreateRenderTargetView(backBuffers_[i].Get(), &rd, rtv);
        rtv.ptr += rtvInc_;
    }

    // Second set of views in plain UNORM so the UI is blended in gamma space (looks like a normal UI).
    for (UINT i = 0; i < kFrames; ++i)
    {
        D3D12_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        dev_->CreateRenderTargetView(backBuffers_[i].Get(), &rd, rtv);
        rtv.ptr += rtvInc_;
    }

    // Shared HDR target is safe across frames: direct queue ordering and the AO completion wait serialize accesses.
    auto hdrFlags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (aoFullComputeSupported_)
        hdrFlags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_RESOURCE_DESC hd = Tex2DDesc(hdrFormat_, width_, height_, 1, hdrFlags);
    D3D12_CLEAR_VALUE hc = {};
    hc.Format = hdrFormat_;
    hc.Color[0] = 0.04f;
    hc.Color[1] = 0.06f;
    hc.Color[2] = 0.09f;
    hc.Color[3] = 1.0f;
    auto hdrHeap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    CHECK(dev_->CreateCommittedResource(&hdrHeap, D3D12_HEAP_FLAG_NONE, &hd,
                                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &hc,
                                        IID_PPV_ARGS(&hdrScene_)));
    dev_->CreateRenderTargetView(hdrScene_.Get(), nullptr, rtv);
    D3D12_SHADER_RESOURCE_VIEW_DESC hs = {};
    hs.Format = hd.Format;
    hs.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    hs.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    hs.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(hdrScene_.Get(), &hs, SrvCpu(kHdrSlot));
    if (aoFullComputeSupported_)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u = {};
        u.Format = hdrFormat_;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev_->CreateUnorderedAccessView(hdrScene_.Get(), nullptr, &u, SrvCpu(kAOHdrUavSlot));
    }

    D3D12_RESOURCE_DESC dd =
        Tex2DDesc(DXGI_FORMAT_R32_TYPELESS, width_, height_, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    D3D12_CLEAR_VALUE cv = {};
    cv.Format = DXGI_FORMAT_D32_FLOAT;
    cv.DepthStencil.Depth = 1.0f;
    D3D12_HEAP_PROPERTIES hp = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    CHECK(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv,
                                        IID_PPV_ARGS(&depth_)));
    D3D12_DEPTH_STENCIL_VIEW_DESC depthView = {};
    depthView.Format = DXGI_FORMAT_D32_FLOAT;
    depthView.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    dev_->CreateDepthStencilView(depth_.Get(), &depthView, dsvHeap_->GetCPUDescriptorHandleForHeapStart());
    // Independent read-only DSV for the sky while the compute queue reads depth.
    auto readOnlyDsv = dsvHeap_->GetCPUDescriptorHandleForHeapStart();
    readOnlyDsv.ptr += SIZE_T(1 + kMaxCascades) * dsvInc_;
    depthView.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
    dev_->CreateDepthStencilView(depth_.Get(), &depthView, readOnlyDsv);
    D3D12_SHADER_RESOURCE_VIEW_DESC ds = hs;
    ds.Format = DXGI_FORMAT_R32_FLOAT;
    dev_->CreateShaderResourceView(depth_.Get(), &ds, SrvCpu(kDepthSlot));

    // Full-resolution depth atlas, padded half-resolution raw AO atlas, half-resolution filter.
    for (UINT i = 0; i < 3; ++i)
    {
        auto& target = i == 0 ? aoLinear_ : (i == 1 ? aoRaw_ : aoFiltered_);
        DXGI_FORMAT fmt = i == 0 ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R8_UNORM;
        const UINT hw = (width_ + 1) / 2, hh = (height_ + 1) / 2;
        const UINT tw = i == 0 ? ((width_ + 3) & ~3u) : (i == 1 ? ((hw + 3) & ~3u) : hw);
        const UINT th = i == 0 ? ((height_ + 3) & ~3u) : (i == 1 ? ((hh + 3) & ~3u) : hh);
        auto flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if ((i != 0 && aoComputeSupported_) || (i == 0 && aoFullComputeSupported_))
            flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        auto ad = Tex2DDesc(fmt, tw, th, 1, flags);
        D3D12_SHADER_RESOURCE_VIEW_DESC as = hs;
        as.Format = fmt;
        CHECK(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &ad,
                                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                            IID_PPV_ARGS(&target)));
        rtv.ptr += rtvInc_;
        dev_->CreateRenderTargetView(target.Get(), nullptr, rtv);
        dev_->CreateShaderResourceView(target.Get(), &as, SrvCpu(kAOLinearSlot + i));
        if ((i != 0 && aoComputeSupported_) || (i == 0 && aoFullComputeSupported_))
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC u = {};
            u.Format = fmt;
            u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            dev_->CreateUnorderedAccessView(target.Get(), nullptr, &u,
                                            SrvCpu(i == 0 ? kAOLinearUavSlot : kAORawUavSlot + i - 1));
        }
    }
    if (aoBentSupported_)
    {
        const UINT hw = (width_ + 1) / 2, hh = (height_ + 1) / 2;
        for (UINT i = 0; i < 2; ++i)
        {
            auto& target = i == 0 ? aoBentRaw_ : aoBentFiltered_;
            const UINT tw = i == 0 ? ((hw + 3) & ~3u) : hw;
            const UINT th = i == 0 ? ((hh + 3) & ~3u) : hh;
            auto desc =
                Tex2DDesc(DXGI_FORMAT_R8G8B8A8_UNORM, tw, th, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            CHECK(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                IID_PPV_ARGS(&target)));
            target->SetName(i == 0 ? L"AO bent raw / vertical" : L"AO bent horizontal");
            D3D12_SHADER_RESOURCE_VIEW_DESC as = hs;
            as.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            dev_->CreateShaderResourceView(target.Get(), &as, SrvCpu(kAOBentRawSlot + i));
            D3D12_UNORDERED_ACCESS_VIEW_DESC u = {};
            u.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            dev_->CreateUnorderedAccessView(target.Get(), nullptr, &u, SrvCpu(kAOBentRawUavSlot + i));
        }
    }
}

// ------------------------------------------------------------------------------------------------
// Resource helpers
// ------------------------------------------------------------------------------------------------
ComPtr<ID3D12Resource> Renderer::CreateUploadBuffer(UINT64 size)
{
    ComPtr<ID3D12Resource> r;
    D3D12_HEAP_PROPERTIES hp = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
    D3D12_RESOURCE_DESC bd = BufferDesc(size);
    CHECK(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                        nullptr, IID_PPV_ARGS(&r)));
    return r;
}

ComPtr<ID3D12Resource> Renderer::CreateDefaultBuffer(const void* data, UINT64 bytes, Uploads& uploads,
                                                     D3D12_RESOURCE_STATES finalState)
{
    ComPtr<ID3D12Resource> buf;
    D3D12_HEAP_PROPERTIES hp = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    D3D12_RESOURCE_DESC bd = BufferDesc(bytes);
    CHECK(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                        nullptr, IID_PPV_ARGS(&buf)));

    ComPtr<ID3D12Resource> up = CreateUploadBuffer(bytes);
    void* mapped = nullptr;
    CHECK(up->Map(0, nullptr, &mapped));
    std::memcpy(mapped, data, size_t(bytes));
    up->Unmap(0, nullptr);

    cmd_->CopyBufferRegion(buf.Get(), 0, up.Get(), 0, bytes);
    D3D12_RESOURCE_BARRIER b = Transition(buf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, finalState);
    cmd_->ResourceBarrier(1, &b);
    uploads.push_back(up);
    return buf;
}

UINT Renderer::CreateTexture(const TextureData& t, Uploads& uploads, DXGI_FORMAT requestedFormat)
{
    if (texCount_ >= kMaxTextures)
        throw std::runtime_error("Out of bindless texture slots.");

    const DXGI_FORMAT sourceFormat = t.srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    // D3D12 requires block-aligned base dimensions for BC resources.
    bool canCompress = requestedFormat != DXGI_FORMAT_UNKNOWN &&
                             t.width % 4 == 0 && t.height % 4 == 0;
    DXGI_FORMAT textureFormat = canCompress ? requestedFormat : sourceFormat;
    DirectX::ScratchImage mipChain, compressed;
    const auto cachePath = canCompress ? TextureCachePath(t, textureFormat) : std::filesystem::path{};
    size_t expectedMipCount = 1;
    for (UINT size = std::max(t.width, t.height); size > 1; size /= 2) ++expectedMipCount;
    bool cacheHit = false;
    if (!cachePath.empty())
    {
        DirectX::TexMetadata metadata = {};
        cacheHit = SUCCEEDED(DirectX::LoadFromDDSFile(cachePath.c_str(), DirectX::DDS_FLAGS_NONE,
                                                     &metadata, compressed)) &&
                   metadata.width == t.width && metadata.height == t.height &&
                   metadata.format == textureFormat && metadata.arraySize == 1 &&
                   metadata.mipLevels == expectedMipCount &&
                   metadata.dimension == DirectX::TEX_DIMENSION_TEXTURE2D;
    }
    if (!cacheHit)
    {
        DirectX::Image source = {};
        source.width = t.width;
        source.height = t.height;
        source.format = sourceFormat;
        source.rowPitch = size_t(t.width) * 4;
        source.slicePitch = source.rowPitch * t.height;
        source.pixels = reinterpret_cast<uint8_t*>(const_cast<uint32_t*>(t.pixels.data()));
        if (expectedMipCount == 1)
            CHECK(mipChain.InitializeFromImage(source));
        else
            CHECK(DirectX::GenerateMipMaps(source, DirectX::TEX_FILTER_DEFAULT, 0, mipChain));
        if (textureFormat == DXGI_FORMAT_BC5_UNORM)
        {
            // Normalize averaged tangent-space normals before discarding Z.
            for (size_t level = 1; level < mipChain.GetImageCount(); ++level)
            {
                const auto* mip = mipChain.GetImage(level, 0, 0);
                for (size_t y = 0; y < mip->height; ++y)
                    for (size_t x = 0; x < mip->width; ++x)
                    {
                        auto* pixel = mip->pixels + y * mip->rowPitch + x * 4;
                        float nx = pixel[0] / 127.5f - 1.0f;
                        float ny = pixel[1] / 127.5f - 1.0f;
                        float nz = pixel[2] / 127.5f - 1.0f;
                        float length = std::sqrt(nx*nx + ny*ny + nz*nz);
                        if (length > 1e-6f)
                        {
                            pixel[0] = uint8_t(std::lround((nx / length * 0.5f + 0.5f) * 255.0f));
                            pixel[1] = uint8_t(std::lround((ny / length * 0.5f + 0.5f) * 255.0f));
                        }
                    }
            }
        }
        if (canCompress)
        {
            auto flags = DirectX::TEX_COMPRESS_PARALLEL;
            if (textureFormat == DXGI_FORMAT_BC7_UNORM || textureFormat == DXGI_FORMAT_BC7_UNORM_SRGB)
                flags = DirectX::TEX_COMPRESS_FLAGS(flags | DirectX::TEX_COMPRESS_BC7_QUICK);
            const bool isBC7 = textureFormat == DXGI_FORMAT_BC7_UNORM ||
                               textureFormat == DXGI_FORMAT_BC7_UNORM_SRGB;
            const auto start = std::chrono::steady_clock::now();
            HRESULT compressionResult = E_FAIL;
            bool usedGpu = false;
            if (isBC7)
            {
                if (auto* device = GetCompressionDevice(factory_.Get(), dev_.Get()))
                {
                    compressionResult = DirectX::Compress(
                        device, mipChain.GetImages(), mipChain.GetImageCount(),
                        mipChain.GetMetadata(), textureFormat,
                        DirectX::TEX_COMPRESS_BC7_QUICK, 1.0f, compressed);
                    usedGpu = SUCCEEDED(compressionResult);
                    if (!usedGpu)
                        OutputDebugStringA("Texture compression: GPU BC7 failed; retrying on CPU.\n");
                }
            }
            if (!usedGpu)
            {
                compressed.Release();
                compressionResult = DirectX::Compress(
                    mipChain.GetImages(), mipChain.GetImageCount(),
                    mipChain.GetMetadata(), textureFormat, flags, 0.5f, compressed);
                if (compressionResult == E_NOTIMPL)
                {
                    compressed.Release();
                    compressionResult = DirectX::Compress(
                        mipChain.GetImages(), mipChain.GetImageCount(),
                        mipChain.GetMetadata(), textureFormat,
                        isBC7 ? DirectX::TEX_COMPRESS_BC7_QUICK : DirectX::TEX_COMPRESS_DEFAULT,
                        0.5f, compressed);
                }
            }
            const double elapsedMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
            char message[192];
            std::snprintf(message, sizeof(message),
                          "Texture compression: %u x %u, DXGI %u, %s, %.1f ms, hr=0x%08lX\n",
                          t.width, t.height, unsigned(textureFormat), usedGpu ? "GPU" : "CPU",
                          elapsedMs, static_cast<unsigned long>(compressionResult));
            OutputDebugStringA(message);
            if (FAILED(compressionResult))
            {
                canCompress = false;
                textureFormat = sourceFormat;
            }
            if (canCompress && !cachePath.empty())
            {
                std::error_code error;
                std::filesystem::create_directories(cachePath.parent_path(), error);
                if (!error)
                    DirectX::SaveToDDSFile(compressed.GetImages(), compressed.GetImageCount(),
                                           compressed.GetMetadata(), DirectX::DDS_FLAGS_NONE, cachePath.c_str());
            }
        }
    }
    const auto& image = canCompress ? compressed : mipChain;
    const UINT nm = UINT(image.GetMetadata().mipLevels);
    ComPtr<ID3D12Resource> tex;
    D3D12_RESOURCE_DESC td = Tex2DDesc(textureFormat, t.width, t.height, (UINT16)nm);
    D3D12_HEAP_PROPERTIES hp = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    CHECK(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST,
                                        nullptr, IID_PPV_ARGS(&tex)));

    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(nm);
    std::vector<UINT> rows(nm);
    std::vector<UINT64> rowBytes(nm);
    UINT64 total = 0;
    dev_->GetCopyableFootprints(&td, 0, nm, 0, fp.data(), rows.data(), rowBytes.data(), &total);

    ComPtr<ID3D12Resource> up = CreateUploadBuffer(total);
    uint8_t* mapped = nullptr;
    CHECK(up->Map(0, nullptr, (void**)&mapped));
    for (UINT i = 0; i < nm; ++i)
        for (UINT r = 0; r < rows[i]; ++r)
            std::memcpy(mapped + fp[i].Offset + size_t(r) * fp[i].Footprint.RowPitch,
                        image.GetImage(i, 0, 0)->pixels + size_t(r) * image.GetImage(i, 0, 0)->rowPitch,
                        size_t(rowBytes[i]));
    up->Unmap(0, nullptr);

    for (UINT i = 0; i < nm; ++i)
    {
        D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
        dst.pResource = tex.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = i;
        src.pResource = up.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = fp[i];
        cmd_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    D3D12_RESOURCE_BARRIER b =
        Transition(tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    cmd_->ResourceBarrier(1, &b);

    D3D12_SHADER_RESOURCE_VIEW_DESC s = {};
    s.Format = textureFormat;
    s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    s.Texture2D.MipLevels = nm;
    const UINT slot = texCount_++;
    dev_->CreateShaderResourceView(tex.Get(), &s, SrvCpu(slot));

    uploads.push_back(up);
    resources_.push_back(tex);
    return slot; // index into gTextures[] (== heap slot, since the texture table starts at heap 0)
}

// ------------------------------------------------------------------------------------------------
// Bindless slot reset + ImGui
// ------------------------------------------------------------------------------------------------
// Fill every bindless slot with a null descriptor so the whole table is always valid
// (also used when swapping scenes so no descriptor points at a released resource).
void Renderer::ClearBindlessSlots()
{
    for (UINT i = 0; i < kMaxTextures; ++i)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC s = {};
        s.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(nullptr, &s, SrvCpu(i));
    }
    for (UINT i = 0; i < kMaxBuffers; ++i)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC s = {};
        s.Format = DXGI_FORMAT_R32_TYPELESS;
        s.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Buffer.NumElements = 1;
        s.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        dev_->CreateShaderResourceView(nullptr, &s, SrvCpu(kMaxTextures + i));
    }
}
