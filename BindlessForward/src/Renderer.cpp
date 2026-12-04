#include "Renderer.h"

#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "imgui_impl_win32.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

using namespace DirectX;

namespace
{
struct FrameConstants // matches cbuffer Frame in Forward.hlsl
{
    XMFLOAT4X4 viewProj;
    XMFLOAT3   camPos;     float pad0;
    XMFLOAT3   lightDir;   float lightIntensity;
    XMFLOAT3   lightColor; float ambient;
    XMFLOAT4X4 shadowMatrices[Renderer::kMaxCascades];
    XMFLOAT4   shadowSplits;
    XMFLOAT4   shadowDepthPerTexel;
    XMFLOAT4   shadowParams; // inv resolution, depth bias, slope bias, strength
    uint32_t   shadowCascadeCount, shadowFilterMode;
    float      shadowBlend, shadowFade;
};

struct GpuMaterial // matches struct Material in Forward.hlsl (80 bytes)
{
    XMFLOAT4  baseColorFactor;
    XMFLOAT3  emissiveFactor; float metallicFactor;
    float     roughnessFactor, normalScale, occlusionStrength, alphaCutoff;
    uint32_t  baseColorTexture, metallicRoughnessTexture, normalTexture, emissiveTexture;
    uint32_t  occlusionTexture, alphaMode, pad0, pad1;
};
static_assert(sizeof(GpuMaterial) == 80, "GpuMaterial layout");

float SrgbToLinear(float value)
{
    return value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f);
}
float LinearToSrgb(float value)
{
    value = std::max(0.0f, value);
    return value <= 0.0031308f ? value * 12.92f : 1.055f * std::pow(value, 1.0f / 2.4f) - 0.055f;
}
static_assert(sizeof(Vertex) == 20, "Vertex layout");
static_assert(sizeof(FrameConstants) == 432, "Frame CB layout must match HLSL");
constexpr UINT kCbSize = (sizeof(FrameConstants) + 255u) & ~255u;
constexpr float kCameraNear = 0.1f, kCameraFar = 300.0f;
constexpr float kCameraFov = XM_PIDIV4;

// Transform an axis-aligned bounding box's half extents by the absolute linear part.
XMFLOAT3 TransformExtents(const XMFLOAT3& e, FXMMATRIX matrix)
{
    XMFLOAT4X4 m;
    XMStoreFloat4x4(&m, matrix);
    return {
        fabsf(m._11)*e.x + fabsf(m._21)*e.y + fabsf(m._31)*e.z,
        fabsf(m._12)*e.x + fabsf(m._22)*e.y + fabsf(m._32)*e.z,
        fabsf(m._13)*e.x + fabsf(m._23)*e.y + fabsf(m._33)*e.z
    };
}
struct ShadowBounds { XMFLOAT3 center, extent; };
struct CascadeBounds { float x, y, radius, minZ, maxZ; };
bool OverlapsXY(const ShadowBounds& b, const CascadeBounds& c)
{
    return fabsf(b.center.x - c.x) <= b.extent.x + c.radius &&
           fabsf(b.center.y - c.y) <= b.extent.y + c.radius;
}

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

void Renderer::SetDirectionalLight(const DirectionalLightSettings& settings)
{
    auto finiteOr = [](float value, float fallback) {
        return std::isfinite(value) ? value : fallback;
    };

    directionalLight_.azimuthDegrees = finiteOr(settings.azimuthDegrees, 127.9f);
    directionalLight_.elevationDegrees = std::max(-90.0f, std::min(90.0f,
        finiteOr(settings.elevationDegrees, 60.3f)));
    directionalLight_.intensity = std::max(0.0f, std::min(10000.0f,
        finiteOr(settings.intensity, 1.0f)));
    directionalLight_.color = {
        std::max(0.0f, std::min(1.0f, finiteOr(settings.color.x, 1.0f))),
        std::max(0.0f, std::min(1.0f, finiteOr(settings.color.y, 0.96f))),
        std::max(0.0f, std::min(1.0f, finiteOr(settings.color.z, 0.88f)))
    };
}

