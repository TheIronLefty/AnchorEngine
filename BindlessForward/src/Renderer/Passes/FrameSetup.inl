// Reset the direct command list, bind geometry and select AO modes.
// Included inside Renderer::Render; shares the frame-local variables.

    CHECK(f.alloc->Reset());
    CHECK(cmd_->Reset(f.alloc.Get(), pso_.Get()));

    ID3D12DescriptorHeap* heaps[] = {srvHeap_.Get()};
    cmd_->SetDescriptorHeaps(1, heaps);
    // Bind common geometry/material resources for either root signature.
    auto bindCommon = [&]()
    {
        cmd_->SetGraphicsRootConstantBufferView(1, f.cb->GetGPUVirtualAddress());
        cmd_->SetGraphicsRootShaderResourceView(2, materialBuf_->GetGPUVirtualAddress());
        auto gpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
        cmd_->SetGraphicsRootDescriptorTable(3, gpu);
        gpu.ptr += UINT64(kMaxTextures) * srvInc_;
        cmd_->SetGraphicsRootDescriptorTable(4, gpu);
    };
    auto drawOne = [&](const Draw& d, UINT cascade)
    {
        const UINT ids[4] = {d.vb, d.vertexByteOffset, d.material, cascade};
        cmd_->SetGraphicsRoot32BitConstants(0, 16, &d.world, 0);
        cmd_->SetGraphicsRoot32BitConstants(0, 4, ids, 16);
        cmd_->IASetIndexBuffer(&d.ibv);
        cmd_->DrawIndexedInstanced(d.indexCount, 1, 0, 0, 0);
    };
    cmd_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    // Only refresh when the captured radiance changes materially. Rotation and
    // material edits never invalidate this world-space environment.
    if (fc.skyParams.x > .5f && fc.cloudParams.x > .5f && fc.cloudParams.y > 0.f)
    {
        const float key[] = {fc.lightDir.x, fc.lightDir.y, fc.lightDir.z,
            fc.skyZenith.x, fc.skyZenith.y, fc.skyZenith.z,
            fc.skyHorizon.x, fc.skyHorizon.y, fc.skyHorizon.z,
            fc.skyGround.x, fc.skyGround.y, fc.skyGround.z,
            fc.skySun.x, fc.skySun.y, fc.skySun.z, fc.skyParams.w,
            fc.cloudParams.x, fc.cloudParams.y, fc.cloudParams.z, fc.cloudParams.w,
            fc.cloudShape.x, fc.cloudShape.y, fc.cloudShape.z, fc.cloudShape.w, fc.cloudMotion.x};
        const float cameraDistance = XMVectorGetX(XMVector3Length(
            XMLoadFloat3(&camPos) - XMLoadFloat3(&environmentCamera_)));
        auto wrapDelta = [](float a, float b) { float d = std::abs(a-b); return std::min(d,1.f-d); };
        const bool changed = !environmentValid_ || std::memcmp(key,environmentKey_,sizeof(key)) != 0 ||
            cameraDistance > std::max(10.f,fc.cloudParams.w*.01f) ||
            (camPos.y >= fc.cloudParams.z) != (environmentCamera_.y >= fc.cloudParams.z) ||
            wrapDelta(fc.cloudMotion.y,environmentWind_.x) > .015f ||
            wrapDelta(fc.cloudMotion.z,environmentWind_.y) > .015f;
        if (changed)
        {
            GpuEvent event(cmd_.Get(), "Environment / Cached clouds", kGraphicsEvent);
            auto barrier = Transition(environment_.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET);
            cmd_->ResourceBarrier(1,&barrier);
            cmd_->SetGraphicsRootSignature(shadowRootSig_.Get());
            bindCommon();
            cmd_->SetPipelineState(psoEnvironment_.Get());
            auto target = environmentRtvs_->GetCPUDescriptorHandleForHeapStart();
            for (UINT mip=0; mip<kEnvironmentMips; ++mip)
            {
                const bool msaa = mip == 0 && environmentSamples_ > 1;
                auto drawTarget = target;
                if (msaa)
                {
                    auto b = Transition(environmentMSAA_.Get(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE,
                        D3D12_RESOURCE_STATE_RENDER_TARGET);
                    cmd_->ResourceBarrier(1, &b);
                    drawTarget = environmentMSAARtvs_->GetCPUDescriptorHandleForHeapStart();
                    cmd_->SetPipelineState(environmentMSAAPso_[environmentSamples_].Get());
                }
                UINT size = environmentSize_ >> mip;
                D3D12_VIEWPORT ev = {0,0,float(size),float(size),0,1};
                D3D12_RECT rect = {0,0,LONG(size),LONG(size)};
                cmd_->RSSetViewports(1,&ev);
                cmd_->RSSetScissorRects(1,&rect);
                for (UINT face=0; face<(environmentArray_ ? 1u : 6u); ++face)
                {
                    UINT ids[2] = {mip,face};
                    cmd_->SetGraphicsRoot32BitConstants(0,2,ids,18);
                    cmd_->OMSetRenderTargets(1,&drawTarget,FALSE,nullptr);
                    cmd_->DrawInstanced(3,environmentArray_ ? 6u : 1u,0,0);
                    target.ptr += rtvInc_;
                    drawTarget.ptr += rtvInc_;
                }
                if (msaa)
                {
                    auto b = Transition(environmentMSAA_.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
                    cmd_->ResourceBarrier(1, &b);
                    for (UINT face = 0; face < 6; ++face)
                    {
                        const UINT sub = face * kEnvironmentMips;
                        auto dest = Transition(environment_.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_RESOLVE_DEST);
                        dest.Transition.Subresource = sub;
                        cmd_->ResourceBarrier(1, &dest);
                        cmd_->ResolveSubresource(environment_.Get(), sub, environmentMSAA_.Get(), face,
                            DXGI_FORMAT_R16G16B16A16_FLOAT);
                        std::swap(dest.Transition.StateBefore, dest.Transition.StateAfter);
                        cmd_->ResourceBarrier(1, &dest);
                    }
                    cmd_->SetPipelineState(psoEnvironment_.Get());
                }
            }
            barrier = Transition(environment_.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,
                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cmd_->ResourceBarrier(1,&barrier);
            std::memcpy(environmentKey_,key,sizeof(key));
            environmentCamera_ = camPos;
            environmentWind_ = {fc.cloudMotion.y,fc.cloudMotion.z};
            environmentValid_ = true;
        }
    }
    else environmentValid_ = false;
    const int indirectMode = std::max(0, std::min(6, solidAngle_.indirectAOMode));
    const bool wantsBent = indirectMode == 3 || indirectMode == 4 || indirectMode == 5;
    const bool prepassCapable = solidAngle_.depthPrepass && solidAngle_.enabled && solidAngle_.fullCompute &&
                                solidAngle_.computeDenoiser && aoFullComputeSupported_;
    const bool indirectAO =
        prepassCapable && indirectMode != 0 && solidAngle_.debugMode == 0 && (!wantsBent || aoBentSupported_);
    const bool bentAO = indirectAO && wantsBent;
    const bool prepassAsync = prepassCapable && solidAngle_.asyncCompute && aoQueue_;
    const bool prepassAO = prepassAsync || indirectAO;
    const bool indirectDebug = indirectAO && (indirectMode == 5 || indirectMode == 6);
    auto* activeRaw = bentAO ? aoBentRaw_.Get() : aoRaw_.Get();
    auto* activeFiltered = bentAO ? aoBentFiltered_.Get() : aoFiltered_.Get();

    const auto combinedDepthRead =
        D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    auto readOnlyDsv = dsvHeap_->GetCPUDescriptorHandleForHeapStart();
    readOnlyDsv.ptr += SIZE_T(1 + kMaxCascades) * dsvInc_;
    UINT64 earlyAOReady = 0;
    std::vector<std::pair<float, const Draw*>> visibleOpaque;
    const float constants[16] = {float(width_),
                                 float(height_),
                                 tanHalfFov * aspect,
                                 tanHalfFov,
                                 kCameraNear,
                                 kCameraFar,
                                 ClampFloat(solidAngle_.radius, 0.05f, 10.0f),
                                 ClampFloat(solidAngle_.power, 0.1f, 4.0f),
                                 ClampFloat(solidAngle_.strength, 0.0f, 1.0f),
                                 ClampFloat(solidAngle_.fadeDistance, 1.0f, kCameraFar),
                                 float(std::max(0, std::min(2, solidAngle_.quality))),
                                 float(std::max(0, std::min(5, solidAngle_.filterRadius))),
                                 float(solidAngle_.distanceScale),
                                 indirectAO ? -float(indirectMode) : float(solidAngle_.debugMode),
                                 0.0f,
                                 float(solidAngle_.fastUpsampler)};
    auto submitList = [&](ID3D12CommandQueue* q, ID3D12GraphicsCommandList* list)
    {
        CHECK(list->Close());
        ID3D12CommandList* lists[] = {list};
        q->ExecuteCommandLists(1, lists);
    };
