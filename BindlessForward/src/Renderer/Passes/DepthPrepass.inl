// Camera depth prepass, early AO dispatch and async queue handoff.
// Included inside Renderer::Render; shares the frame-local variables.

    if (prepassAO)
    {

        // Conservative camera frustum culling from world AABBs (D3D clip z in [0,w]).
        const XMMATRIX vpMatrix = view * proj;
        XMFLOAT4X4 m;
        XMStoreFloat4x4(&m, vpMatrix);
        const auto col = [&](int c) { return XMVectorSet(m.m[0][c], m.m[1][c], m.m[2][c], m.m[3][c]); };
        const XMVECTOR x = col(0), y = col(1), z = col(2), w = col(3);
        const XMVECTOR planes[] = {
            XMVectorAdd(w, x),     XMVectorSubtract(w, x), XMVectorAdd(w, y), XMVectorSubtract(w, y), z,
            XMVectorSubtract(w, z)};
        visibleOpaque.reserve(draws_.size());
        const XMVECTOR viewZ =
            XMVectorSet(XMVectorGetZ(view.r[0]), XMVectorGetZ(view.r[1]), XMVectorGetZ(view.r[2]), 0);
        for (const Draw& d : draws_)
        {
            if (d.transparent)
                continue;
            const XMVECTOR center = XMVectorSetW(XMLoadFloat3(&d.sortCenter), 1.0f);
            const XMVECTOR extent = XMLoadFloat3(&d.boundsExtent);
            bool outside = false;
            for (const XMVECTOR plane : planes)
            {
                const float dist = XMVectorGetX(XMVector4Dot(plane, center));
                const float radius = XMVectorGetX(XMVector3Dot(XMVectorAbs(plane), extent));
                // Small conservative tolerance for bounds touching a clip plane.
                if (dist + radius < -1e-4f * (1.0f + fabsf(dist) + radius))
                {
                    outside = true;
                    break;
                }
            }
            if (outside)
                continue;
            const float nearZ = XMVectorGetZ(XMVector3TransformCoord(center, view)) -
                                XMVectorGetX(XMVector3Dot(XMVectorAbs(viewZ), extent));
            visibleOpaque.emplace_back(nearZ, &d);
        }
        std::stable_sort(visibleOpaque.begin(), visibleOpaque.end(),
                         [](const auto& a, const auto& b) { return a.first < b.first; });
        {
            GpuEvent event(cmd_.Get(), "Camera depth prepass", kGraphicsEvent);
            const D3D12_VIEWPORT depthVP = {0, 0, float(width_), float(height_), 0, 1};
            const D3D12_RECT depthSC = {0, 0, LONG(width_), LONG(height_)};
            auto writeDsv = dsvHeap_->GetCPUDescriptorHandleForHeapStart();
            cmd_->RSSetViewports(1, &depthVP);
            cmd_->RSSetScissorRects(1, &depthSC);
            cmd_->OMSetRenderTargets(0, nullptr, FALSE, &writeDsv);
            cmd_->ClearDepthStencilView(writeDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            cmd_->SetGraphicsRootSignature(shadowRootSig_.Get());
            bindCommon();
            for (int mask = 0; mask < 2; ++mask)
            {
                GpuEvent phase(cmd_.Get(), mask ? "Depth / Alpha mask" : "Depth / Position only",
                               kGraphicsEvent);
                cmd_->SetPipelineState(mask ? psoDepthMaskPrepass_.Get() : psoDepthPrepass_.Get());
                for (const auto& item : visibleOpaque)
                    if (item.second->masked == (mask != 0))
                        drawOne(*item.second, 0);
            }
            cmd_->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
        }
        const auto ps = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        const auto cs = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        D3D12_RESOURCE_BARRIER release[] = {
            Transition(depth_.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, combinedDepthRead),
            Transition(aoLinear_.Get(), ps, cs), Transition(activeRaw, ps, cs),
            Transition(activeFiltered, ps, cs)};
        cmd_->ResourceBarrier(4, release);
        ID3D12GraphicsCommandList* workCmd = cmd_.Get();
        if (prepassAsync)
        {
            submitList(queue_.Get(), cmd_.Get());
            const UINT64 depthReady = ++fenceValue_;
            CHECK(queue_->Signal(fence_.Get(), depthReady));
            CHECK(aoQueue_->Wait(fence_.Get(), depthReady));
            CHECK(f.aoAlloc->Reset());
            CHECK(f.aoPrepareCmd->Reset(f.aoAlloc.Get(), nullptr));
            workCmd = f.aoPrepareCmd.Get();
        }
        workCmd->SetDescriptorHeaps(1, heaps);
        const UINT aw = (width_ + 3) & ~3u, ah = (height_ + 3) & ~3u;
        const auto aoRest = cs;
        const UINT hw = (width_ + 1) / 2, hh = (height_ + 1) / 2;
        const UINT paw = (hw + 3) & ~3u, pah = (hh + 3) & ~3u;
        auto change = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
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
        if (bentAO)
        {
            change(activeRaw, aoRest, uav);
            bind(0, kAOLinearSlot);
            bind(10, kAOBentRawUavSlot); // u4
            dispatch("AO / Solid angle + bent moment", aoBentAnglePSO_.Get(), paw, pah);
            change(activeRaw, uav, cs);
            change(activeFiltered, aoRest, uav);
            bind(9, kAOBentRawSlot); // t4
            bind(10, kAOBentFilteredUavSlot);
            dispatch("AO / Horizontal bent filter", aoBentFilterPSO_.Get(), hw, hh);
            change(activeFiltered, uav, cs);
            change(activeRaw, cs, uav);
            bind(9, kAOBentFilteredSlot);
            bind(10, kAOBentRawUavSlot);
            const float vertical = 1.0f;
            workCmd->SetComputeRoot32BitConstants(4, 1, &vertical, 14);
            dispatch("AO / Vertical bent filter", aoBentFilterPSO_.Get(), hw, hh);
            change(activeRaw, uav, cs);
        }
        else
        {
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
            }
        }
        if (prepassAsync)
        {
            submitList(aoQueue_.Get(), workCmd);
            earlyAOReady = ++aoFenceValue_;
            CHECK(aoQueue_->Signal(aoFence_.Get(), earlyAOReady));
            // Shadow rendering overlaps AO; opaque lighting consumes the result.
            cmd_.Swap(f.aoSkyCmd);
            CHECK(cmd_->Reset(f.alloc.Get(), nullptr));
            cmd_->SetDescriptorHeaps(1, heaps);
            cmd_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        }
    }
