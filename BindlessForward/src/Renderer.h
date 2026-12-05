#pragma once
#include "Common.h"
#include "Model.h"

// Directional light is specified by azimuth/elevation in degrees. The direction
// points from the shaded surface toward the light source. Intensity is a
// linear scalar applied to direct PBR lighting; color is linear RGB.
struct DirectionalLightSettings
{
    float azimuthDegrees = 127.9f;
    float elevationDegrees = 60.3f;
    float intensity = 10.0f;
    DirectX::XMFLOAT3 color = {1.0f, 0.96f, 0.88f};
    bool atmosphereEnabled = true;
    bool cloudsEnabled = true;
    float cloudCoverage = 0.65f;
    float cloudAltitude = 1500.0f;
    float cloudScale = 12000.0f;
    float cloudDensity = 5.0f;
    float cloudSoftness = 0.50f;
    float cloudErosion = 0.15f;
    float cloudLighting = 1.5f;
    float cloudWind = 15.0f;
    int environmentResolution = 256;
    int environmentMSAA = 1;
    float skyIntensity = 1.0f;
    float skyDiffuse = 1.0f;
    float skyReflections = 1.0f;
    float sunGlow = 1.0f;
    bool glassReflections = true; // artistic glass approximation for BLEND materials
};

// Directional cascaded shadow maps. Legacy bias values are in shadow texels.
struct ShadowSettings
{
    bool enabled = true;
    int resolution = 1024;
    int cascadeCount = 3;
    int filterMode = 2; // 0 = point, 1 = hardware 2x2, 2 = hardware 6x6 tent
    float distance = 80.0f;
    float splitLambda = 0.85f;
    float cascadeBlend = 0.10f;
    float distanceFade = 0.10f;
    float depthBias = 1.0f;
    float slopeBias = 2.0f;
    int biasMode = 1; // 0 legacy, 1 receiver plane, 2 rasterizer caster bias
    float biasPrecision = 100.0f; // normalized depth epsilon in millionths
    float planeSlopeLimit = 32.0f; // max depth gradient per texel, in world texel units
    bool planeTowardLightOnly = true;
    int casterBiasPreset = 1; // 0 tight (half bound), 1 conservative (full bound)
    float strength = 1.0f;
    bool cacheEnabled = false;
    float cachePadding = 0.15f; // extra half-width for camera motion, not extra texture memory
    int cacheMaxAge = 0;        // 0 = reuse indefinitely while coverage remains valid
};

struct SolidAngleSettings
{
    bool enabled = true;
    int quality = 0; // 8, 16, 48 depth samples
    float radius = 1.25f;
    float power = 4.0f;
    float strength = 1.0f;
    float fadeDistance = 100.0f;
    bool distanceScale = false;
    int filterRadius = 4;
    bool computeDenoiser = true;
    bool fastUpsampler = true;
    bool fullCompute = true;
    bool asyncCompute = true;
    bool depthPrepass = true;
    int indirectAOMode = 0; // 0 legacy; 1 diffuse; 2 Frostbite; 3 bent; 4 both; 5/6 diagnostics
    int debugMode = 0;      // 0 off, 1 filtered, 2 raw, 3 depth, 4 normals
};

