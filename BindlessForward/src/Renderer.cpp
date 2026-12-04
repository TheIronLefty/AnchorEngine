#include "Renderer.h"

#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "imgui_impl_win32.h"

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace DirectX;

namespace
{
struct FrameConstants // matches cbuffer Frame in Forward.hlsl
{
    XMFLOAT4X4 viewProj;
    XMFLOAT3   camPos;     float pad0;
    XMFLOAT3   lightDir;   float pad1;
    XMFLOAT3   lightColor; float ambient;
};

struct GpuMaterial // matches struct Material in Forward.hlsl
{
    XMFLOAT4 baseColor;
    uint32_t albedoSlot;
    float    shininess;
    float    pad[2];
};
static_assert(sizeof(GpuMaterial) == 32, "GpuMaterial layout");
static_assert(sizeof(Vertex) == 32, "Vertex layout");
static_assert(sizeof(FrameConstants) <= 256, "Frame CB must fit in 256 bytes");

constexpr UINT kCbSize = 256;

std::wstring ExeDir()
{
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s(p);
    return s.substr(0, s.find_last_of(L"\\/") + 1);
}

ComPtr<ID3DBlob> CompileShader(const std::wstring& path, const char* entry, const char* target)
{
    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS;
#ifdef _DEBUG
    flags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#else
    flags |= D3DCOMPILE_OPTIMIZATION_LEVEL3;
#endif
    ComPtr<ID3DBlob> code, err;
    HRESULT hr = D3DCompileFromFile(path.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE, entry, target, flags, 0, &code, &err);
    if (FAILED(hr)) {
        std::string msg = "Shader compile failed: ";
        msg += err ? (const char*)err->GetBufferPointer() : "(Forward.hlsl not found next to the exe?)";
        throw std::runtime_error(msg);
    }
    return code;
}
} // namespace

Renderer::~Renderer()
{
    if (queue_ && fence_) WaitIdle();
    if (imguiReady_) {
        ImGui_ImplDX12_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
    }
    if (fenceEvent_) CloseHandle(fenceEvent_);
}

// ------------------------------------------------------------------------------------------------
// Init
// ------------------------------------------------------------------------------------------------
void Renderer::Init(HWND hwnd, UINT w, UINT h)
{
    width_  = w;
    height_ = h;

    UINT factoryFlags = 0;
#ifdef _DEBUG
    {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) {
            dbg->EnableDebugLayer();
            factoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
        }
    }
#endif
    CHECK(CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&factory_)));

    // Tearing (uncapped, no vsync) is optional; needed for a clean vsync-off in windowed flip-model.
    {
        BOOL t = FALSE;
        if (SUCCEEDED(factory_->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &t, sizeof(t)))) tearing_ = (t == TRUE);
    }

    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; SUCCEEDED(factory_->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))); ++i) {
        DXGI_ADAPTER_DESC1 d;
        adapter->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), nullptr)))
            break;
        adapter.Reset();
    }
    if (!adapter) throw std::runtime_error("No D3D12 (feature level 12_0) GPU found.");
    CHECK(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev_)));

    // Large descriptor tables with dynamic indexing need Resource Binding Tier 2+.
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts = {};
    CHECK(dev_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts)));
    if (opts.ResourceBindingTier < D3D12_RESOURCE_BINDING_TIER_2)
        throw std::runtime_error("GPU does not support Resource Binding Tier 2 (needed for bindless).");

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK(dev_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_)));

    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width            = w;
    sd.Height           = h;
    sd.Format           = DXGI_FORMAT_R8G8B8A8_UNORM; // sRGB is applied through the RTV format
    sd.SampleDesc.Count = 1;
    sd.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount      = kFrames;
    sd.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags            = tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    ComPtr<IDXGISwapChain1> sc1;
    CHECK(factory_->CreateSwapChainForHwnd(queue_.Get(), hwnd, &sd, nullptr, nullptr, &sc1));
    factory_->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    CHECK(sc1.As(&swap_));

    auto makeHeap = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, UINT n, bool shaderVisible, ComPtr<ID3D12DescriptorHeap>& out) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type           = type;
        hd.NumDescriptors = n;
        hd.Flags          = shaderVisible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        CHECK(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&out)));
    };
    makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kFrames * 2, false, rtvHeap_); // [0,kFrames): sRGB views (scene), [kFrames,2*kFrames): UNORM views (UI)
    makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false, dsvHeap_);
    makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kMaxTextures + kMaxBuffers + 1, true, srvHeap_);
    rtvInc_ = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    srvInc_ = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    // Per-frame allocator + persistently mapped constant buffer.
    for (Frame& f : frames_) {
        CHECK(dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.alloc)));
        f.cb = CreateUploadBuffer(kCbSize);
        CHECK(f.cb->Map(0, nullptr, (void**)&f.cbPtr));
    }
    CHECK(dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames_[0].alloc.Get(), nullptr, IID_PPV_ARGS(&cmd_)));
    CHECK(cmd_->Close());

    CHECK(dev_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)));
    fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    ClearBindlessSlots();

    CreateSizeDependent();
    CreatePipeline();
}

