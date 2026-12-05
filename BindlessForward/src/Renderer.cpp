#include "Renderer/RendererInternal.h"

Renderer::~Renderer()
{
    if (queue_ && fence_)
        WaitIdle();
    if (imguiReady_)
    {
        ImGui_ImplDX12_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
    }
    if (fenceEvent_)
        CloseHandle(fenceEvent_);
}

void Renderer::SetDirectionalLight(const DirectionalLightSettings& settings)
{
    auto finiteOr = [](float value, float fallback) { return std::isfinite(value) ? value : fallback; };

    const float oldAzimuth = directionalLight_.azimuthDegrees;
    const float oldElevation = directionalLight_.elevationDegrees;
    directionalLight_.azimuthDegrees = finiteOr(settings.azimuthDegrees, 127.9f);
    directionalLight_.elevationDegrees =
        std::max(-90.0f, std::min(90.0f, finiteOr(settings.elevationDegrees, 60.3f)));
    if (oldAzimuth != directionalLight_.azimuthDegrees || oldElevation != directionalLight_.elevationDegrees)
        InvalidateShadowCache();
    directionalLight_.intensity = std::max(0.0f, std::min(10000.0f, finiteOr(settings.intensity, 1.0f)));
    directionalLight_.color = {std::max(0.0f, std::min(1.0f, finiteOr(settings.color.x, 1.0f))),
                               std::max(0.0f, std::min(1.0f, finiteOr(settings.color.y, 0.96f))),
                               std::max(0.0f, std::min(1.0f, finiteOr(settings.color.z, 0.88f)))};
    directionalLight_.atmosphereEnabled = settings.atmosphereEnabled;
    directionalLight_.cloudsEnabled = settings.cloudsEnabled;
    directionalLight_.environmentResolution = settings.environmentResolution;
    directionalLight_.environmentMSAA = settings.environmentMSAA;
    directionalLight_.cloudCoverage = ClampFloat(finiteOr(settings.cloudCoverage, .48f), 0.f, 1.f);
    directionalLight_.cloudAltitude = ClampFloat(finiteOr(settings.cloudAltitude, 1500.f), 200.f, 6000.f);
    directionalLight_.cloudScale = ClampFloat(finiteOr(settings.cloudScale, 12000.f), 1000.f, 50000.f);
    directionalLight_.cloudDensity = ClampFloat(finiteOr(settings.cloudDensity, 2.f), 0.f, 8.f);
    directionalLight_.cloudSoftness = ClampFloat(finiteOr(settings.cloudSoftness, .1f), .01f, .5f);
    directionalLight_.cloudErosion = ClampFloat(finiteOr(settings.cloudErosion, .15f), 0.f, .5f);
    directionalLight_.cloudLighting = ClampFloat(finiteOr(settings.cloudLighting, 1.5f), 0.f, 4.f);
    directionalLight_.cloudWind = ClampFloat(finiteOr(settings.cloudWind, 15.f), 0.f, 100.f);
    directionalLight_.skyIntensity = ClampFloat(finiteOr(settings.skyIntensity, 1.0f), 0.0f, 4.0f);
    directionalLight_.skyDiffuse = ClampFloat(finiteOr(settings.skyDiffuse, 0.35f), 0.0f, 2.0f);
    directionalLight_.skyReflections = ClampFloat(finiteOr(settings.skyReflections, 0.65f), 0.0f, 2.0f);
    directionalLight_.sunGlow = ClampFloat(finiteOr(settings.sunGlow, 0.35f), 0.0f, 2.0f);
}