// Minimal D3D12 forward renderer.
//
// Bindless layout (one shader-visible CBV/SRV/UAV heap):
//   [0 .. kMaxTextures)                      Texture2D SRVs   -> gTextures[] (space1)
//   [kMaxTextures .. kMaxTextures+kMaxBuf)   raw buffer SRVs  -> gBuffers[]  (space2): shared geometry pages
// Mesh primitives share large vertex pages; each draw carries a page SRV index and byte offset.
// Materials are a structured buffer bound as a root SRV. Each draw = 20 root constants.
class Renderer
{
  public:
    Renderer() = default;
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    void Init(HWND hwnd, UINT width, UINT height);
    void LoadModel(
        const ModelData&
            model); // replaces whatever scene was loaded before; callable at any time between frames
    void InitImGui(HWND hwnd); // call after Init
    void BeginUI();            // starts an ImGui frame; build UI after this, then call Render()
    void Resize(UINT width, UINT height);
    bool SupportsEnvironmentMSAA(UINT count) const { return count < 9 && environmentSampleSupported_[count]; }
    void SetDirectionalLight(const DirectionalLightSettings& settings);
    void SetShadows(const ShadowSettings& settings);
    void SetACES(bool enabled, float exposureEV)
    {
        acesEnabled_ = enabled;
        exposureEV_ = exposureEV;
    }
    void SetSolidAngle(const SolidAngleSettings& settings)
    {
        solidAngle_ = settings;
    }
    bool SupportsBentAO() const
    {
        return aoBentSupported_;
    }
    bool SupportsComputeDenoiser() const
    {
        return aoComputeSupported_;
    }
    bool SupportsFullComputeAO() const
    {
        return aoFullComputeSupported_;
    }
    bool SupportsAsyncAO() const
    {
        return aoQueue_.Get() != nullptr;
    }
    bool UsesPackedHDR() const
    {
        return hdrFormat_ == DXGI_FORMAT_R11G11B10_FLOAT;
    }
    // Call after any future caster transform, geometry, alpha-mask or material edit.
    void InvalidateShadowCache();
    UINT GetShadowUpdates() const
    {
        return shadowUpdates_;
    }
    UINT GetShadowReuses() const
    {
        return shadowReuses_;
    }
    UINT64 GetShadowTriangles() const
    {
        return shadowTriangles_;
    }
    // Editor transforms only update CPU draw metadata; geometry stays resident.
    UINT64 EditorTextureHandle(size_t index, bool redOnly = false) const
    {
        if (index >= editorTextureSlots_.size())
            return 0;
        const UINT slot = redOnly ? editorOcclusionSlots_[index] : editorTextureSlots_[index];
        if (slot >= kMaxTextures)
            return 0;
        return srvHeap_->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(slot) * srvInc_;
    }
    D3D12_RESOURCE_DESC EditorTextureDesc(size_t index) const
    {
        if (index >= editorTextureSlots_.size()) return {};
        return resources_[editorTextureSlots_[index]]->GetDesc();
    }
    size_t EditorDrawCount() const
    {
        return draws_.size();
    }
    DirectX::XMFLOAT4X4 EditorWorld(size_t index) const;
    DirectX::XMFLOAT3 EditorCenter(size_t index) const;
    void EditorSetWorld(size_t index, const DirectX::XMFLOAT4X4& world);
    void EditorSetSelection(std::vector<size_t> indices) { editorSelection_ = std::move(indices); }
    void Render(DirectX::FXMMATRIX view, const DirectX::XMFLOAT3& camPos);

    void SetVSync(bool on)
    {
        vsync_ = on;
    }
    bool GetVSync() const
    {
        return vsync_;
    }
    bool TearingSupported() const
    {
        return tearing_;
    } // if false, vsync-off just runs uncapped via the compositor

    static constexpr UINT kFrames = 3;        // swap-chain buffers == frames in flight
    static constexpr UINT kMaxTextures = 256; // keep in sync with Forward.hlsl
    // Descriptor slots now represent geometry pages, not individual glTF primitives.
    // At 256 MiB/page this supports up to 64 GiB of packed vertex data with 256 slots.
    static constexpr UINT kMaxBuffers = 256;
    static constexpr UINT kImGuiSlot = kMaxTextures + kMaxBuffers;
    static constexpr UINT kShadowSlot = kImGuiSlot + 1;
    static constexpr UINT kHdrSlot = kShadowSlot + 1;
    static constexpr UINT kDepthSlot = kHdrSlot + 1;
    static constexpr UINT kAOLinearSlot = kDepthSlot + 1;
    static constexpr UINT kAORawSlot = kAOLinearSlot + 1;
    static constexpr UINT kAOFilteredSlot = kAORawSlot + 1;
    static constexpr UINT kAORawUavSlot = kAOFilteredSlot + 1;
    static constexpr UINT kAOFilteredUavSlot = kAORawUavSlot + 1;
    static constexpr UINT kAOLinearUavSlot = kAOFilteredUavSlot + 1;
    static constexpr UINT kAOHdrUavSlot = kAOLinearUavSlot + 1;
    static constexpr UINT kAOBentRawSlot = kAOHdrUavSlot + 1;
    static constexpr UINT kAOBentFilteredSlot = kAOBentRawSlot + 1;
    static constexpr UINT kAOBentRawUavSlot = kAOBentFilteredSlot + 1;
    static constexpr UINT kAOBentFilteredUavSlot = kAOBentRawUavSlot + 1;
    static constexpr UINT kEnvironmentSlot = kAOBentFilteredUavSlot + 1;
    static constexpr UINT kEnvironmentMips = 6;
    static constexpr UINT kMaxCascades = 4;

