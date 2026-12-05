// Legacy AO composition and mixed/full/async compute fallbacks.
// Included inside Renderer::Render; shares the frame-local variables.

    bool asyncAO = false;
    // Indirect mode already applied AO during shading: do not multiply HDR again.
    if (indirectAO)
    {
        cmd_->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
        auto restoreDepth = Transition(depth_.Get(), combinedDepthRead, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        cmd_->ResourceBarrier(1, &restoreDepth);
        cmd_->SetGraphicsRootSignature(rootSig_.Get());
        bindCommon();
        cmd_->SetGraphicsRootDescriptorTable(5, shadowGpu);
        cmd_->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    }
    else if (prepassAO)
    {
        cmd_->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
        submitList(queue_.Get(), cmd_.Get());
        CHECK(queue_->Wait(aoFence_.Get(), earlyAOReady));
        cmd_.Swap(f.aoPostCmd);
        CHECK(cmd_->Reset(f.alloc.Get(), nullptr));
        cmd_->SetDescriptorHeaps(1, heaps);
        cmd_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const auto cs = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto ps = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        const auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET;
        const auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        auto toUav = Transition(hdrScene_.Get(), rt, uav);
        cmd_->ResourceBarrier(1, &toUav);
        cmd_->SetComputeRootSignature(aoComputeRoot_.Get());
        cmd_->SetComputeRoot32BitConstants(4, 16, constants, 0);
        auto bind = [&](UINT root, UINT slot)
        {
            auto gpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
            gpu.ptr += UINT64(slot) * srvInc_;
            cmd_->SetComputeRootDescriptorTable(root, gpu);
        };
        bind(0, kAOLinearSlot);
        bind(1, kAORawSlot);
        bind(2, kAORawSlot);
        bind(hdrFormat_ == DXGI_FORMAT_R11G11B10_FLOAT ? 6 : 8, kAOHdrUavSlot);
        {
            GpuEvent event(cmd_.Get(), "AO / Upsample + HDR composite (direct compute)", kAOEvent);
            cmd_->SetPipelineState(aoCompositeComputePSO_.Get());
            cmd_->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
        }
        D3D12_RESOURCE_BARRIER restore[] = {
            Transition(hdrScene_.Get(), uav, rt), Transition(aoLinear_.Get(), cs, ps),
            Transition(aoRaw_.Get(), cs, ps), Transition(aoFiltered_.Get(), cs, ps),
            Transition(depth_.Get(), combinedDepthRead, D3D12_RESOURCE_STATE_DEPTH_WRITE)};
        cmd_->ResourceBarrier(5, restore);
        cmd_->RSSetViewports(1, &vp);
        cmd_->RSSetScissorRects(1, &sc);
        cmd_->SetGraphicsRootSignature(rootSig_.Get());
        bindCommon();
        cmd_->SetGraphicsRootDescriptorTable(5, shadowGpu);
        cmd_->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    }
    else if (solidAngle_.enabled)
    {
        cmd_->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
        const bool fullCompute =
            solidAngle_.fullCompute && solidAngle_.computeDenoiser && aoFullComputeSupported_;
        asyncAO = fullCompute && solidAngle_.asyncCompute && aoQueue_;
        const auto depthReadState = fullCompute ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                                : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        auto barrier = Transition(depth_.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, depthReadState);
        if (!asyncAO)
            cmd_->ResourceBarrier(1, &barrier);
        const UINT aw = (width_ + 3) & ~3u, ah = (height_ + 3) & ~3u;
        const D3D12_VIEWPORT avp = {0, 0, float(aw), float(ah), 0, 1};
        const D3D12_RECT asc = {0, 0, LONG(aw), LONG(ah)};
        const float tanHalf = tanf(kCameraFov * 0.5f);
        const float constants[16] = {float(width_),
                                     float(height_),
                                     tanHalf * aspect,
                                     tanHalf,
                                     kCameraNear,
                                     kCameraFar,
                                     ClampFloat(solidAngle_.radius, 0.05f, 10.0f),
                                     ClampFloat(solidAngle_.power, 0.1f, 4.0f),
                                     ClampFloat(solidAngle_.strength, 0.0f, 1.0f),
                                     ClampFloat(solidAngle_.fadeDistance, 1.0f, kCameraFar),
                                     float(std::max(0, std::min(2, solidAngle_.quality))),
                                     float(std::max(0, std::min(5, solidAngle_.filterRadius))),
                                     float(solidAngle_.distanceScale),
                                     float(solidAngle_.debugMode),
                                     0.0f,
                                     float(solidAngle_.fastUpsampler)};
        if (fullCompute)
        {
            const auto ps = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            const auto cs = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            const auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            const auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET;
            const auto common = D3D12_RESOURCE_STATE_COMMON;
            ID3D12GraphicsCommandList* workCmd = cmd_.Get();
            auto submit = [&](ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list)
            {
                CHECK(list->Close());
                ID3D12CommandList* lists[] = {list};
                queue->ExecuteCommandLists(1, lists);
            };
            if (asyncAO)
            {
                // Release graphics-only states on the direct queue. Compute lists
                // never record transitions involving PIXEL_SHADER_RESOURCE or RT.
                // Batch the producer release. Sky runs after AO, so all five
                // compute passes can use one command list and one queue handoff.
                D3D12_RESOURCE_BARRIER release[] = {
                    barrier, Transition(aoLinear_.Get(), ps, cs), Transition(aoRaw_.Get(), ps, cs),
                    Transition(aoFiltered_.Get(), ps, cs), Transition(hdrScene_.Get(), rt, common)};
                cmd_->ResourceBarrier(5, release);
                submit(queue_.Get(), cmd_.Get());
                const UINT64 depthReady = ++fenceValue_;
                CHECK(queue_->Signal(fence_.Get(), depthReady));
                CHECK(aoQueue_->Wait(fence_.Get(), depthReady));
                // The existing per-frame direct fence also covers all prior AO
                // submissions, because direct waits for AO before its final signal.
                CHECK(f.aoAlloc->Reset());
                CHECK(f.aoPrepareCmd->Reset(f.aoAlloc.Get(), nullptr));
                workCmd = f.aoPrepareCmd.Get();
                workCmd->SetDescriptorHeaps(1, heaps);
            }
            const auto aoRest = asyncAO ? cs : ps;
            const UINT hw = (width_ + 1) / 2, hh = (height_ + 1) / 2;
            const UINT paw = (hw + 3) & ~3u, pah = (hh + 3) & ~3u;
            auto change =
                [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
            {
                auto b = Transition(resource, before, after);
                workCmd->ResourceBarrier(1, &b);
            };
            auto bind = [&](UINT root, UINT slot)
            {
                auto gpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
                gpu.ptr += UINT64(slot) * srvInc_;
                workCmd->SetComputeRootDescriptorTable(root, gpu);
            };
            auto dispatch = [&](const char* name, ID3D12PipelineState* pso, UINT w, UINT h)
            {
                GpuEvent event(workCmd, name, kAOEvent);
                workCmd->SetPipelineState(pso);
                workCmd->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
            };
            workCmd->SetComputeRootSignature(aoComputeRoot_.Get());
            workCmd->SetComputeRoot32BitConstants(4, 16, constants, 0);
            // Depth prep (full padded atlas).
            change(aoLinear_.Get(), aoRest, uav);
            bind(5, kDepthSlot);       // t0
            bind(7, kAOLinearUavSlot); // u2
            dispatch("AO / Depth preparation", aoDepthComputePSO_.Get(), aw, ah);
            change(aoLinear_.Get(), uav, cs);
            // Horizon evaluation (half padded atlas).
            change(aoRaw_.Get(), aoRest, uav);
            bind(0, kAOLinearSlot); // t1
            bind(3, kAORawUavSlot); // u0
            dispatch("AO / Solid angle", aoAngleComputePSO_.Get(), paw, pah);
            change(aoRaw_.Get(), uav, cs);
            // Same two shared-memory denoiser dispatches as the mixed path.
            if (solidAngle_.debugMode != 2)
            {
                change(aoFiltered_.Get(), aoRest, uav);
                bind(1, kAORawSlot);
                bind(2, kAORawSlot);
                bind(3, kAOFilteredUavSlot);
                dispatch("AO / Horizontal compute filter", aoComputePSO_.Get(), hw, hh);
                change(aoFiltered_.Get(), uav, cs);
                change(aoRaw_.Get(), cs, uav);
                bind(1, kAOFilteredSlot);
                bind(2, kAOFilteredSlot);
                bind(3, kAORawUavSlot);
                const float vertical = 1.0f;
                workCmd->SetComputeRoot32BitConstants(4, 1, &vertical, 14);
                dispatch("AO / Vertical compute filter", aoComputePSO_.Get(), hw, hh);
                change(aoRaw_.Get(), uav, cs);
                if (!asyncAO)
                    change(aoFiltered_.Get(), cs, ps);
            }
            // Full-resolution reconstruction and in-place HDR multiplication.
            // Each thread owns exactly one HDR pixel; no cross-thread RMW hazard.
            change(hdrScene_.Get(), asyncAO ? common : rt, uav);
            bind(1, kAORawSlot);
            bind(2, kAORawSlot);
            bind(hdrFormat_ == DXGI_FORMAT_R11G11B10_FLOAT ? 6 : 8, kAOHdrUavSlot);
            workCmd->SetComputeRoot32BitConstants(4, 16, constants, 0);
            dispatch("AO / Upsample + HDR composite", aoCompositeComputePSO_.Get(), width_, height_);
            // State transitions order all writes before subsequent graphics reads.
            if (asyncAO)
            {
                // Release the written HDR resource before handing it to graphics.
                change(hdrScene_.Get(), uav, common);
                submit(aoQueue_.Get(), workCmd);
                const UINT64 aoReady = ++aoFenceValue_;
                CHECK(aoQueue_->Signal(aoFence_.Get(), aoReady));
                CHECK(queue_->Wait(aoFence_.Get(), aoReady));
                // A separate list avoids resubmitting an in-flight command list.
                // Swap back after the final graphics submission below.
                cmd_.Swap(f.aoPostCmd);
                CHECK(cmd_->Reset(f.alloc.Get(), nullptr));
                cmd_->SetDescriptorHeaps(1, heaps);
                cmd_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                D3D12_RESOURCE_BARRIER acquire[] = {
                    Transition(hdrScene_.Get(), common, rt), Transition(aoRaw_.Get(), cs, ps),
                    Transition(aoLinear_.Get(), cs, ps), Transition(aoFiltered_.Get(), cs, ps),
                    Transition(depth_.Get(), depthReadState, D3D12_RESOURCE_STATE_DEPTH_WRITE)};
                cmd_->ResourceBarrier(5, acquire);
            }
            else
            {
                change(hdrScene_.Get(), uav, rt);
                change(aoRaw_.Get(), cs, ps);
                change(aoLinear_.Get(), cs, ps);
            }
        }
        else
        {
            cmd_->SetGraphicsRootSignature(aoRoot_.Get());
            cmd_->RSSetViewports(1, &avp);
            cmd_->RSSetScissorRects(1, &asc);
            cmd_->SetGraphicsRoot32BitConstants(4, 16, constants, 0);
            auto aoBind = [&](UINT root, UINT slot)
            {
                auto gpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
                gpu.ptr += UINT64(slot) * srvInc_;
                cmd_->SetGraphicsRootDescriptorTable(root, gpu);
            };
            aoBind(0, kDepthSlot);
            auto aoPass = [&](const char* name, ID3D12Resource* target, UINT slot, ID3D12PipelineState* pso)
            {
                GpuEvent event(cmd_.Get(), name, kAOEvent);
                auto b = Transition(target, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET);
                cmd_->ResourceBarrier(1, &b);
                auto ar = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
                ar.ptr += SIZE_T(kFrames * 2 + 1 + slot) * rtvInc_;
                cmd_->OMSetRenderTargets(1, &ar, FALSE, nullptr);
                cmd_->SetPipelineState(pso);
                cmd_->DrawInstanced(3, 1, 0, 0);
                cmd_->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
                b = Transition(target, D3D12_RESOURCE_STATE_RENDER_TARGET,
                               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                cmd_->ResourceBarrier(1, &b);
            };
            aoPass("AO / Depth preparation (PS)", aoLinear_.Get(), 0, aoDepthPSO_.Get());
            aoBind(1, kAOLinearSlot);
            const UINT hw = (width_ + 1) / 2, hh = (height_ + 1) / 2;
            const UINT paw = (hw + 3) & ~3u, pah = (hh + 3) & ~3u;
            const D3D12_VIEWPORT pav = {0, 0, float(paw), float(pah), 0, 1};
            const D3D12_RECT pas = {0, 0, LONG(paw), LONG(pah)};
            const D3D12_VIEWPORT hav = {0, 0, float(hw), float(hh), 0, 1};
            const D3D12_RECT has = {0, 0, LONG(hw), LONG(hh)};
            cmd_->RSSetViewports(1, &pav);
            cmd_->RSSetScissorRects(1, &pas);
            aoPass("AO / Solid angle (PS)", aoRaw_.Get(), 1, aoPSO_.Get());
            aoBind(2, kAORawSlot);
            aoBind(3, kAORawSlot);
            // Keep the raw atlas intact for its diagnostic view; otherwise ping-pong.
            if (solidAngle_.debugMode != 2 && solidAngle_.computeDenoiser && aoComputeSupported_)
            {
                // Dispatch on the existing direct queue. No asynchronous queue or extra fences.
                cmd_->SetComputeRootSignature(aoComputeRoot_.Get());
                cmd_->SetPipelineState(aoComputePSO_.Get());
                auto computeBind = [&](UINT root, UINT slot)
                {
                    auto gpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
                    gpu.ptr += UINT64(slot) * srvInc_;
                    cmd_->SetComputeRootDescriptorTable(root, gpu);
                };
                auto change =
                    [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
                {
                    auto b = Transition(resource, before, after);
                    cmd_->ResourceBarrier(1, &b);
                };
                const auto ps = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                const auto cs = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                const auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                change(aoLinear_.Get(), ps, cs);
                change(aoRaw_.Get(), ps, cs);
                change(aoFiltered_.Get(), ps, uav);
                computeBind(0, kAOLinearSlot);
                computeBind(1, kAORawSlot);
                computeBind(2, kAORawSlot); // Both SRVs point at the input, never the active UAV.
                computeBind(3, kAOFilteredUavSlot);
                cmd_->SetComputeRoot32BitConstants(4, 16, constants, 0);
                {
                    GpuEvent event(cmd_.Get(), "AO / Horizontal compute filter", kAOEvent);
                    cmd_->Dispatch((hw + 7) / 8, (hh + 7) / 8, 1);
                }
                // Transitions synchronize horizontal writes before vertical reads.
                change(aoFiltered_.Get(), uav, cs);
                change(aoRaw_.Get(), cs, uav);
                computeBind(1, kAOFilteredSlot);
                computeBind(2, kAOFilteredSlot);
                computeBind(3, kAORawUavSlot);
                const float vertical = 1.0f;
                cmd_->SetComputeRoot32BitConstants(4, 1, &vertical, 14); // saPad.x
                {
                    GpuEvent event(cmd_.Get(), "AO / Vertical compute filter", kAOEvent);
                    cmd_->Dispatch((hw + 7) / 8, (hh + 7) / 8, 1);
                }
                change(aoRaw_.Get(), uav, ps);
                change(aoFiltered_.Get(), cs, ps);
                change(aoLinear_.Get(), cs, ps);
                // Restore graphics PSO inputs explicitly before composite.
                cmd_->SetGraphicsRootSignature(aoRoot_.Get());
                cmd_->SetGraphicsRoot32BitConstants(4, 16, constants, 0);
                aoBind(0, kDepthSlot);
                aoBind(1, kAOLinearSlot);
                aoBind(2, kAORawSlot);
                aoBind(3, kAORawSlot);
            }
            else if (solidAngle_.debugMode != 2)
            {
                cmd_->RSSetViewports(1, &hav);
                cmd_->RSSetScissorRects(1, &has);
                aoPass("AO / Horizontal filter (PS)", aoFiltered_.Get(), 2, aoFilterPSO_.Get());
                // Neither SRV table may point at the active raw RTV during the vertical pass.
                aoBind(2, kAOFilteredSlot);
                aoBind(3, kAOFilteredSlot);
                aoPass("AO / Vertical filter (PS)", aoRaw_.Get(), 1, aoVerticalPSO_.Get());
                // Raw storage now contains filtered AO in ordinary screen order.
                aoBind(2, kAORawSlot);
                aoBind(3, kAORawSlot);
            }
            cmd_->RSSetViewports(1, &vp);
            cmd_->RSSetScissorRects(1, &sc);
            cmd_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            {
                GpuEvent event(cmd_.Get(), "AO / Upsample + composite (PS)", kAOEvent);
                cmd_->SetPipelineState((solidAngle_.debugMode != 0) ? aoDebugPSO_.Get()
                                                                    : aoCompositePSO_.Get());
                cmd_->DrawInstanced(3, 1, 0, 0);
            }
            cmd_->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
        } // mixed graphics/compute fallback
        cmd_->RSSetViewports(1, &vp);
        cmd_->RSSetScissorRects(1, &sc);
        if (!asyncAO)
        {
            barrier = Transition(depth_.Get(), depthReadState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            cmd_->ResourceBarrier(1, &barrier);
        }
        // Restore forward bindings for sky and alpha blending.
        cmd_->SetGraphicsRootSignature(rootSig_.Get());
        bindCommon();
        cmd_->SetGraphicsRootDescriptorTable(5, shadowGpu);
        cmd_->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    }