D3D12_CPU_DESCRIPTOR_HANDLE Renderer::SrvCpu(UINT heapSlot) const
{
    D3D12_CPU_DESCRIPTOR_HANDLE h = srvHeap_->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(heapSlot) * srvInc_;
    return h;
}

void Renderer::CreateSizeDependent()
{
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < kFrames; ++i) {
        CHECK(swap_->GetBuffer(i, IID_PPV_ARGS(&backBuffers_[i])));
        D3D12_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format        = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        dev_->CreateRenderTargetView(backBuffers_[i].Get(), &rd, rtv);
        rtv.ptr += rtvInc_;
    }

    // Second set of views in plain UNORM so the UI is blended in gamma space (looks like a normal UI).
    for (UINT i = 0; i < kFrames; ++i) {
        D3D12_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format        = DXGI_FORMAT_R8G8B8A8_UNORM;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        dev_->CreateRenderTargetView(backBuffers_[i].Get(), &rd, rtv);
        rtv.ptr += rtvInc_;
    }

    D3D12_RESOURCE_DESC dd = Tex2DDesc(DXGI_FORMAT_D32_FLOAT, width_, height_, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    D3D12_CLEAR_VALUE cv = {};
    cv.Format             = DXGI_FORMAT_D32_FLOAT;
    cv.DepthStencil.Depth = 1.0f;
    D3D12_HEAP_PROPERTIES hp = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    CHECK(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, IID_PPV_ARGS(&depth_)));
    dev_->CreateDepthStencilView(depth_.Get(), nullptr, dsvHeap_->GetCPUDescriptorHandleForHeapStart());
}

void Renderer::Resize(UINT w, UINT h)
{
    if (!swap_ || w == 0 || h == 0 || (w == width_ && h == height_)) return;
    WaitIdle();
    for (auto& b : backBuffers_) b.Reset();
    depth_.Reset();
    CHECK(swap_->ResizeBuffers(kFrames, w, h, DXGI_FORMAT_UNKNOWN, tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0));
    width_  = w;
    height_ = h;
    CreateSizeDependent();
}

void Renderer::WaitIdle()
{
    CHECK(queue_->Signal(fence_.Get(), ++fenceValue_));
    if (fence_->GetCompletedValue() < fenceValue_) {
        CHECK(fence_->SetEventOnCompletion(fenceValue_, fenceEvent_));
        WaitForSingleObject(fenceEvent_, INFINITE);
    }
}