void Renderer::SetShadows(const ShadowSettings& settings)
{
    const ShadowSettings old = shadowSettings_;
    shadowSettings_ = settings;
    auto clamp = [](float x, float fallback, float lo, float hi)
    { return std::max(lo, std::min(hi, std::isfinite(x) ? x : fallback)); };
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
    sh.biasMode = std::max(0, std::min(2, sh.biasMode));
    sh.biasPrecision = clamp(sh.biasPrecision, 2.0f, 0.0f, 100.0f);
    sh.planeSlopeLimit = clamp(sh.planeSlopeLimit, 12.0f, 1.0f, 32.0f);
    sh.casterBiasPreset = std::max(0, std::min(1, sh.casterBiasPreset));
    sh.strength = clamp(sh.strength, 1.0f, 0.0f, 1.0f);
    sh.cachePadding = clamp(sh.cachePadding, 0.15f, 0.0f, 0.5f);
    sh.cacheMaxAge = std::max(0, std::min(600, sh.cacheMaxAge));
    if (old.resolution != sh.resolution || old.cascadeCount != sh.cascadeCount ||
        old.distance != sh.distance || old.splitLambda != sh.splitLambda ||
        old.cascadeBlend != sh.cascadeBlend || old.cacheEnabled != sh.cacheEnabled ||
        old.cachePadding != sh.cachePadding ||
        // Baked bias changes the contents of every cached cascade. Receiver-only
        // changes do not require new shadow maps.
        ((old.biasMode == 2 || sh.biasMode == 2) &&
         (old.biasMode != sh.biasMode || old.filterMode != sh.filterMode ||
          old.casterBiasPreset != sh.casterBiasPreset)))
        InvalidateShadowCache();
}

void Renderer::InvalidateShadowCache()
{
    for (auto& c : shadowCache_)
        c.valid = false;
}

// ------------------------------------------------------------------------------------------------
// Init
// ------------------------------------------------------------------------------------------------
void Renderer::Init(HWND hwnd, UINT w, UINT h)
{
    width_ = w;
    height_ = h;

    UINT factoryFlags = 0;
#ifdef _DEBUG
    {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg))))
        {
            dbg->EnableDebugLayer();
            factoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
        }
    }
