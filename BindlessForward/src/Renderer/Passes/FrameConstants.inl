// Build camera, directional light and atmosphere constants.
// Included inside Renderer::Render; shares the frame-local variables.

    // Per-frame constants
    FrameConstants fc = {};
    const float aspect = float(width_) / float(height_);
    const XMMATRIX proj = XMMatrixPerspectiveFovLH(kCameraFov, aspect, kCameraNear, kCameraFar);
    XMStoreFloat4x4(&fc.viewProj, view * proj);
    fc.camPos = camPos;
    const float azimuth = XMConvertToRadians(directionalLight_.azimuthDegrees);
    const float elevation = XMConvertToRadians(directionalLight_.elevationDegrees);
    const float cosElevation = cosf(elevation);
    // gLightDir is the direction light rays travel; the shader negates it to
    // obtain the surface-to-light vector used by the BRDF.
    const XMVECTOR lightTravelDirection =
        XMVectorSet(-cosElevation * sinf(azimuth), -sinf(elevation), -cosElevation * cosf(azimuth), 0.0f);
    XMStoreFloat3(&fc.lightDir, XMVector3Normalize(lightTravelDirection));
    fc.lightIntensity = directionalLight_.intensity;
    fc.lightColor = directionalLight_.color;
    fc.ambient = 0.18f;
    fc.glassReflections = directionalLight_.glassReflections ? 1.0f : 0.0f;
    // Cheap artistic atmosphere: evaluate day/twilight palette once per frame.
    const auto& at = directionalLight_;
    const float sunY = -fc.lightDir.y;
    const float day = ClampFloat((sunY + 0.08f) / 0.35f, 0.0f, 1.0f);
    const float twilight = ClampFloat(1.0f - std::abs(sunY) / 0.22f, 0.0f, 1.0f);
    const float energy = at.skyIntensity * ClampFloat(fc.lightIntensity, 0.0f, 2.0f);
    auto palette = [&](XMFLOAT3 night, XMFLOAT3 daylight, XMFLOAT3 dusk)
    {
        XMFLOAT4 result{};
        XMStoreFloat4(&result, XMVectorScale(XMVectorAdd(XMVectorLerp(XMLoadFloat3(&night),
                                                                      XMLoadFloat3(&daylight), day),
                                                         XMVectorScale(XMLoadFloat3(&dusk), twilight)),
                                             energy));
        return result;
    };
    fc.skyZenith = palette({0.004f, 0.008f, 0.025f}, {0.09f, 0.24f, 0.52f}, {0.035f, 0.012f, 0.025f});
    fc.skyHorizon = palette({0.012f, 0.018f, 0.035f}, {0.48f, 0.61f, 0.76f}, {0.42f, 0.12f, 0.025f});
    fc.skyGround = palette({0.005f, 0.006f, 0.008f}, {0.10f, 0.095f, 0.085f}, {0.025f, 0.012f, 0.006f});
    const float sunVisibility = ClampFloat((sunY + 0.035f) / 0.07f, 0.0f, 1.0f);
    fc.skySun = {fc.lightColor.x * energy * sunVisibility, fc.lightColor.y * energy * sunVisibility,
                 fc.lightColor.z * energy * sunVisibility, 4.0f};
    fc.skyParams = {at.atmosphereEnabled ? 1.0f : 0.0f, at.skyDiffuse, at.skyReflections, at.sunGlow};
    fc.cloudParams = {at.cloudsEnabled && cloudSlot_ != 0 ? 1.f : 0.f,
                      at.cloudCoverage, at.cloudAltitude, at.cloudScale};
    fc.cloudShape = {at.cloudDensity, at.cloudSoftness, at.cloudErosion, at.cloudLighting};
    // Integrate wind rather than multiplying absolute time by the current speed.
    static ULONGLONG previousCloudTick = GetTickCount64();
    static double cloudDistance = 0.0;
    const ULONGLONG cloudTick = GetTickCount64();
    cloudDistance += std::min(0.1, double(cloudTick - previousCloudTick) * 0.001) * at.cloudWind;
    previousCloudTick = cloudTick;
    fc.cloudMotion = {float(cloudSlot_), float(std::fmod(cloudDistance / at.cloudScale, 1.0)),
                      float(std::fmod(cloudDistance * 0.37 / at.cloudScale, 1.0)), 0.f};
    const XMMATRIX invView = XMMatrixInverse(nullptr, view);
    const float tanHalfFov = tanf(kCameraFov * 0.5f);
    XMStoreFloat4(&fc.skyRight, XMVectorScale(invView.r[0], tanHalfFov * aspect));
    XMStoreFloat4(&fc.skyUp, XMVectorScale(invView.r[1], tanHalfFov));
    XMStoreFloat4(&fc.skyForward, invView.r[2]);