// ------------------------------------------------------------------------------------------------
// Pipeline: root signature + PSO
// ------------------------------------------------------------------------------------------------
void Renderer::CreatePipeline()
{
    // Root signature (5 params, 26 DWORDs):
    //  0: 20 root constants  b0         per-draw: world matrix + {vb, ib, material} indices
    //  1: root CBV           b1         per-frame
    //  2: root SRV           t0,space0  material StructuredBuffer
    //  3: table              t0,space1  Texture2D  gTextures[kMaxTextures]
    //  4: table              t0,space2  ByteAddressBuffer gBuffers[kMaxBuffers]
    D3D12_DESCRIPTOR_RANGE texRange = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kMaxTextures, 0, 1, 0 };
    D3D12_DESCRIPTOR_RANGE bufRange = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kMaxBuffers, 0, 2, 0 };

    D3D12_ROOT_PARAMETER p[5] = {};
    p[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants                = { 0, 0, 20 };
    p[0].ShaderVisibility         = D3D12_SHADER_VISIBILITY_ALL;
    p[1].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[1].Descriptor               = { 1, 0 };
    p[1].ShaderVisibility         = D3D12_SHADER_VISIBILITY_ALL;
    p[2].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_SRV;
    p[2].Descriptor               = { 0, 0 };
    p[2].ShaderVisibility         = D3D12_SHADER_VISIBILITY_PIXEL;
    p[3].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[3].DescriptorTable          = { 1, &texRange };
    p[3].ShaderVisibility         = D3D12_SHADER_VISIBILITY_PIXEL;
    p[4].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[4].DescriptorTable          = { 1, &bufRange };
    p[4].ShaderVisibility         = D3D12_SHADER_VISIBILITY_VERTEX;

    D3D12_STATIC_SAMPLER_DESC ss = {};
    ss.Filter           = D3D12_FILTER_ANISOTROPIC;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    ss.MaxAnisotropy    = 16;
    ss.ComparisonFunc   = D3D12_COMPARISON_FUNC_NEVER;
    ss.BorderColor      = D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE;
    ss.MinLOD           = 0.0f;
    ss.MaxLOD           = D3D12_FLOAT32_MAX;
    ss.ShaderRegister   = 0;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rs = { 5, p, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ComPtr<ID3DBlob> blob, err;
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)))
        throw std::runtime_error(std::string("Root signature: ") + (err ? (const char*)err->GetBufferPointer() : "?"));
    CHECK(dev_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rootSig_)));

    const std::wstring path = ExeDir() + L"shaders\\Forward.hlsl";
    ComPtr<ID3DBlob> vs = CompileShader(path, "VSMain", "vs_5_1");
    ComPtr<ID3DBlob> ps = CompileShader(path, "PSMain", "ps_5_1");

    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = rootSig_.Get();
    d.VS             = { vs->GetBufferPointer(), vs->GetBufferSize() };
    d.PS             = { ps->GetBufferPointer(), ps->GetBufferSize() };
    d.SampleMask     = UINT_MAX;

    D3D12_RENDER_TARGET_BLEND_DESC& rt = d.BlendState.RenderTarget[0];
    rt.BlendEnable           = FALSE;
    rt.SrcBlend              = D3D12_BLEND_ONE;
    rt.DestBlend             = D3D12_BLEND_ZERO;
    rt.BlendOp               = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha         = D3D12_BLEND_ONE;
    rt.DestBlendAlpha        = D3D12_BLEND_ZERO;
    rt.BlendOpAlpha          = D3D12_BLEND_OP_ADD;
    rt.LogicOp               = D3D12_LOGIC_OP_NOOP;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    d.RasterizerState.FillMode        = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode        = D3D12_CULL_MODE_BACK; // front = clockwise (D3D default)
    d.RasterizerState.DepthClipEnable = TRUE;

    d.DepthStencilState.DepthEnable    = TRUE;
    d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    d.DepthStencilState.DepthFunc      = D3D12_COMPARISON_FUNC_LESS;
    d.DepthStencilState.FrontFace = d.DepthStencilState.BackFace =
        { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS };

    d.InputLayout            = { nullptr, 0 }; // no IA - vertices are pulled in the shader
    d.PrimitiveTopologyType  = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets       = 1;
    d.RTVFormats[0]          = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    d.DSVFormat              = DXGI_FORMAT_D32_FLOAT;
    d.SampleDesc.Count       = 1;
    CHECK(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso_)));
}

// ------------------------------------------------------------------------------------------------
// Resource helpers
// ------------------------------------------------------------------------------------------------
ComPtr<ID3D12Resource> Renderer::CreateUploadBuffer(UINT64 size)
{
    ComPtr<ID3D12Resource> r;
    D3D12_HEAP_PROPERTIES hp = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
    D3D12_RESOURCE_DESC   bd = BufferDesc(size);
    CHECK(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&r)));
    return r;
}

ComPtr<ID3D12Resource> Renderer::CreateDefaultBuffer(const void* data, UINT64 bytes, Uploads& uploads, D3D12_RESOURCE_STATES finalState)
{
    ComPtr<ID3D12Resource> buf;
    D3D12_HEAP_PROPERTIES hp = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    D3D12_RESOURCE_DESC   bd = BufferDesc(bytes);
    CHECK(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buf)));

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

UINT Renderer::CreateRawBuffer(const void* data, UINT64 bytes, Uploads& uploads)
{
    if (bufCount_ >= kMaxBuffers) throw std::runtime_error("Out of bindless buffer slots.");
    ComPtr<ID3D12Resource> buf = CreateDefaultBuffer(data, bytes, uploads);

    D3D12_SHADER_RESOURCE_VIEW_DESC s = {};
    s.Format                  = DXGI_FORMAT_R32_TYPELESS;
    s.ViewDimension           = D3D12_SRV_DIMENSION_BUFFER;
    s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    s.Buffer.NumElements      = UINT(bytes / 4);
    s.Buffer.Flags            = D3D12_BUFFER_SRV_FLAG_RAW;
    const UINT local = bufCount_++;
    dev_->CreateShaderResourceView(buf.Get(), &s, SrvCpu(kMaxTextures + local));
    resources_.push_back(buf);
    return local; // index into gBuffers[]
}

