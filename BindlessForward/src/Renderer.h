#pragma once
#include "Common.h"
#include "Model.h"

// Minimal D3D12 forward renderer.
//
// Bindless layout (one shader-visible CBV/SRV/UAV heap):
//   [0 .. kMaxTextures)                      Texture2D SRVs   -> gTextures[] (space1)
//   [kMaxTextures .. kMaxTextures+kMaxBuf)   raw buffer SRVs  -> gBuffers[]  (space2): all vertex buffers (indices use a normal index buffer, see below)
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
    void Render(DirectX::FXMMATRIX view, const DirectX::XMFLOAT3& camPos);

    void SetVSync(bool on) { vsync_ = on; }
    bool GetVSync() const { return vsync_; }
    bool TearingSupported() const { return tearing_; } // if false, vsync-off just runs uncapped via the compositor

    static constexpr UINT kFrames      = 3;   // swap-chain buffers == frames in flight
    static constexpr UINT kMaxTextures = 256; // keep in sync with Forward.hlsl
    static constexpr UINT kMaxBuffers  = 256;
    static constexpr UINT kImGuiSlot   = kMaxTextures + kMaxBuffers; // one extra heap slot for ImGui's font texture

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
        UINT                      vb, indexCount, material; // vb = index into gBuffers[]
        D3D12_INDEX_BUFFER_VIEW   ibv;                      // real IB so the GPU's post-transform vertex cache works
        DirectX::XMFLOAT4X4       world;
    };
    using Uploads = std::vector<ComPtr<ID3D12Resource>>;

    void CreateSizeDependent();
    void CreatePipeline();
    void ClearBindlessSlots();
    void WaitIdle();

    ComPtr<ID3D12Resource> CreateUploadBuffer(UINT64 size);
    ComPtr<ID3D12Resource> CreateDefaultBuffer(const void* data, UINT64 bytes, Uploads& uploads,
        D3D12_RESOURCE_STATES finalState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    UINT                   CreateTexture(const TextureData& tex, Uploads& uploads); // returns heap slot
    UINT                   CreateRawBuffer(const void* data, UINT64 bytes, Uploads& uploads); // returns gBuffers[] index
    D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(UINT heapSlot) const;

    UINT width_ = 0, height_ = 0;
    bool vsync_   = true;
    bool tearing_ = false;
    bool imguiReady_ = false;
    bool uiBegun_    = false;

    ComPtr<IDXGIFactory6>              factory_;
    ComPtr<ID3D12Device>               dev_;
    ComPtr<ID3D12CommandQueue>         queue_;
    ComPtr<IDXGISwapChain3>            swap_;
    ComPtr<ID3D12DescriptorHeap>       rtvHeap_, dsvHeap_, srvHeap_;
    UINT                               rtvInc_ = 0, srvInc_ = 0;
    ComPtr<ID3D12Resource>             backBuffers_[kFrames];
    ComPtr<ID3D12Resource>             depth_;
    Frame                              frames_[kFrames];
    ComPtr<ID3D12GraphicsCommandList>  cmd_;
    ComPtr<ID3D12Fence>                fence_;
    UINT64                             fenceValue_ = 0;
    HANDLE                             fenceEvent_ = nullptr;
    ComPtr<ID3D12RootSignature>        rootSig_;
    ComPtr<ID3D12PipelineState>        pso_;

    // Scene
    std::vector<ComPtr<ID3D12Resource>> resources_; // keeps GPU resources alive
    ComPtr<ID3D12Resource>              materialBuf_;
    std::vector<Draw>                   draws_;
    UINT                                texCount_ = 0, bufCount_ = 0;
};