  private:
    struct Frame
    {
        ComPtr<ID3D12CommandAllocator> aoAlloc;
        ComPtr<ID3D12GraphicsCommandList> aoPrepareCmd;
        ComPtr<ID3D12GraphicsCommandList> aoCompositeCmd;
        ComPtr<ID3D12GraphicsCommandList> aoSkyCmd;
        ComPtr<ID3D12GraphicsCommandList> aoPostCmd;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12Resource> cb;
        uint8_t* cbPtr = nullptr;
        UINT64 fence = 0;
    };
    struct Draw
    {
        UINT vb, vertexByteOffset, indexCount, material; // shared geometry page + byte offset
        D3D12_INDEX_BUFFER_VIEW ibv;                     // per-mesh IB for the post-transform cache
        DirectX::XMFLOAT4X4 world;
        DirectX::XMFLOAT3 sortCenter; // world-space mesh bounds center for BLEND sorting
        DirectX::XMFLOAT3 localCenter, localExtent;
        DirectX::XMFLOAT3 boundsExtent; // world AABB half extent
        bool transparent = false;
        bool masked = false;
    };
    using Uploads = std::vector<ComPtr<ID3D12Resource>>;

    void CreateSizeDependent();
    void CreatePipeline();
    void EnsureEnvironmentResources();
    void EnsureShadowMaps();
    D3D12_CPU_DESCRIPTOR_HANDLE ShadowDsv(UINT cascade) const;
    void ClearBindlessSlots();
    void WaitIdle();

