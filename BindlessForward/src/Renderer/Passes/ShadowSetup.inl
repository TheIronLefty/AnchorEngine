// Compute cascade splits, coverage and cached shadow transforms.
// Included inside Renderer::Render; shares the frame-local variables.

    const auto& sh = shadowSettings_;
    const bool renderShadows = sh.enabled && sh.strength > 0.0f && fc.lightIntensity > 0.0f;
    std::vector<ShadowBounds> casterBounds;
    CascadeBounds cascadeBounds[kMaxCascades] = {};
    bool updateCascade[kMaxCascades] = {};
    ++shadowFrame_;
    shadowUpdates_ = shadowReuses_ = 0;
    shadowTriangles_ = 0;
    if (renderShadows)
    {
        EnsureShadowMaps();
        fc.shadowCascadeCount = shadowCascadeCount_;
        fc.shadowFilterMode = static_cast<uint32_t>(sh.filterMode);
        fc.shadowParams = {1.0f / float(shadowResolution_), sh.depthBias, sh.slopeBias, sh.strength};
        fc.shadowBiasOptions = {float(sh.biasMode), sh.biasPrecision * 1e-6f,
                                sh.planeSlopeLimit, sh.planeTowardLightOnly ? 1.0f : 0.0f};
        fc.shadowBlend = sh.cascadeBlend;
        fc.shadowFade = sh.distanceFade;

        // Fixed orientation in world space, stable sphere fit, texel-snapped XY.
        const XMVECTOR light = XMLoadFloat3(&fc.lightDir);
        const XMVECTOR up =
            fabsf(XMVectorGetY(light)) > 0.98f ? XMVectorSet(0, 0, 1, 0) : XMVectorSet(0, 1, 0, 0);
        const XMMATRIX lightView = XMMatrixLookToLH(XMVectorZero(), light, up);
        const XMMATRIX invView = XMMatrixInverse(nullptr, view);
        // A cache hit needs no per-draw CPU culling work. Build bounds only on the first miss.
        bool casterBoundsReady = false;
        auto prepareCasterBounds = [&]()
        {
            if (casterBoundsReady)
                return;
            casterBoundsReady = true;
            casterBounds.reserve(draws_.size());
            for (const Draw& d : draws_)
            {
                ShadowBounds b;
                XMStoreFloat3(&b.center, XMVector3TransformCoord(XMLoadFloat3(&d.sortCenter), lightView));
                b.extent = TransformExtents(d.boundsExtent, lightView);
                casterBounds.push_back(b);
            }
        };
        float splits[kMaxCascades] = {};
        float depthPerTexel[kMaxCascades] = {};
        const float tanHalf = tanf(kCameraFov * 0.5f);
        for (UINT c = 0; c < shadowCascadeCount_; ++c)
        {
            const float p = float(c + 1) / float(shadowCascadeCount_);
            const float uniform = kCameraNear + (sh.distance - kCameraNear) * p;
            const float logarithmic = kCameraNear * powf(sh.distance / kCameraNear, p);
            const float farZ = c + 1 == shadowCascadeCount_
                                   ? sh.distance
                                   : uniform + (logarithmic - uniform) * sh.splitLambda;
            splits[c] = farZ;
            const float prev = c ? splits[c - 1] : kCameraNear;
            const float prevPrev = c > 1 ? splits[c - 2] : kCameraNear;
            // Next cascade overlaps the previous split's blend region.
            const float nearZ = c ? prev - (prev - prevPrev) * sh.cascadeBlend : kCameraNear;
            const float mid = (nearZ + farZ) * 0.5f;
            const float halfZ = (farZ - nearZ) * 0.5f;
            const float halfY = farZ * tanHalf;
            const float halfX = halfY * aspect;
            // Conservative receiver sphere encloses the full slice, including blend overlap.
            const float receiverRadius = sqrtf(halfZ * halfZ + halfX * halfX + halfY * halfY);
            const XMVECTOR centerWorld = XMVector3TransformCoord(XMVectorSet(0, 0, mid, 1), invView);
            XMFLOAT3 center;
            XMStoreFloat3(&center, XMVector3TransformCoord(centerWorld, lightView));
            CachedCascade& cached = shadowCache_[c];
            const float cachedTexel = 2.0f * cached.radius / float(shadowResolution_);
            // Four texels reserve the 6x6 PCF footprint and numerical safety.
            const float usable = cached.radius - 4.0f * cachedTexel;
            const bool covered = cached.valid && fabsf(center.x - cached.x) + receiverRadius <= usable &&
                                 fabsf(center.y - cached.y) + receiverRadius <= usable &&
                                 center.z - receiverRadius >= cached.minZ &&
                                 center.z + receiverRadius <= cached.maxZ;
            const bool expired =
                sh.cacheMaxAge > 0 && shadowFrame_ - cached.lastUpdate >= static_cast<UINT64>(sh.cacheMaxAge);
            if (sh.cacheEnabled && covered && !expired)
            {
                // Depth, projection and receiver bias scale must all refer to the SAME render.
                fc.shadowMatrices[c] = cached.matrix;
                depthPerTexel[c] = cached.depthPerTexel;
                ++shadowReuses_;
                continue;
            }
            updateCascade[c] = true;
            ++shadowUpdates_;
            prepareCasterBounds();
            float radius = receiverRadius * (1.0f + (sh.cacheEnabled ? sh.cachePadding : 0.0f));
            // Reserve four PCF texels plus half a texel for center snapping.
            radius *= float(shadowResolution_) / float(shadowResolution_ - 10);
            radius = ceilf(radius * 16.0f) / 16.0f;
            const float texel = 2.0f * radius / float(shadowResolution_);
            CascadeBounds& b = cascadeBounds[c];
            b.x = roundf(center.x / texel) * texel;
            b.y = roundf(center.y / texel) * texel;
            b.radius = radius;
            b.minZ = center.z - radius;
            b.maxZ = center.z + radius;
            // Include upstream casters outside the camera frustum if their light-space
            // XY bounds overlap this cascade. Geometry behind every receiver cannot cast.
            for (size_t i = 0; i < draws_.size(); ++i)
            {
                if (draws_[i].transparent)
                    continue;
                const auto& cb = casterBounds[i];
                if (OverlapsXY(cb, b) && cb.center.z - cb.extent.z <= b.maxZ)
                    b.minZ = std::min(b.minZ, cb.center.z - cb.extent.z);
            }
            b.minZ -= 1.0f;
            b.maxZ += 1.0f;
            const float span = b.maxZ - b.minZ;
            const XMMATRIX shadowView = lightView * XMMatrixTranslation(-b.x, -b.y, -b.minZ);
            const XMMATRIX shadowProj = XMMatrixOrthographicLH(2.0f * radius, 2.0f * radius, 0.0f, span);
            XMStoreFloat4x4(&fc.shadowMatrices[c], shadowView * shadowProj);
            depthPerTexel[c] = texel / span;
            cached.valid = true;
            cached.matrix = fc.shadowMatrices[c];
            cached.x = b.x;
            cached.y = b.y;
            cached.radius = b.radius;
            cached.minZ = b.minZ;
            cached.maxZ = b.maxZ;
            cached.depthPerTexel = depthPerTexel[c];
            cached.lastUpdate = shadowFrame_;
        }
        fc.shadowSplits = {splits[0], splits[1], splits[2], splits[3]};
        fc.shadowDepthPerTexel = {depthPerTexel[0], depthPerTexel[1], depthPerTexel[2], depthPerTexel[3]};
    }
    std::memcpy(f.cbPtr, &fc, sizeof(fc));