void Renderer::SetShadows(const ShadowSettings& settings)
{
    shadowSettings_ = settings;
    auto clamp = [](float x, float fallback, float lo, float hi) {
        return std::max(lo, std::min(hi, std::isfinite(x) ? x : fallback));
    };
    auto& sh = shadowSettings_;
    sh.resolution = std::max(512, std::min(4096, sh.resolution));
    sh.cascadeCount = std::max(1, std::min(4, sh.cascadeCount));
    sh.filterMode = std::max(0, std::min(2, sh.filterMode));
    sh.distance = clamp(sh.distance, 80.0f, 1.0f, kCameraFar);
    sh.splitLambda = clamp(sh.splitLambda, 0.65f, 0.0f, 1.0f);
    sh.cascadeBlend = clamp(sh.cascadeBlend, 0.10f, 0.0f, 0.30f);
    sh.distanceFade = clamp(sh.distanceFade, 0.10f, 0.0f, 0.50f);
    sh.depthBias = clamp(sh.depthBias, 0.6f, 0.0f, 20.0f);
    sh.slopeBias = clamp(sh.slopeBias, 1.5f, 0.0f, 20.0f);
    sh.strength = clamp(sh.strength, 1.0f, 0.0f, 1.0f);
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
    makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1 + kMaxCascades, false, dsvHeap_);
    makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kShadowSlot + 1, true, srvHeap_);
    dsvInc_ = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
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

    // Keep a valid descriptor even if shadows are disabled before first render.
    D3D12_SHADER_RESOURCE_VIEW_DESC nullShadow = {};
    nullShadow.Format = DXGI_FORMAT_R32_FLOAT;
    nullShadow.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    nullShadow.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nullShadow.Texture2DArray.MipLevels = 1;
    nullShadow.Texture2DArray.ArraySize = 1;
    dev_->CreateShaderResourceView(nullptr, &nullShadow, SrvCpu(kShadowSlot));
    CreateSizeDependent();
    CreatePipeline();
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
    if (shadowMap_ && resolution == shadowResolution_ && count == shadowCascadeCount_) return;
    // Descriptor replacement must not race any previously submitted frames.
    if (shadowMap_) WaitIdle();
    shadowMap_.Reset();
    D3D12_RESOURCE_DESC desc = Tex2DDesc(DXGI_FORMAT_R32_TYPELESS, resolution, resolution, 1,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    desc.DepthOrArraySize = static_cast<UINT16>(count);
    D3D12_CLEAR_VALUE clear = {};
    clear.Format = DXGI_FORMAT_D32_FLOAT;
    clear.DepthStencil.Depth = 1.0f;
    const auto heap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    CHECK(dev_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &clear, IID_PPV_ARGS(&shadowMap_)));
    for (UINT c = 0; c < count; ++c) {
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
    if (!shadowResolution_) WaitIdle();
    dev_->CreateShaderResourceView(shadowMap_.Get(), &srv, SrvCpu(kShadowSlot));
    shadowResolution_ = resolution;
    shadowCascadeCount_ = count;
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
    // Main root signature (6 params, 27 DWORDs); shadow root uses the first five:
    //  0: 20 root constants  b0         per-draw: world matrix + {geometry page, byte offset, material}
    //  1: root CBV           b1         per-frame
    //  2: root SRV           t0,space0  material StructuredBuffer
    //  3: table              t0,space1  Texture2D  gTextures[kMaxTextures]
    //  4: table              t0,space2  ByteAddressBuffer gBuffers[kMaxBuffers]
    D3D12_DESCRIPTOR_RANGE texRange = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kMaxTextures, 0, 1, 0 };
    D3D12_DESCRIPTOR_RANGE bufRange = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kMaxBuffers, 0, 2, 0 };

    D3D12_DESCRIPTOR_RANGE shadowRange = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 3, 0 };
    D3D12_ROOT_PARAMETER p[6] = {};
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

    p[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[5].DescriptorTable = { 1, &shadowRange };
    p[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC samplers[3] = { ss, ss, ss };
    samplers[1].Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    samplers[1].AddressU = samplers[1].AddressV = samplers[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    samplers[1].ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    samplers[1].MaxAnisotropy = 1;
    samplers[1].MaxLOD = 0.0f;
    samplers[1].ShaderRegister = 1;
    samplers[2] = samplers[1];
    samplers[2].Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
    samplers[2].ShaderRegister = 2;

    D3D12_ROOT_SIGNATURE_DESC rs = { 6, p, 3, samplers, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ComPtr<ID3DBlob> blob, err;
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)))
        throw std::runtime_error(std::string("Root signature: ") + (err ? (const char*)err->GetBufferPointer() : "?"));
    CHECK(dev_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rootSig_)));

    // Depth pass has no shadow SRV binding: the array is in DEPTH_WRITE state.
    rs.NumParameters = 5;
    rs.NumStaticSamplers = 1;
    rs.pStaticSamplers = &ss;
    blob.Reset(); err.Reset();
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)))
        throw std::runtime_error(std::string("Shadow root signature: ") + (err ? (const char*)err->GetBufferPointer() : "?"));
    CHECK(dev_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&shadowRootSig_)));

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

    // glTF alphaMode=BLEND: conventional source-over blending. Keep depth
    // testing enabled, but do not write transparent surfaces into the depth buffer.
    D3D12_GRAPHICS_PIPELINE_STATE_DESC blend = d;
    D3D12_RENDER_TARGET_BLEND_DESC& blendRT = blend.BlendState.RenderTarget[0];
    blendRT.BlendEnable           = TRUE;
    blendRT.SrcBlend              = D3D12_BLEND_SRC_ALPHA;
    blendRT.DestBlend             = D3D12_BLEND_INV_SRC_ALPHA;
    blendRT.BlendOp               = D3D12_BLEND_OP_ADD;
    blendRT.SrcBlendAlpha         = D3D12_BLEND_ONE;
    blendRT.DestBlendAlpha        = D3D12_BLEND_INV_SRC_ALPHA;
    blendRT.BlendOpAlpha          = D3D12_BLEND_OP_ADD;
    blend.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    CHECK(dev_->CreateGraphicsPipelineState(&blend, IID_PPV_ARGS(&psoBlend_)));

    auto shadowOpaqueVS = CompileShader(path, "VSShadowOpaque", "vs_5_1");
    auto shadowVS = CompileShader(path, "VSShadow", "vs_5_1");
    auto shadowPS = CompileShader(path, "PSShadowMask", "ps_5_1");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC shadow = d;
    shadow.pRootSignature = shadowRootSig_.Get();
    shadow.VS = { shadowOpaqueVS->GetBufferPointer(), shadowOpaqueVS->GetBufferSize() };
    shadow.PS = {}; // opaque casters require no pixel shader
    shadow.NumRenderTargets = 0;
    shadow.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
    // Render both sides to avoid missing thin/open glTF geometry.
    shadow.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    CHECK(dev_->CreateGraphicsPipelineState(&shadow, IID_PPV_ARGS(&psoShadow_)));
    shadow.VS = { shadowVS->GetBufferPointer(), shadowVS->GetBufferSize() };
    shadow.PS = { shadowPS->GetBufferPointer(), shadowPS->GetBufferSize() };
    CHECK(dev_->CreateGraphicsPipelineState(&shadow, IID_PPV_ARGS(&psoShadowMask_)));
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

