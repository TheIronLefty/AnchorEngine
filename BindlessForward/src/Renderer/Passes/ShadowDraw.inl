// Record only shadow cascades selected for update.
// Included inside Renderer::Render; shares the frame-local variables.

    if (shadowUpdates_ != 0)
    {
        GpuEvent event(cmd_.Get(), "Shadow maps", kGraphicsEvent);
        auto toDepth = Transition(shadowMap_.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_DEPTH_WRITE);
        cmd_->ResourceBarrier(1, &toDepth);
        cmd_->SetGraphicsRootSignature(shadowRootSig_.Get());
        bindCommon();
        D3D12_VIEWPORT shadowVP = {0, 0, float(shadowResolution_), float(shadowResolution_), 0.0f, 1.0f};
        D3D12_RECT shadowSC = {0, 0, LONG(shadowResolution_), LONG(shadowResolution_)};
        cmd_->RSSetViewports(1, &shadowVP);
        cmd_->RSSetScissorRects(1, &shadowSC);
        for (UINT c = 0; c < shadowCascadeCount_; ++c)
        {
            if (!updateCascade[c])
                continue; // never clear a cached slice
            const char* names[] = {"Cascade 0", "Cascade 1", "Cascade 2", "Cascade 3"};
            GpuEvent event(cmd_.Get(), names[c], kGraphicsEvent);
            auto dsv = ShadowDsv(c);
            cmd_->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
            cmd_->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            // Opaque first, then alpha-mask; skip BLEND (no binary glass shadows).
            for (int mask = 0; mask < 2; ++mask)
            {
                auto* shadowPSO = mask ? psoShadowMask_.Get() : psoShadow_.Get();
                if (sh.biasMode == 2)
                    shadowPSO = psoShadowCasterBias_[sh.casterBiasPreset][sh.filterMode][mask].Get();
                cmd_->SetPipelineState(shadowPSO);
                for (size_t i = 0; i < draws_.size(); ++i)
                {
                    const Draw& d = draws_[i];
                    const auto& cb = casterBounds[i];
                    const auto& b = cascadeBounds[c];
                    if (d.transparent || d.masked != (mask != 0) || !OverlapsXY(cb, b) ||
                        cb.center.z - cb.extent.z > b.maxZ || cb.center.z + cb.extent.z < b.minZ)
                        continue;
                    drawOne(d, c);
                    shadowTriangles_ += d.indexCount / 3u;
                }
            }
        }
        cmd_->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
        auto toRead = Transition(shadowMap_.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cmd_->ResourceBarrier(1, &toRead);
    }
