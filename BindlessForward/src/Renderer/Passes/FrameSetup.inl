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
