// Wait for indirect AO when necessary, then shade opaque and masked materials.
// Included inside Renderer::Render; shares the frame-local variables.

    if (indirectAO)
    {
        if (prepassAsync)
        {
            // Submit shadows BEFORE the GPU-side wait; no additional cross-queue fence.
            submitList(queue_.Get(), cmd_.Get());
            CHECK(queue_->Wait(aoFence_.Get(), earlyAOReady));
            cmd_.Swap(f.aoPostCmd);
            CHECK(cmd_->Reset(f.alloc.Get(), nullptr));
            cmd_->SetDescriptorHeaps(1, heaps);
            cmd_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        }
        const auto cs = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto ps = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        D3D12_RESOURCE_BARRIER acquire[] = {Transition(aoLinear_.Get(), cs, ps),
                                            Transition(activeRaw, cs, ps),
                                            Transition(activeFiltered, cs, ps)};
        cmd_->ResourceBarrier(3, acquire);
    }
    cmd_->SetGraphicsRootSignature(indirectAO ? indirectRootSig_.Get() : rootSig_.Get());
    cmd_->SetPipelineState(indirectAO ? (bentAO ? psoIndirectBent_.Get() : psoIndirectScalar_.Get())
                                      : (prepassAO ? psoOpaqueEqual_.Get() : pso_.Get()));
    bindCommon();
    auto shadowGpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
    shadowGpu.ptr += UINT64(kShadowSlot) * srvInc_;
    cmd_->SetGraphicsRootDescriptorTable(5, shadowGpu);
    if (indirectAO)
    {
        auto bind = [&](UINT root, UINT slot)
        {
            auto gpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
            gpu.ptr += UINT64(slot) * srvInc_;
            cmd_->SetGraphicsRootDescriptorTable(root, gpu);
        };
        bind(6, kAOLinearSlot);
        if (bentAO)
            bind(8, kAOBentRawSlot);
        else
            bind(7, kAORawSlot);
        cmd_->SetGraphicsRoot32BitConstants(9, 16, constants, 0);
    }

    D3D12_VIEWPORT vp = {0, 0, float(width_), float(height_), 0.0f, 1.0f};
    D3D12_RECT sc = {0, 0, (LONG)width_, (LONG)height_};
    cmd_->RSSetViewports(1, &vp);
    cmd_->RSSetScissorRects(1, &sc);

    D3D12_RESOURCE_BARRIER toRT = Transition(hdrScene_.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                             D3D12_RESOURCE_STATE_RENDER_TARGET);
    cmd_->ResourceBarrier(1, &toRT);

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += SIZE_T(kFrames * 2) * rtvInc_;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsvHeap_->GetCPUDescriptorHandleForHeapStart();
    cmd_->OMSetRenderTargets(1, &rtv, FALSE, prepassAO ? &readOnlyDsv : &dsv);
    const float clear[4] = {0.04f, 0.06f, 0.09f, 1.0f};
    cmd_->ClearRenderTargetView(rtv, clear, 0, nullptr);
    if (!prepassAO)
        cmd_->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

    // OPAQUE and MASK first: normal depth writes preserve early-Z and MASK uses clip().
    {
        GpuEvent event(cmd_.Get(), indirectAO ? "Opaque / indirect AO lighting" : "Opaque + alpha mask",
                       kGraphicsEvent);
        if (prepassAO)
        {
            for (const auto& item : visibleOpaque)
                drawOne(*item.second, 0);
        }
        else
        {
            for (const Draw& d : draws_)
                if (!d.transparent)
                    drawOne(d, 0);
        }
    }