UINT Renderer::CreateTexture(const TextureData& t, Uploads& uploads)
{
    if (texCount_ >= kMaxTextures) throw std::runtime_error("Out of bindless texture slots.");

    // CPU box-filter mip chain (done in gamma space for brevity).
    std::vector<std::vector<uint32_t>> mips;
    std::vector<UINT> mw, mh;
    mips.push_back(t.pixels);
    mw.push_back(t.width);
    mh.push_back(t.height);
    while (mw.back() > 1 || mh.back() > 1) {
        const UINT pw = mw.back(), ph = mh.back();
        const UINT nw = std::max(1u, pw / 2), nh = std::max(1u, ph / 2);
        std::vector<uint32_t> next(size_t(nw) * nh);
        const std::vector<uint32_t>& src = mips.back();
        for (UINT y = 0; y < nh; ++y)
            for (UINT x = 0; x < nw; ++x) {
                uint32_t acc[4] = { 0, 0, 0, 0 };
                for (UINT dy = 0; dy < 2; ++dy)
                    for (UINT dx = 0; dx < 2; ++dx) {
                        const UINT sx = std::min(x * 2 + dx, pw - 1), sy = std::min(y * 2 + dy, ph - 1);
                        const uint32_t px = src[size_t(sy) * pw + sx];
                        for (int c = 0; c < 4; ++c) acc[c] += (px >> (8 * c)) & 0xFF;
                    }
                uint32_t out = 0;
                for (int c = 0; c < 4; ++c) out |= ((acc[c] + 2) / 4) << (8 * c);
                next[size_t(y) * nw + x] = out;
            }
        mips.push_back(std::move(next));
        mw.push_back(nw);
        mh.push_back(nh);
    }
    const UINT nm = (UINT)mips.size();

    ComPtr<ID3D12Resource> tex;
    D3D12_RESOURCE_DESC   td = Tex2DDesc(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, t.width, t.height, (UINT16)nm);
    D3D12_HEAP_PROPERTIES hp = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    CHECK(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex)));

    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(nm);
    std::vector<UINT>   rows(nm);
    std::vector<UINT64> rowBytes(nm);
    UINT64 total = 0;
    dev_->GetCopyableFootprints(&td, 0, nm, 0, fp.data(), rows.data(), rowBytes.data(), &total);

    ComPtr<ID3D12Resource> up = CreateUploadBuffer(total);
    uint8_t* mapped = nullptr;
    CHECK(up->Map(0, nullptr, (void**)&mapped));
    for (UINT i = 0; i < nm; ++i)
        for (UINT r = 0; r < rows[i]; ++r)
            std::memcpy(mapped + fp[i].Offset + size_t(r) * fp[i].Footprint.RowPitch, &mips[i][size_t(r) * mw[i]], size_t(mw[i]) * 4);
    up->Unmap(0, nullptr);

    for (UINT i = 0; i < nm; ++i) {
        D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
        dst.pResource        = tex.Get();
        dst.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = i;
        src.pResource        = up.Get();
        src.Type             = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint  = fp[i];
        cmd_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    D3D12_RESOURCE_BARRIER b = Transition(tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    cmd_->ResourceBarrier(1, &b);

    D3D12_SHADER_RESOURCE_VIEW_DESC s = {};
    s.Format                  = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    s.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
    s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    s.Texture2D.MipLevels     = nm;
    const UINT slot = texCount_++;
    dev_->CreateShaderResourceView(tex.Get(), &s, SrvCpu(slot));

    uploads.push_back(up);
    resources_.push_back(tex);
    return slot; // index into gTextures[] (== heap slot, since the texture table starts at heap 0)
}

// ------------------------------------------------------------------------------------------------
// Model upload
// ------------------------------------------------------------------------------------------------
void Renderer::LoadModel(const ModelData& m)
{
    WaitIdle();

    // Drop the previous scene (GPU is idle, so releasing is safe) and reset all bindless slots.
    resources_.clear();
    materialBuf_.Reset();
    draws_.clear();
    texCount_ = bufCount_ = 0;
    ClearBindlessSlots();

    CHECK(frames_[0].alloc->Reset());
    CHECK(cmd_->Reset(frames_[0].alloc.Get(), nullptr));

    Uploads uploads;

    // Slot 0: 1x1 white, so untextured materials can sample unconditionally.
    TextureData white;
    white.width = white.height = 1;
    white.pixels = { 0xFFFFFFFFu };
    CreateTexture(white, uploads);

    std::vector<UINT> texSlots;
    for (const TextureData& t : m.textures) texSlots.push_back(CreateTexture(t, uploads));

    std::vector<GpuMaterial> mats;
    for (const MaterialData& md : m.materials) {
        GpuMaterial g = {};
        g.baseColor  = md.baseColor;
        g.albedoSlot = md.texture >= 0 ? texSlots[md.texture] : 0;
        g.shininess  = md.shininess;
        mats.push_back(g);
    }
    materialBuf_ = CreateDefaultBuffer(mats.data(), mats.size() * sizeof(GpuMaterial), uploads);

    struct GpuMesh { UINT vb; D3D12_INDEX_BUFFER_VIEW ibv; UINT indexCount; };
    std::vector<GpuMesh> meshes;
    for (const MeshData& md : m.meshes) {
        GpuMesh g;
        g.vb         = CreateRawBuffer(md.vertices.data(), md.vertices.size() * sizeof(Vertex), uploads);
        {
            const UINT64 ibBytes = md.indices.size() * sizeof(uint32_t);
            ComPtr<ID3D12Resource> ib = CreateDefaultBuffer(md.indices.data(), ibBytes, uploads, D3D12_RESOURCE_STATE_INDEX_BUFFER);
            g.ibv = { ib->GetGPUVirtualAddress(), (UINT)ibBytes, DXGI_FORMAT_R32_UINT };
            resources_.push_back(ib);
        }
        g.indexCount = (UINT)md.indices.size();
        meshes.push_back(g);
    }

    draws_.clear();
    for (const NodeData& n : m.nodes) {
        const GpuMesh& g = meshes[n.mesh];
        draws_.push_back({ g.vb, g.indexCount, (UINT)n.material, g.ibv, n.world });
    }

    CHECK(cmd_->Close());
    ID3D12CommandList* lists[] = { cmd_.Get() };
    queue_->ExecuteCommandLists(1, lists);
    WaitIdle(); // uploads can be released afterwards
}

// ------------------------------------------------------------------------------------------------
// Frame
// ------------------------------------------------------------------------------------------------
void Renderer::Render(FXMMATRIX view, const XMFLOAT3& camPos)
{
    const UINT bb = swap_->GetCurrentBackBufferIndex();
    Frame&     f  = frames_[bb];

    if (fence_->GetCompletedValue() < f.fence) {
        CHECK(fence_->SetEventOnCompletion(f.fence, fenceEvent_));
        WaitForSingleObject(fenceEvent_, INFINITE);
    }

    // Per-frame constants
    FrameConstants fc = {};
    const XMMATRIX proj = XMMatrixPerspectiveFovLH(XM_PIDIV4, float(width_) / float(height_), 0.1f, 300.0f);
    XMStoreFloat4x4(&fc.viewProj, view * proj);
    fc.camPos = camPos;
    XMStoreFloat3(&fc.lightDir, XMVector3Normalize(XMVectorSet(-0.45f, -1.0f, 0.35f, 0)));
    fc.lightColor = { 1.0f, 0.96f, 0.88f };
    fc.ambient    = 0.18f;
    std::memcpy(f.cbPtr, &fc, sizeof(fc));

    CHECK(f.alloc->Reset());
    CHECK(cmd_->Reset(f.alloc.Get(), pso_.Get()));

    ID3D12DescriptorHeap* heaps[] = { srvHeap_.Get() };
    cmd_->SetDescriptorHeaps(1, heaps);
    cmd_->SetGraphicsRootSignature(rootSig_.Get());

    D3D12_VIEWPORT vp = { 0, 0, float(width_), float(height_), 0.0f, 1.0f };
    D3D12_RECT     sc = { 0, 0, (LONG)width_, (LONG)height_ };
    cmd_->RSSetViewports(1, &vp);
    cmd_->RSSetScissorRects(1, &sc);

    D3D12_RESOURCE_BARRIER toRT = Transition(backBuffers_[bb].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cmd_->ResourceBarrier(1, &toRT);

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += SIZE_T(bb) * rtvInc_;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsvHeap_->GetCPUDescriptorHandleForHeapStart();
    cmd_->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    const float clear[4] = { 0.04f, 0.06f, 0.09f, 1.0f };
    cmd_->ClearRenderTargetView(rtv, clear, 0, nullptr);
    cmd_->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

    cmd_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // Bound once for the whole frame - draws only change 20 root constants.
    cmd_->SetGraphicsRootConstantBufferView(1, f.cb->GetGPUVirtualAddress());
    cmd_->SetGraphicsRootShaderResourceView(2, materialBuf_->GetGPUVirtualAddress());
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
    cmd_->SetGraphicsRootDescriptorTable(3, gpu);
    gpu.ptr += UINT64(kMaxTextures) * srvInc_;
    cmd_->SetGraphicsRootDescriptorTable(4, gpu);

    for (const Draw& d : draws_) {
        const UINT ids[4] = { d.vb, d.material, 0, 0 };
        cmd_->SetGraphicsRoot32BitConstants(0, 16, &d.world, 0);
        cmd_->SetGraphicsRoot32BitConstants(0, 4, ids, 16);
        cmd_->IASetIndexBuffer(&d.ibv);
        cmd_->DrawIndexedInstanced(d.indexCount, 1, 0, 0, 0); // SV_VertexID == index value
    }

    // UI pass: drawn on top, into the UNORM view of the same back buffer, no depth.
    if (imguiReady_ && uiBegun_) {
        ImGui::Render();
        D3D12_CPU_DESCRIPTOR_HANDLE uiRtv = rtv;
        uiRtv.ptr += SIZE_T(kFrames) * rtvInc_;
        cmd_->OMSetRenderTargets(1, &uiRtv, FALSE, nullptr);
        ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), cmd_.Get()); // srvHeap_ is still the bound heap
        uiBegun_ = false;
    }

    D3D12_RESOURCE_BARRIER toPresent = Transition(backBuffers_[bb].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    cmd_->ResourceBarrier(1, &toPresent);
    CHECK(cmd_->Close());

    ID3D12CommandList* lists[] = { cmd_.Get() };
    queue_->ExecuteCommandLists(1, lists);
    CHECK(swap_->Present(vsync_ ? 1 : 0, (!vsync_ && tearing_) ? DXGI_PRESENT_ALLOW_TEARING : 0));

    CHECK(queue_->Signal(fence_.Get(), ++fenceValue_));
    f.fence = fenceValue_;
}

// ------------------------------------------------------------------------------------------------
// Bindless slot reset + ImGui
// ------------------------------------------------------------------------------------------------
// Fill every bindless slot with a null descriptor so the whole table is always valid
// (also used when swapping scenes so no descriptor points at a released resource).
void Renderer::ClearBindlessSlots()
{
    for (UINT i = 0; i < kMaxTextures; ++i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC s = {};
        s.Format                  = DXGI_FORMAT_R8G8B8A8_UNORM;
        s.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Texture2D.MipLevels     = 1;
        dev_->CreateShaderResourceView(nullptr, &s, SrvCpu(i));
    }
    for (UINT i = 0; i < kMaxBuffers; ++i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC s = {};
        s.Format                  = DXGI_FORMAT_R32_TYPELESS;
        s.ViewDimension           = D3D12_SRV_DIMENSION_BUFFER;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Buffer.NumElements      = 1;
        s.Buffer.Flags            = D3D12_BUFFER_SRV_FLAG_RAW;
        dev_->CreateShaderResourceView(nullptr, &s, SrvCpu(kMaxTextures + i));
    }
}

void Renderer::InitImGui(HWND hwnd)
{
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io    = ImGui::GetIO();
    io.IniFilename = nullptr; // don't write imgui.ini next to the exe
    ImGui::StyleColorsDark();

    const float scale = ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd);
    ImGui::GetStyle().ScaleAllSizes(scale);
    io.FontGlobalScale = scale;

    ImGui_ImplWin32_Init(hwnd);

    // ImGui's font texture lives in the last slot of our shader-visible heap (after the bindless ranges).
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = SrvCpu(kImGuiSlot);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += UINT64(kImGuiSlot) * srvInc_;
    ImGui_ImplDX12_Init(dev_.Get(), (int)kFrames, DXGI_FORMAT_R8G8B8A8_UNORM, srvHeap_.Get(), cpu, gpu);
    imguiReady_ = true;
}

void Renderer::BeginUI()
{
    if (!imguiReady_) return;
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    uiBegun_ = true;
}
