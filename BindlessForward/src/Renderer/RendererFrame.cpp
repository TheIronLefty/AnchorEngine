#include "RendererInternal.h"

// Frame orchestration. The pass fragments intentionally share this scope to
// preserve the existing command-list, resource-state and fence dependencies.
void Renderer::Render(FXMMATRIX view, const XMFLOAT3& camPos)
{
    EnsureEnvironmentResources();
    const UINT bb = swap_->GetCurrentBackBufferIndex();
    Frame& f = frames_[bb];

    if (fence_->GetCompletedValue() < f.fence)
    {
        CHECK(fence_->SetEventOnCompletion(f.fence, fenceEvent_));
        WaitForSingleObject(fenceEvent_, INFINITE);
    }

#include "Passes/FrameConstants.inl"

#include "Passes/ShadowSetup.inl"

#include "Passes/FrameSetup.inl"

#include "Passes/DepthPrepass.inl"

#include "Passes/ShadowDraw.inl"

#include "Passes/Opaque.inl"

#include "Passes/AmbientOcclusion.inl"

#include "Passes/Postprocess.inl"

    D3D12_RESOURCE_BARRIER toPresent =
        Transition(backBuffers_[bb].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    cmd_->ResourceBarrier(1, &toPresent);
    CHECK(cmd_->Close());

    ID3D12CommandList* lists[] = {cmd_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    if (prepassAsync)
    {
        cmd_.Swap(f.aoPostCmd);
        cmd_.Swap(f.aoSkyCmd);
    }
    else if (asyncAO)
        cmd_.Swap(f.aoPostCmd); // restore the ordinary direct list
    CHECK(swap_->Present(vsync_ ? 1 : 0, (!vsync_ && tearing_) ? DXGI_PRESENT_ALLOW_TEARING : 0));

    CHECK(queue_->Signal(fence_.Get(), ++fenceValue_));
    f.fence = fenceValue_;
}