#endif
    CHECK(CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&factory_)));

    // Tearing (uncapped, no vsync) is optional; needed for a clean vsync-off in windowed flip-model.
    {
        BOOL t = FALSE;
        if (SUCCEEDED(factory_->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &t, sizeof(t))))
            tearing_ = (t == TRUE);
    }

    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; SUCCEEDED(factory_->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                                    IID_PPV_ARGS(&adapter)));
         ++i)
    {
        DXGI_ADAPTER_DESC1 d;
        adapter->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            SUCCEEDED(
                D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), nullptr)))
            break;
        adapter.Reset();
    }
    if (!adapter)
        throw std::runtime_error("No D3D12 (feature level 12_0) GPU found.");
    CHECK(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev_)));

    // Large descriptor tables with dynamic indexing need Resource Binding Tier 2+.
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts = {};
    CHECK(dev_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts)));
    if (opts.ResourceBindingTier < D3D12_RESOURCE_BINDING_TIER_2)
        throw std::runtime_error("GPU does not support Resource Binding Tier 2 (needed for bindless).");

    // Check render-target blending and typed shader loads; retain a portable HDR fallback.
    const auto hdrSupported = [&](DXGI_FORMAT format)
    {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support = {};
        support.Format = format;
        const UINT required = D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_RENDER_TARGET |
                              D3D12_FORMAT_SUPPORT1_BLENDABLE | D3D12_FORMAT_SUPPORT1_SHADER_LOAD;
        return SUCCEEDED(
                   dev_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
               (support.Support1 & required) == required;
    };
    hdrFormat_ = hdrSupported(DXGI_FORMAT_R11G11B10_FLOAT) ? DXGI_FORMAT_R11G11B10_FLOAT
                                                           : DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (!hdrSupported(hdrFormat_))
        throw std::runtime_error("No blendable HDR render target format available.");

    D3D12_FEATURE_DATA_FORMAT_SUPPORT aoSupport = {};
    aoSupport.Format = DXGI_FORMAT_R8_UNORM;
    aoComputeSupported_ =
        SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &aoSupport, sizeof(aoSupport))) &&
        (aoSupport.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) != 0 &&
        (aoSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;

    // In-place HDR composition requires both typed UAV loads and stores.
    const auto typedUav = [&](DXGI_FORMAT format, UINT required2)
    {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support = {};
        support.Format = format;
        return SUCCEEDED(
                   dev_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
               (support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) != 0 &&
               (support.Support2 & required2) == required2;
    };
    aoFullComputeSupported_ =
        aoComputeSupported_ && typedUav(DXGI_FORMAT_R32_FLOAT, D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) &&
        typedUav(hdrFormat_, D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);

    aoBentSupported_ = aoFullComputeSupported_ &&
                       typedUav(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK(dev_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_)));
    // Optional independent queue; leave the direct-queue compute path available.
    if (aoFullComputeSupported_)
    {
        qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        if (SUCCEEDED(dev_->CreateCommandQueue(&qd, IID_PPV_ARGS(&aoQueue_))))
        {
            CHECK(dev_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&aoFence_)));
            aoQueue_->SetName(L"Async AO compute queue");
        }
    }

    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width = w;
    sd.Height = h;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; // sRGB is applied through the RTV format
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = kFrames;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    ComPtr<IDXGISwapChain1> sc1;
    CHECK(factory_->CreateSwapChainForHwnd(queue_.Get(), hwnd, &sd, nullptr, nullptr, &sc1));
    factory_->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    CHECK(sc1.As(&swap_));

    auto makeHeap =
        [&](D3D12_DESCRIPTOR_HEAP_TYPE type, UINT n, bool shaderVisible, ComPtr<ID3D12DescriptorHeap>& out)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = type;
        hd.NumDescriptors = n;
        hd.Flags =
            shaderVisible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        CHECK(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&out)));
    };
    makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kFrames * 2 + 4, false,
             rtvHeap_); // sRGB resolve, UNORM UI, then HDR scene
    makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2 + kMaxCascades, false, dsvHeap_);
    makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kEnvironmentSlot + 1, true, srvHeap_);
    dsvInc_ = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    rtvInc_ = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    srvInc_ = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    // Per-frame allocator + persistently mapped constant buffer.
    for (Frame& f : frames_)
    {
        CHECK(dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.alloc)));
        f.cb = CreateUploadBuffer(kCbSize);
        CHECK(f.cb->Map(0, nullptr, (void**)&f.cbPtr));
        if (aoQueue_)
        {
            CHECK(dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&f.aoAlloc)));
            auto makeList = [&](D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* alloc,
                                ComPtr<ID3D12GraphicsCommandList>& list, const wchar_t* name)
            {
                CHECK(dev_->CreateCommandList(0, type, alloc, nullptr, IID_PPV_ARGS(&list)));
                CHECK(list->Close());
                list->SetName(name);
            };
            makeList(D3D12_COMMAND_LIST_TYPE_COMPUTE, f.aoAlloc.Get(), f.aoPrepareCmd, L"AO async compute");
            makeList(D3D12_COMMAND_LIST_TYPE_DIRECT, f.alloc.Get(), f.aoPostCmd, L"Graphics after async AO");
            makeList(D3D12_COMMAND_LIST_TYPE_DIRECT, f.alloc.Get(), f.aoSkyCmd,
                     L"Shadows and opaque during AO");
        }
    }
    CHECK(dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames_[0].alloc.Get(), nullptr,
                                  IID_PPV_ARGS(&cmd_)));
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

void Renderer::Resize(UINT w, UINT h)
{
    if (!swap_ || w == 0 || h == 0 || (w == width_ && h == height_))
        return;
    WaitIdle();
    for (auto& b : backBuffers_)
        b.Reset();
    depth_.Reset();
    hdrScene_.Reset();
    aoLinear_.Reset();
    aoRaw_.Reset();
    aoFiltered_.Reset();
    aoBentRaw_.Reset();
    aoBentFiltered_.Reset();
    CHECK(swap_->ResizeBuffers(kFrames, w, h, DXGI_FORMAT_UNKNOWN,
                               tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0));
    width_ = w;
    height_ = h;
    InvalidateShadowCache();
    CreateSizeDependent();
}

void Renderer::WaitIdle()
{
    CHECK(queue_->Signal(fence_.Get(), ++fenceValue_));
    if (fence_->GetCompletedValue() < fenceValue_)
    {
        CHECK(fence_->SetEventOnCompletion(fenceValue_, fenceEvent_));
        WaitForSingleObject(fenceEvent_, INFINITE);
    }
}

void Renderer::InitImGui(HWND hwnd)
{
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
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
    if (!imguiReady_)
        return;
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    uiBegun_ = true;
}
