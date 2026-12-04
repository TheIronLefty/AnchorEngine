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
    float intensity = 1.0f;
    DirectX::XMFLOAT3 color = { 1.0f, 0.96f, 0.88f };
};

// Directional cascaded shadow maps. Bias values are receiver-side, in shadow texels.
struct ShadowSettings
{
    bool enabled = true;
    int resolution = 1024;
    int cascadeCount = 3;
    int filterMode = 2; // 0 = point, 1 = hardware 2x2, 2 = hardware 6x6 tent
    float distance = 80.0f;
    float splitLambda = 0.65f;
    float cascadeBlend = 0.10f;
    float distanceFade = 0.10f;
    float depthBias = 0.6f;
    float slopeBias = 1.5f;
    float strength = 1.0f;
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
    void LoadModel(const ModelData& model); // replaces whatever scene was loaded before; callable at any time between frames
    void InitImGui(HWND hwnd);              // call after Init
    void BeginUI();                         // starts an ImGui frame; build UI after this, then call Render()
    void Resize(UINT width, UINT height);
    void SetDirectionalLight(const DirectionalLightSettings& settings);
    void SetShadows(const ShadowSettings& settings);
    void Render(DirectX::FXMMATRIX view, const DirectX::XMFLOAT3& camPos);

    void SetVSync(bool on) { vsync_ = on; }
    bool GetVSync() const { return vsync_; }
    bool TearingSupported() const { return tearing_; } // if false, vsync-off just runs uncapped via the compositor

    static constexpr UINT kFrames      = 3;   // swap-chain buffers == frames in flight
    static constexpr UINT kMaxTextures = 256; // keep in sync with Forward.hlsl
    // Descriptor slots now represent geometry pages, not individual glTF primitives.
    // At 256 MiB/page this supports up to 64 GiB of packed vertex data with 256 slots.
    static constexpr UINT kMaxBuffers  = 256;
    static constexpr UINT kImGuiSlot   = kMaxTextures + kMaxBuffers;
    static constexpr UINT kShadowSlot  = kImGuiSlot + 1;
    static constexpr UINT kMaxCascades = 4;

private:
    struct Frame
    {
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12Resource>         cb;
        uint8_t*                       cbPtr = nullptr;
        UINT64                         fence = 0;
    };
    struct Draw
    {
        UINT                      vb, vertexByteOffset, indexCount, material; // shared geometry page + byte offset
        D3D12_INDEX_BUFFER_VIEW   ibv;                                          // per-mesh IB for the post-transform cache
        DirectX::XMFLOAT4X4       world;
        DirectX::XMFLOAT3         sortCenter; // world-space mesh bounds center for BLEND sorting
        DirectX::XMFLOAT3         boundsExtent; // world AABB half extent
        bool                      transparent = false;
        bool                      masked = false;
    };
    using Uploads = std::vector<ComPtr<ID3D12Resource>>;

    void CreateSizeDependent();
    void CreatePipeline();
    void EnsureShadowMaps();
    D3D12_CPU_DESCRIPTOR_HANDLE ShadowDsv(UINT cascade) const;
    void ClearBindlessSlots();
    void WaitIdle();

    ComPtr<ID3D12Resource> CreateUploadBuffer(UINT64 size);
    ComPtr<ID3D12Resource> CreateDefaultBuffer(const void* data, UINT64 bytes, Uploads& uploads,
        D3D12_RESOURCE_STATES finalState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    UINT                   CreateTexture(const TextureData& tex, Uploads& uploads); // returns heap slot
    D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(UINT heapSlot) const;

    UINT width_ = 0, height_ = 0;
    bool vsync_   = true;
    bool tearing_ = false;
    bool imguiReady_ = false;
    bool uiBegun_    = false;
    DirectionalLightSettings directionalLight_{};
    ShadowSettings shadowSettings_{};
    UINT shadowResolution_ = 0, shadowCascadeCount_ = 0;
    UINT dsvInc_ = 0;

    ComPtr<IDXGIFactory6>              factory_;
    ComPtr<ID3D12Device>               dev_;
    ComPtr<ID3D12CommandQueue>         queue_;
    ComPtr<IDXGISwapChain3>            swap_;
    ComPtr<ID3D12DescriptorHeap>       rtvHeap_, dsvHeap_, srvHeap_;
    UINT                               rtvInc_ = 0, srvInc_ = 0;
    ComPtr<ID3D12Resource>             backBuffers_[kFrames];
    ComPtr<ID3D12Resource>             depth_, shadowMap_;
    Frame                              frames_[kFrames];
    ComPtr<ID3D12GraphicsCommandList>  cmd_;
    ComPtr<ID3D12Fence>                fence_;
    UINT64                             fenceValue_ = 0;
    HANDLE                             fenceEvent_ = nullptr;
    ComPtr<ID3D12RootSignature>        rootSig_, shadowRootSig_;
    ComPtr<ID3D12PipelineState>        psoShadow_, psoShadowMask_;
    ComPtr<ID3D12PipelineState>        pso_;      // opaque + mask
    ComPtr<ID3D12PipelineState>        psoBlend_; // alpha blended, depth test on / depth writes off

    // Scene
    std::vector<ComPtr<ID3D12Resource>> resources_; // keeps GPU resources alive
    ComPtr<ID3D12Resource>              materialBuf_;
    std::vector<Draw>                   draws_;
    UINT                                texCount_ = 0, bufCount_ = 0;
};
