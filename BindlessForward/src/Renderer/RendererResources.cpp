#include "RendererInternal.h"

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

UINT Renderer::CreateTexture(const TextureData& t, Uploads& uploads)
{
    if (texCount_ >= kMaxTextures)
        throw std::runtime_error("Out of bindless texture slots.");

    // Build mip levels on the CPU. Color textures are averaged in linear light;
    // normal/metallic-roughness/occlusion textures remain in linear data space.
    std::vector<std::vector<uint32_t>> mips;
    std::vector<UINT> mw, mh;
    mips.push_back(t.pixels);
    mw.push_back(t.width);
    mh.push_back(t.height);
    while (mw.back() > 1 || mh.back() > 1)
    {
        const UINT pw = mw.back(), ph = mh.back();
        const UINT nw = std::max(1u, pw / 2), nh = std::max(1u, ph / 2);
        std::vector<uint32_t> next(size_t(nw) * nh);
        const std::vector<uint32_t>& src = mips.back();
        for (UINT y = 0; y < nh; ++y)
        {
            for (UINT x = 0; x < nw; ++x)
            {
                float acc[4] = {0, 0, 0, 0};
                for (UINT dy = 0; dy < 2; ++dy)
                {
                    for (UINT dx = 0; dx < 2; ++dx)
                    {
                        const UINT sx = std::min(x * 2 + dx, pw - 1);
                        const UINT sy = std::min(y * 2 + dy, ph - 1);
                        const uint32_t px = src[size_t(sy) * pw + sx];
                        for (int c = 0; c < 4; ++c)
                        {
                            float value = float((px >> (8 * c)) & 0xFFu) * (1.0f / 255.0f);
                            if (t.srgb && c < 3)
                                value = SrgbToLinear(value);
                            acc[c] += value;
                        }
                    }
                }
                uint32_t packed = 0;
                for (int c = 0; c < 4; ++c)
                {
                    float value = acc[c] * 0.25f;
                    if (t.srgb && c < 3)
                        value = LinearToSrgb(value);
                    const uint32_t byteValue =
                        (uint32_t)std::lround(std::max(0.0f, std::min(value, 1.0f)) * 255.0f);
                    packed |= byteValue << (8 * c);
                }
                next[size_t(y) * nw + x] = packed;
            }
        }
        mips.push_back(std::move(next));
        mw.push_back(nw);
        mh.push_back(nh);
    }
    const UINT nm = (UINT)mips.size();

    ComPtr<ID3D12Resource> tex;
    const DXGI_FORMAT textureFormat = t.srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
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
                        &mips[i][size_t(r) * mw[i]], size_t(mw[i]) * 4);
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
