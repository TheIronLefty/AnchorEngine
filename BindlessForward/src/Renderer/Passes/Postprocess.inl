// Render atmosphere, transparency, ACES and ImGui.
// Included inside Renderer::Render; shares the frame-local variables.

    // Fill only uncovered pixels before transparent blending. No depth writes.
    if (!indirectDebug && directionalLight_.atmosphereEnabled &&
        !(solidAngle_.enabled && (solidAngle_.debugMode != 0)))
    {
        GpuEvent event(cmd_.Get(), "Atmosphere", kGraphicsEvent);
        cmd_->SetPipelineState(psoSky_.Get());
        cmd_->DrawInstanced(3, 1, 0, 0);
    }

    // BLEND last, sorted back-to-front in view space. Depth testing remains on,
    // while psoBlend_ disables depth writes so farther transparent layers remain visible.
    std::vector<std::pair<float, const Draw*>> transparent;
    transparent.reserve(draws_.size());
    for (const Draw& d : draws_)
    {
        if (d.transparent)
        {
            const XMVECTOR viewCenter = XMVector3TransformCoord(XMLoadFloat3(&d.sortCenter), view);
            XMFLOAT3 v;
            XMStoreFloat3(&v, viewCenter);
            transparent.emplace_back(v.z, &d);
        }
    }
    if (!indirectDebug && !transparent.empty() && !(solidAngle_.enabled && (solidAngle_.debugMode != 0)))
    {
        GpuEvent event(cmd_.Get(), "Transparent materials", kGraphicsEvent);
        std::stable_sort(transparent.begin(), transparent.end(),
                         [](const auto& a, const auto& b) { return a.first > b.first; });
        cmd_->SetPipelineState(psoBlend_.Get());
        for (const auto& item : transparent)
            drawOne(*item.second, 0);
    }

    // Editor-only inverted hull, after AO and before tonemapping.
    if (!editorSelection_.empty() && !indirectDebug &&
        !(solidAngle_.enabled && solidAngle_.debugMode != 0))
    {
        GpuEvent event(cmd_.Get(), "Editor / Selection outline", kGraphicsEvent);
        cmd_->SetGraphicsRootSignature(rootSig_.Get());
        bindCommon();
        cmd_->SetGraphicsRootDescriptorTable(5, shadowGpu);
        cmd_->SetPipelineState(psoOutline_.Get());
        const float extrusion = 4.0f * tanHalfFov / float(height_);
        UINT extrusionBits;
        std::memcpy(&extrusionBits, &extrusion, sizeof(extrusionBits));
        for (size_t index : editorSelection_)
            if (index < draws_.size() && !draws_[index].transparent)
                drawOne(draws_[index], extrusionBits);
    }

    // Resolve scene-linear HDR after transparent blending. The sRGB RTV encodes once.
    {
        GpuEvent event(cmd_.Get(), "ACES / Tonemap", kPostEvent);
        D3D12_RESOURCE_BARRIER postBarriers[] = {
            Transition(hdrScene_.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            Transition(backBuffers_[bb].Get(), D3D12_RESOURCE_STATE_PRESENT,
                       D3D12_RESOURCE_STATE_RENDER_TARGET)};
        cmd_->ResourceBarrier(2, postBarriers);
        rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += SIZE_T(bb) * rtvInc_;
        cmd_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cmd_->SetGraphicsRootSignature(tonemapRoot_.Get());
        cmd_->SetPipelineState(tonemapPSO_.Get());
        auto hdrGpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
        hdrGpu.ptr += UINT64(kHdrSlot) * srvInc_;
        cmd_->SetGraphicsRootDescriptorTable(0, hdrGpu);
        const bool aoDebug = indirectDebug || (solidAngle_.enabled && (solidAngle_.debugMode != 0));
        const float postConstants[] = {float(acesEnabled_ && !aoDebug), aoDebug ? 0.0f : exposureEV_};
        cmd_->SetGraphicsRoot32BitConstants(1, 2, postConstants, 0);
        cmd_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmd_->DrawInstanced(3, 1, 0, 0);

    } // tonemap marker

    // UI pass: drawn on top, into the UNORM view of the same back buffer, no depth.
    if (imguiReady_ && uiBegun_)
    {
        GpuEvent event(cmd_.Get(), "ImGui", kPostEvent);
        ImGui::Render();
        D3D12_CPU_DESCRIPTOR_HANDLE uiRtv = rtv;
        uiRtv.ptr += SIZE_T(kFrames) * rtvInc_;
        cmd_->OMSetRenderTargets(1, &uiRtv, FALSE, nullptr);
        ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), cmd_.Get()); // srvHeap_ is still the bound heap
        uiBegun_ = false;
    }