    ComPtr<ID3D12Resource> CreateUploadBuffer(UINT64 size);
    ComPtr<ID3D12Resource> CreateDefaultBuffer(
        const void* data, UINT64 bytes, Uploads& uploads,
        D3D12_RESOURCE_STATES finalState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    UINT CreateTexture(const TextureData& tex, Uploads& uploads, DXGI_FORMAT requestedFormat = DXGI_FORMAT_UNKNOWN); // returns heap slot
    D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(UINT heapSlot) const;

    UINT width_ = 0, height_ = 0;
    bool vsync_ = true;
    bool tearing_ = false;
    bool imguiReady_ = false;
    bool uiBegun_ = false;
    DirectionalLightSettings directionalLight_{};
    ShadowSettings shadowSettings_{};
    UINT shadowResolution_ = 0, shadowCascadeCount_ = 0;
    struct CachedCascade
    {
        bool valid = false;
        DirectX::XMFLOAT4X4 matrix{};
        float x = 0, y = 0, radius = 0, minZ = 0, maxZ = 0;
        float depthPerTexel = 0;
        UINT64 lastUpdate = 0;
    };
    CachedCascade shadowCache_[kMaxCascades]{};
    UINT64 shadowFrame_ = 0;
    UINT shadowUpdates_ = 0, shadowReuses_ = 0;
    UINT64 shadowTriangles_ = 0;
    UINT dsvInc_ = 0;

    ComPtr<IDXGIFactory6> factory_;
    ComPtr<ID3D12Device> dev_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12CommandQueue> aoQueue_;
    ComPtr<ID3D12Fence> aoFence_;
    ComPtr<ID3D12PipelineState> psoDepthPrepass_;
    ComPtr<ID3D12PipelineState> psoDepthMaskPrepass_;
    ComPtr<ID3D12PipelineState> psoOpaqueEqual_;
    UINT64 aoFenceValue_ = 0;
    ComPtr<IDXGISwapChain3> swap_;
    ComPtr<ID3D12DescriptorHeap> rtvHeap_, dsvHeap_, srvHeap_;
    UINT rtvInc_ = 0, srvInc_ = 0;
    ComPtr<ID3D12Resource> backBuffers_[kFrames];
    ComPtr<ID3D12Resource> depth_, shadowMap_, hdrScene_;
    DXGI_FORMAT hdrFormat_ = DXGI_FORMAT_R11G11B10_FLOAT;
    ComPtr<ID3D12RootSignature> tonemapRoot_;
    ComPtr<ID3D12PipelineState> tonemapPSO_;
    SolidAngleSettings solidAngle_{};
    ComPtr<ID3D12Resource> aoLinear_, aoRaw_, aoFiltered_;
    ComPtr<ID3D12RootSignature> aoRoot_, aoComputeRoot_;
    ComPtr<ID3D12PipelineState> aoComputePSO_;
    bool aoComputeSupported_ = false;
    bool aoFullComputeSupported_ = false;
    bool aoBentSupported_ = false;
    ComPtr<ID3D12Resource> aoBentRaw_, aoBentFiltered_;
    ComPtr<ID3D12RootSignature> indirectRootSig_;
    ComPtr<ID3D12PipelineState> aoBentAnglePSO_, aoBentFilterPSO_;
    ComPtr<ID3D12PipelineState> psoIndirectScalar_, psoIndirectBent_;

    ComPtr<ID3D12PipelineState> aoDepthComputePSO_;
    ComPtr<ID3D12PipelineState> aoAngleComputePSO_;
    ComPtr<ID3D12PipelineState> aoCompositeComputePSO_;
    ComPtr<ID3D12PipelineState> aoDepthPSO_, aoPSO_, aoFilterPSO_, aoVerticalPSO_, aoCompositePSO_,
        aoDebugPSO_;
    bool acesEnabled_ = true;
    float exposureEV_ = 0.0f;
    Frame frames_[kFrames];
    ComPtr<ID3D12GraphicsCommandList> cmd_;
    ComPtr<ID3D12Fence> fence_;
    UINT64 fenceValue_ = 0;
    HANDLE fenceEvent_ = nullptr;
    ComPtr<ID3D12RootSignature> rootSig_, shadowRootSig_;
    ComPtr<ID3D12PipelineState> psoShadow_, psoShadowMask_;
    // [bias preset][filter mode][opaque/masked]; immutable rasterizer state.
    ComPtr<ID3D12PipelineState> psoShadowCasterBias_[2][3][2];
    ComPtr<ID3D12PipelineState> psoSky_, psoEnvironment_;
    ComPtr<ID3D12Resource> environment_, environmentMSAA_;
    ComPtr<ID3D12DescriptorHeap> environmentMSAARtvs_;
    ComPtr<ID3D12PipelineState> environmentMSAAPso_[9];
    bool environmentSampleSupported_[9] = {};
    UINT environmentSize_ = 0, environmentSamples_ = 0;
    ComPtr<ID3D12DescriptorHeap> environmentRtvs_;
    bool environmentArray_ = false;
    bool environmentValid_ = false;
    float environmentKey_[32] = {};
    DirectX::XMFLOAT3 environmentCamera_{};
    DirectX::XMFLOAT2 environmentWind_{};
    ComPtr<ID3D12PipelineState> pso_;      // opaque + mask
    std::vector<size_t> editorSelection_;
    ComPtr<ID3D12PipelineState> psoOutline_;
    ComPtr<ID3D12PipelineState> psoBlend_; // alpha blended, depth test on / depth writes off

    // Scene
    std::vector<ComPtr<ID3D12Resource>> resources_; // keeps GPU resources alive
    std::vector<UINT> editorTextureSlots_;
    std::vector<UINT> editorOcclusionSlots_;
    ComPtr<ID3D12Resource> materialBuf_;
    std::vector<Draw> draws_;
    UINT cloudSlot_ = 0;
    UINT texCount_ = 0, bufCount_ = 0;
};