UINT Renderer::CreateTexture(const TextureData& t, Uploads& uploads)
{
    if (texCount_ >= kMaxTextures) throw std::runtime_error("Out of bindless texture slots.");

    // Build mip levels on the CPU. Color textures are averaged in linear light;
    // normal/metallic-roughness/occlusion textures remain in linear data space.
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
        for (UINT y = 0; y < nh; ++y) {
            for (UINT x = 0; x < nw; ++x) {
                float acc[4] = { 0, 0, 0, 0 };
                for (UINT dy = 0; dy < 2; ++dy) {
                    for (UINT dx = 0; dx < 2; ++dx) {
                        const UINT sx = std::min(x * 2 + dx, pw - 1);
                        const UINT sy = std::min(y * 2 + dy, ph - 1);
                        const uint32_t px = src[size_t(sy) * pw + sx];
                        for (int c = 0; c < 4; ++c) {
                            float value = float((px >> (8 * c)) & 0xFFu) * (1.0f / 255.0f);
                            if (t.srgb && c < 3) value = SrgbToLinear(value);
                            acc[c] += value;
                        }
                    }
                }
                uint32_t packed = 0;
                for (int c = 0; c < 4; ++c) {
                    float value = acc[c] * 0.25f;
                    if (t.srgb && c < 3) value = LinearToSrgb(value);
                    const uint32_t byteValue = (uint32_t)std::lround(std::max(0.0f, std::min(value, 1.0f)) * 255.0f);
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
    D3D12_RESOURCE_DESC   td = Tex2DDesc(textureFormat, t.width, t.height, (UINT16)nm);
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
    s.Format                  = textureFormat;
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

    // Slot 0 is white for color/data maps. Slot 1 is a neutral tangent-space normal.
    TextureData white;
    white.width = white.height = 1;
    white.pixels = { 0xFFFFFFFFu };
    white.srgb = true;
    const UINT whiteSlot = CreateTexture(white, uploads);

    TextureData flatNormal;
    flatNormal.width = flatNormal.height = 1;
    flatNormal.pixels = { 0xFFFF8080u }; // RGBA = (128, 128, 255, 255)
    flatNormal.srgb = false;
    const UINT flatNormalSlot = CreateTexture(flatNormal, uploads);

    std::vector<UINT> texSlots;
    texSlots.reserve(m.textures.size());
    for (const TextureData& t : m.textures) texSlots.push_back(CreateTexture(t, uploads));

    auto textureSlot = [&](int index, UINT fallback) -> UINT {
        if (index < 0) return fallback;
        if (static_cast<size_t>(index) >= texSlots.size())
            throw std::runtime_error("Material references an invalid texture index.");
        return texSlots[static_cast<size_t>(index)];
    };

    std::vector<GpuMaterial> mats;
    const size_t materialCount = std::max<size_t>(1, m.materials.size());
    mats.reserve(materialCount);
    for (size_t i = 0; i < materialCount; ++i) {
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
        mats.push_back(g);
    }
    materialBuf_ = CreateDefaultBuffer(mats.data(), mats.size() * sizeof(GpuMaterial), uploads);

    // Pack all primitive vertex streams into a small number of large raw-buffer pages.
    // A normal-sized scene uses one gBuffers[] descriptor regardless of primitive count.
    // Pages cap byte offsets and raw SRV element counts well below their 32-bit limits.
    constexpr UINT64 kGeometryPageBytes = 256ull * 1024ull * 1024ull;
    constexpr UINT64 kMaxRawBufferBytes = static_cast<UINT64>(UINT_MAX) & ~UINT64(3);
    struct MeshGeometryLocation { UINT pageIndex = 0; UINT vertexByteOffset = 0; };
    std::vector<MeshGeometryLocation> geometryLocations(m.meshes.size());
    std::vector<std::vector<size_t>> pageMeshes;
    std::vector<UINT64> pageByteSizes;

    for (size_t meshIndex = 0; meshIndex < m.meshes.size(); ++meshIndex) {
        const MeshData& md = m.meshes[meshIndex];
        if (md.vertices.empty())
            throw std::runtime_error("Cannot upload mesh " + std::to_string(meshIndex) + ": it has no vertices.");

        const UINT64 meshBytes = static_cast<UINT64>(md.vertices.size()) * sizeof(Vertex);
        if (meshBytes > kMaxRawBufferBytes)
            throw std::runtime_error("Mesh " + std::to_string(meshIndex) + " exceeds the 32-bit ByteAddressBuffer address range.");

        bool startNewPage = pageMeshes.empty();
        if (!startNewPage) {
            const UINT64 used = pageByteSizes.back();
            startNewPage = used >= kGeometryPageBytes || meshBytes > kGeometryPageBytes - used;
        }
        if (startNewPage) {
            pageMeshes.emplace_back();
            pageByteSizes.push_back(0);
        }

        const UINT64 byteOffset = pageByteSizes.back();
        if (byteOffset > UINT_MAX || meshBytes > kMaxRawBufferBytes - byteOffset)
            throw std::runtime_error("Geometry page exceeds the 32-bit ByteAddressBuffer address range.");
        geometryLocations[meshIndex] = { static_cast<UINT>(pageMeshes.size() - 1), static_cast<UINT>(byteOffset) };
        pageMeshes.back().push_back(meshIndex);
        pageByteSizes.back() += meshBytes;
    }

    // Create one GPU raw SRV per page. Staging copies directly from the source MeshData arrays,
    // avoiding a second scene-sized CPU vertex array during large GLTF imports.
    std::vector<UINT> geometryPageSlots;
    geometryPageSlots.reserve(pageMeshes.size());
    for (size_t pageIndex = 0; pageIndex < pageMeshes.size(); ++pageIndex) {
        const UINT64 pageBytes = pageByteSizes[pageIndex];
        if (pageBytes == 0 || (pageBytes & 3u) != 0 || pageBytes / 4 > UINT_MAX)
            throw std::runtime_error("Invalid packed geometry page size.");
        if (bufCount_ >= kMaxBuffers)
            throw std::runtime_error("Out of geometry page descriptor slots. Increase kMaxBuffers or reduce the geometry page size.");

        ComPtr<ID3D12Resource> buffer;
        D3D12_HEAP_PROPERTIES defaultHeap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
        D3D12_RESOURCE_DESC bufferDesc = BufferDesc(pageBytes);
        CHECK(dev_->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)));

        ComPtr<ID3D12Resource> upload = CreateUploadBuffer(pageBytes);
        uint8_t* mapped = nullptr;
        CHECK(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped)));
        for (size_t meshIndex : pageMeshes[pageIndex]) {
            const MeshData& md = m.meshes[meshIndex];
            const UINT64 byteOffset = geometryLocations[meshIndex].vertexByteOffset;
            const UINT64 meshBytes = static_cast<UINT64>(md.vertices.size()) * sizeof(Vertex);
            std::memcpy(mapped + byteOffset, md.vertices.data(), static_cast<size_t>(meshBytes));
        }
        upload->Unmap(0, nullptr);

        cmd_->CopyBufferRegion(buffer.Get(), 0, upload.Get(), 0, pageBytes);
        D3D12_RESOURCE_BARRIER pageBarrier = Transition(buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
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

    struct GpuMesh { UINT vb; UINT vertexByteOffset; D3D12_INDEX_BUFFER_VIEW ibv; UINT indexCount; XMFLOAT3 boundsCenter, boundsExtent; };
    std::vector<GpuMesh> meshes;
    meshes.reserve(m.meshes.size());
    for (size_t meshIndex = 0; meshIndex < m.meshes.size(); ++meshIndex) {
        const MeshData& md = m.meshes[meshIndex];
        GpuMesh g{};
        g.vb = geometryPageSlots[geometryLocations[meshIndex].pageIndex];
        g.vertexByteOffset = geometryLocations[meshIndex].vertexByteOffset;
        {
            XMFLOAT3 lo = md.vertices.front().pos;
            XMFLOAT3 hi = md.vertices.front().pos;
            for (const Vertex& v : md.vertices) {
                lo.x = std::min(lo.x, v.pos.x); lo.y = std::min(lo.y, v.pos.y); lo.z = std::min(lo.z, v.pos.z);
                hi.x = std::max(hi.x, v.pos.x); hi.y = std::max(hi.y, v.pos.y); hi.z = std::max(hi.z, v.pos.z);
            }
            g.boundsCenter = { (lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f };
            g.boundsExtent = { (hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f };
        }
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
        const XMVECTOR worldCenter = XMVector3TransformCoord(XMLoadFloat3(&g.boundsCenter), XMLoadFloat4x4(&n.world));
        XMStoreFloat3(&draw.sortCenter, worldCenter);
        draw.boundsExtent = TransformExtents(g.boundsExtent, XMLoadFloat4x4(&n.world));
        draw.masked = n.material < static_cast<int>(m.materials.size()) &&
            m.materials[static_cast<size_t>(n.material)].alphaMode == MaterialAlphaMode::Mask;
        draw.transparent = n.material < static_cast<int>(m.materials.size()) &&
            m.materials[static_cast<size_t>(n.material)].alphaMode == MaterialAlphaMode::Blend;
        draws_.push_back(draw);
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
    const float aspect = float(width_) / float(height_);
    const XMMATRIX proj = XMMatrixPerspectiveFovLH(kCameraFov, aspect, kCameraNear, kCameraFar);
    XMStoreFloat4x4(&fc.viewProj, view * proj);
    fc.camPos = camPos;
    const float azimuth = XMConvertToRadians(directionalLight_.azimuthDegrees);
    const float elevation = XMConvertToRadians(directionalLight_.elevationDegrees);
    const float cosElevation = cosf(elevation);
    // gLightDir is the direction light rays travel; the shader negates it to
    // obtain the surface-to-light vector used by the BRDF.
    const XMVECTOR lightTravelDirection = XMVectorSet(
        -cosElevation * sinf(azimuth),
        -sinf(elevation),
        -cosElevation * cosf(azimuth), 0.0f);
    XMStoreFloat3(&fc.lightDir, XMVector3Normalize(lightTravelDirection));
    fc.lightIntensity = directionalLight_.intensity;
    fc.lightColor = directionalLight_.color;
    fc.ambient    = 0.18f;
    const auto& sh = shadowSettings_;
    const bool renderShadows = sh.enabled && sh.strength > 0.0f && fc.lightIntensity > 0.0f;
    std::vector<ShadowBounds> casterBounds;
    CascadeBounds cascadeBounds[kMaxCascades] = {};
    if (renderShadows) {
        EnsureShadowMaps();
        fc.shadowCascadeCount = shadowCascadeCount_;
        fc.shadowFilterMode = static_cast<uint32_t>(sh.filterMode);
        fc.shadowParams = { 1.0f / float(shadowResolution_), sh.depthBias, sh.slopeBias, sh.strength };
        fc.shadowBlend = sh.cascadeBlend;
        fc.shadowFade = sh.distanceFade;

        // Fixed orientation in world space, stable sphere fit, texel-snapped XY.
        const XMVECTOR light = XMLoadFloat3(&fc.lightDir);
        const XMVECTOR up = fabsf(XMVectorGetY(light)) > 0.98f ? XMVectorSet(0,0,1,0) : XMVectorSet(0,1,0,0);
        const XMMATRIX lightView = XMMatrixLookToLH(XMVectorZero(), light, up);
        const XMMATRIX invView = XMMatrixInverse(nullptr, view);
        casterBounds.reserve(draws_.size());
        for (const Draw& d : draws_) {
            ShadowBounds b;
            XMStoreFloat3(&b.center, XMVector3TransformCoord(XMLoadFloat3(&d.sortCenter), lightView));
            b.extent = TransformExtents(d.boundsExtent, lightView);
            casterBounds.push_back(b);
        }
        float splits[kMaxCascades] = {};
        float depthPerTexel[kMaxCascades] = {};
        const float tanHalf = tanf(kCameraFov * 0.5f);
        for (UINT c = 0; c < shadowCascadeCount_; ++c) {
            const float p = float(c + 1) / float(shadowCascadeCount_);
            const float uniform = kCameraNear + (sh.distance - kCameraNear) * p;
            const float logarithmic = kCameraNear * powf(sh.distance / kCameraNear, p);
            const float farZ = c + 1 == shadowCascadeCount_ ? sh.distance : uniform + (logarithmic - uniform) * sh.splitLambda;
            splits[c] = farZ;
            const float prev = c ? splits[c - 1] : kCameraNear;
            const float prevPrev = c > 1 ? splits[c - 2] : kCameraNear;
            // Next cascade overlaps the previous split's blend region.
            const float nearZ = c ? prev - (prev - prevPrev) * sh.cascadeBlend : kCameraNear;
            const float mid = (nearZ + farZ) * 0.5f;
            const float halfZ = (farZ - nearZ) * 0.5f;
            const float halfY = farZ * tanHalf;
            const float halfX = halfY * aspect;
            float radius = sqrtf(halfZ*halfZ + halfX*halfX + halfY*halfY);
            // Guard against PCF border sampling and the sub-texel snap displacement.
            radius *= float(shadowResolution_) / float(shadowResolution_ - 8);
            radius = ceilf(radius * 16.0f) / 16.0f;
            const float texel = 2.0f * radius / float(shadowResolution_);
            const XMVECTOR centerWorld = XMVector3TransformCoord(XMVectorSet(0,0,mid,1), invView);
            XMFLOAT3 center;
            XMStoreFloat3(&center, XMVector3TransformCoord(centerWorld, lightView));
            CascadeBounds& b = cascadeBounds[c];
            b.x = roundf(center.x / texel) * texel;
            b.y = roundf(center.y / texel) * texel;
            b.radius = radius;
            b.minZ = center.z - radius;
            b.maxZ = center.z + radius;
            // Include upstream casters outside the camera frustum if their light-space
            // XY bounds overlap this cascade. Geometry behind every receiver cannot cast.
            for (size_t i = 0; i < draws_.size(); ++i) {
                if (draws_[i].transparent) continue;
                const auto& cb = casterBounds[i];
                if (OverlapsXY(cb, b) && cb.center.z - cb.extent.z <= b.maxZ)
                    b.minZ = std::min(b.minZ, cb.center.z - cb.extent.z);
            }
            b.minZ -= 1.0f;
            b.maxZ += 1.0f;
            const float span = b.maxZ - b.minZ;
            const XMMATRIX shadowView = lightView * XMMatrixTranslation(-b.x, -b.y, -b.minZ);
            const XMMATRIX shadowProj = XMMatrixOrthographicLH(2.0f*radius, 2.0f*radius, 0.0f, span);
            XMStoreFloat4x4(&fc.shadowMatrices[c], shadowView * shadowProj);
            depthPerTexel[c] = texel / span;
        }
        fc.shadowSplits = { splits[0], splits[1], splits[2], splits[3] };
        fc.shadowDepthPerTexel = { depthPerTexel[0], depthPerTexel[1], depthPerTexel[2], depthPerTexel[3] };
    }
    std::memcpy(f.cbPtr, &fc, sizeof(fc));

    CHECK(f.alloc->Reset());
    CHECK(cmd_->Reset(f.alloc.Get(), pso_.Get()));

    ID3D12DescriptorHeap* heaps[] = { srvHeap_.Get() };
    cmd_->SetDescriptorHeaps(1, heaps);
    // Bind common geometry/material resources for either root signature.
    auto bindCommon = [&]() {
        cmd_->SetGraphicsRootConstantBufferView(1, f.cb->GetGPUVirtualAddress());
        cmd_->SetGraphicsRootShaderResourceView(2, materialBuf_->GetGPUVirtualAddress());
        auto gpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
        cmd_->SetGraphicsRootDescriptorTable(3, gpu);
        gpu.ptr += UINT64(kMaxTextures) * srvInc_;
        cmd_->SetGraphicsRootDescriptorTable(4, gpu);
    };
    auto drawOne = [&](const Draw& d, UINT cascade) {
        const UINT ids[4] = { d.vb, d.vertexByteOffset, d.material, cascade };
        cmd_->SetGraphicsRoot32BitConstants(0, 16, &d.world, 0);
        cmd_->SetGraphicsRoot32BitConstants(0, 4, ids, 16);
        cmd_->IASetIndexBuffer(&d.ibv);
        cmd_->DrawIndexedInstanced(d.indexCount, 1, 0, 0, 0);
    };
    cmd_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (renderShadows) {
        auto toDepth = Transition(shadowMap_.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        cmd_->ResourceBarrier(1, &toDepth);
        cmd_->SetGraphicsRootSignature(shadowRootSig_.Get());
        bindCommon();
        D3D12_VIEWPORT shadowVP = { 0, 0, float(shadowResolution_), float(shadowResolution_), 0.0f, 1.0f };
        D3D12_RECT shadowSC = { 0, 0, LONG(shadowResolution_), LONG(shadowResolution_) };
        cmd_->RSSetViewports(1, &shadowVP);
        cmd_->RSSetScissorRects(1, &shadowSC);
        for (UINT c = 0; c < shadowCascadeCount_; ++c) {
            auto dsv = ShadowDsv(c);
            cmd_->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
            cmd_->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            // Opaque first, then alpha-mask; skip BLEND (no binary glass shadows).
            for (int mask = 0; mask < 2; ++mask) {
                cmd_->SetPipelineState(mask ? psoShadowMask_.Get() : psoShadow_.Get());
                for (size_t i = 0; i < draws_.size(); ++i) {
                    const Draw& d = draws_[i];
                    const auto& cb = casterBounds[i];
                    const auto& b = cascadeBounds[c];
                    if (d.transparent || d.masked != (mask != 0) || !OverlapsXY(cb, b) ||
                        cb.center.z - cb.extent.z > b.maxZ || cb.center.z + cb.extent.z < b.minZ) continue;
                    drawOne(d, c);
                }
            }
        }
        cmd_->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
        auto toRead = Transition(shadowMap_.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cmd_->ResourceBarrier(1, &toRead);
    }
    cmd_->SetGraphicsRootSignature(rootSig_.Get());
    cmd_->SetPipelineState(pso_.Get());
    bindCommon();
    auto shadowGpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
    shadowGpu.ptr += UINT64(kShadowSlot) * srvInc_;
    cmd_->SetGraphicsRootDescriptorTable(5, shadowGpu);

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

    // OPAQUE and MASK first: normal depth writes preserve early-Z and MASK uses clip().
    for (const Draw& d : draws_) {
        if (!d.transparent) drawOne(d, 0);
    }

    // BLEND last, sorted back-to-front in view space. Depth testing remains on,
    // while psoBlend_ disables depth writes so farther transparent layers remain visible.
    std::vector<std::pair<float, const Draw*>> transparent;
    transparent.reserve(draws_.size());
    for (const Draw& d : draws_) {
        if (d.transparent) {
            const XMVECTOR viewCenter = XMVector3TransformCoord(XMLoadFloat3(&d.sortCenter), view);
            XMFLOAT3 v;
            XMStoreFloat3(&v, viewCenter);
            transparent.emplace_back(v.z, &d);
        }
    }
    if (!transparent.empty()) {
        std::stable_sort(transparent.begin(), transparent.end(),
            [](const auto& a, const auto& b) { return a.first > b.first; });
        cmd_->SetPipelineState(psoBlend_.Get());
        for (const auto& item : transparent) drawOne(*item.second, 0);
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

    // ImGui's font texture has its own slot after the bindless ranges, before the shadow SRV.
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
