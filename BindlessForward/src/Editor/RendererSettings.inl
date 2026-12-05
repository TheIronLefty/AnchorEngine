// Renderer settings and diagnostics UI.
// Included in the application-private namespace in main.cpp.

void DrawUI()
{
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(10, 10), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowBgAlpha(0.85f);
    if (ImGui::Begin("Renderer", nullptr,
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings))
    {
        const float fps = io.Framerate > 0.0f ? io.Framerate : 0.0f;
        ImGui::Text("%.1f FPS", fps);
        ImGui::Text("%.2f ms / frame", fps > 0.0f ? 1000.0f / fps : 0.0f);
        ImGui::PlotLines("##frametime", g_frameMs, IM_ARRAYSIZE(g_frameMs), g_frameOffset, nullptr, 0.0f,
                         FLT_MAX, ImVec2(240.0f * io.FontGlobalScale, 48.0f * io.FontGlobalScale));

        bool vsync = g_renderer.GetVSync();
        if (ImGui::Checkbox("VSync (F2)", &vsync))
            g_renderer.SetVSync(vsync);
        if (!vsync && !g_renderer.TearingSupported())
            ImGui::TextDisabled("Tearing unsupported - may stay capped");

        ImGui::Separator();
        if (ImGui::Button("Open glTF / GLB..."))
            g_openRequested = true;
        ImGui::SameLine();
        if (ImGui::Button("Demo scene"))
            g_demoRequested = true;

        ImGui::Text("Scene: %s", g_sceneName.c_str());
        ImGui::Text("%zu triangles, %zu draws", g_triangles, g_draws);

        ImGui::Checkbox("Glass-style alpha reflections", &g_directionalLight.glassReflections);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Approximate glass for all BLEND materials; disable for standard glTF alpha.");

        if (ImGui::CollapsingHeader("Directional Light", ImGuiTreeNodeFlags_DefaultOpen))
        {
            SunAngleSlider("Azimuth", &g_directionalLight.azimuthDegrees, -180.0f, 180.0f, "%.1f deg");
            SunAngleSlider("Elevation", &g_directionalLight.elevationDegrees, -90.0f, 90.0f, "%.1f deg");
            ImGui::SliderFloat("Intensity", &g_directionalLight.intensity, 0.0f, 20.0f, "%.2f");
            ImGui::ColorEdit3("Color (linear)", &g_directionalLight.color.x);
            if (ImGui::Button("Reset light"))
                g_directionalLight = DirectionalLightSettings{};
            if (ImGui::TreeNode("Atmosphere"))
            {
                ImGui::Checkbox("Enable atmosphere", &g_directionalLight.atmosphereEnabled);
                ImGui::SliderFloat("Sky intensity", &g_directionalLight.skyIntensity, 0.0f, 4.0f);
                ImGui::SliderFloat("Sky diffuse", &g_directionalLight.skyDiffuse, 0.0f, 2.0f);
                ImGui::SliderFloat("Sky reflections", &g_directionalLight.skyReflections, 0.0f, 2.0f);
                ImGui::SliderFloat("Sun glow", &g_directionalLight.sunGlow, 0.0f, 2.0f);
                if (ImGui::TreeNode("Environment Reflections"))
                {
                    auto& c = g_directionalLight;
                    if (ImGui::BeginCombo("Cubemap resolution", std::to_string(c.environmentResolution).c_str()))
                    {
                        for (int n : {64,128,256,512,1024})
                            if (ImGui::Selectable(std::to_string(n).c_str(), c.environmentResolution == n)) c.environmentResolution = n;
                        ImGui::EndCombo();
                    }
                    int actual = 1;
                    for (int n : {2,4,8})
                        if (n <= c.environmentMSAA && g_renderer.SupportsEnvironmentMSAA(n)) actual = n;
                    if (ImGui::BeginCombo("Hardware MSAA", actual == 1 ? "Off" : (std::to_string(actual)+"x").c_str()))
                    {
                        for (int n : {1,2,4,8})
                            if (g_renderer.SupportsEnvironmentMSAA(n) && ImGui::Selectable(n == 1 ? "Off" : (std::to_string(n)+"x").c_str(), actual == n)) c.environmentMSAA = n;
                        ImGui::EndCombo();
                    }
                    ImGui::TextDisabled("MSAA applies to mip 0; roughness mips remain single-sample.");
                    ImGui::TreePop();
                }
                if (ImGui::TreeNode("2.5D Clouds"))
                {
                    auto& c = g_directionalLight;
                    ImGui::Checkbox("Enable clouds", &c.cloudsEnabled);
                    ImGui::SliderFloat("Coverage", &c.cloudCoverage, 0.f, 1.f);
                    ImGui::SliderFloat("Altitude", &c.cloudAltitude, 200.f, 6000.f);
                    ImGui::SliderFloat("Pattern scale", &c.cloudScale, 1000.f, 50000.f);
                    ImGui::SliderFloat("Density", &c.cloudDensity, 0.f, 8.f);
                    ImGui::SliderFloat("Edge softness", &c.cloudSoftness, .01f, .5f);
                    ImGui::SliderFloat("Erosion", &c.cloudErosion, 0.f, .5f);
                    ImGui::SliderFloat("Lighting", &c.cloudLighting, 0.f, 4.f);
                    ImGui::SliderFloat("Wind speed", &c.cloudWind, 0.f, 100.f);
                    ImGui::TreePop();
                }
                ImGui::TreePop();
            }
            if (ImGui::TreeNodeEx("Shadows", ImGuiTreeNodeFlags_DefaultOpen))
            {
                ImGui::Checkbox("Cast shadows", &g_shadows.enabled);
                const int resolutions[] = {512, 1024, 2048, 4096};
                const char* resolutionNames[] = {"512", "1024", "2048", "4096"};
                int resolutionIndex = 0;
                for (int i = 0; i < 4; ++i)
                    if (g_shadows.resolution == resolutions[i])
                        resolutionIndex = i;
                if (ImGui::Combo("Resolution / cascade", &resolutionIndex, resolutionNames, 4))
                    g_shadows.resolution = resolutions[resolutionIndex];
                ImGui::SliderInt("Cascades", &g_shadows.cascadeCount, 1, 4);
                const char* filters[] = {"Point comparison", "Hardware PCF 2x2",
                                         "Hardware PCF 6x6 tent (9 taps)"};
                ImGui::Combo("Filtering", &g_shadows.filterMode, filters, 3);
                ImGui::SliderFloat("Shadow distance", &g_shadows.distance, 1.0f, 300.0f, "%.1f");
                ImGui::SliderFloat("Split lambda", &g_shadows.splitLambda, 0.0f, 1.0f, "%.2f");
                ImGui::SliderFloat("Cascade blend", &g_shadows.cascadeBlend, 0.0f, 0.30f, "%.2f");
                ImGui::SliderFloat("Distance fade", &g_shadows.distanceFade, 0.0f, 0.50f, "%.2f");
                const char* biasModes[] = {"Legacy receiver bias", "Receiver plane (per texel)",
                                           "Caster slope bias (hardware)"};
                ImGui::Combo("Bias method", &g_shadows.biasMode, biasModes, 3);
                if (g_shadows.biasMode != 2)
                {
                    ImGui::SliderFloat("Depth bias (texels)", &g_shadows.depthBias, 0.0f, 5.0f, "%.2f");
                    ImGui::SliderFloat("Slope bias (texels)", &g_shadows.slopeBias, 0.0f, 8.0f, "%.2f");
                    if (g_shadows.biasMode == 1)
                    {
                        ImGui::TextDisabled("Legacy bias is used only for degenerate receiver planes.");
                        ImGui::SliderFloat("Plane slope limit", &g_shadows.planeSlopeLimit, 1.0f, 32.0f, "%.1f");
                        ImGui::Checkbox("Plane correction toward light only", &g_shadows.planeTowardLightOnly);
                    }
                }
                if (g_shadows.biasMode != 0)
                    ImGui::SliderFloat("Precision epsilon (x1e-6)", &g_shadows.biasPrecision, 0.0f, 100.0f, "%.1f");
                if (g_shadows.biasMode == 2)
                {
                    const char* presets[] = {"Tight (0.5x bound)", "Conservative (1x bound)"};
                    ImGui::Combo("Caster bias preset", &g_shadows.casterBiasPreset, presets, 2);
                    ImGui::TextDisabled("Changing caster bias or filter refreshes cached cascades.");
                }
                ImGui::SliderFloat("Shadow strength", &g_shadows.strength, 0.0f, 1.0f, "%.2f");
                float mib = float(g_shadows.resolution) * float(g_shadows.resolution) *
                            float(g_shadows.cascadeCount) * 4.0f / (1024.0f * 1024.0f);
                ImGui::Text("Depth data: %.1f MiB (before overhead)", mib);
                if (ImGui::Button("Reset shadows"))
                    g_shadows = ShadowSettings{};
                ImGui::Separator();
                ImGui::Checkbox("Cache static cascades", &g_shadows.cacheEnabled);
                if (g_shadows.cacheEnabled)
                {
                    ImGui::SliderFloat("Cache padding", &g_shadows.cachePadding, 0.0f, 0.5f, "%.2f");
                    ImGui::SliderInt("Max cache age (frames)", &g_shadows.cacheMaxAge, 0, 600);
                    ImGui::TextDisabled("0 = refresh only on invalidation or coverage miss");
                }
                if (ImGui::Button("Refresh shadow cache"))
                    g_renderer.InvalidateShadowCache();
                ImGui::Text("Last frame: %u updated / %u reused", g_renderer.GetShadowUpdates(),
                            g_renderer.GetShadowReuses());
                ImGui::Text("Shadow triangles submitted: %.3f M",
                            double(g_renderer.GetShadowTriangles()) / 1000000.0);
                ImGui::TreePop();
            }
        }

        if (ImGui::CollapsingHeader("Solid Angle AO", ImGuiTreeNodeFlags_DefaultOpen))
        {
            ImGui::Checkbox("Enable AO", &g_solidAngle.enabled);
            ImGui::Combo("Sample quality", &g_solidAngle.quality, "Low (8)\0Medium (16)\0High (48)\0");
            ImGui::SliderFloat("AO radius", &g_solidAngle.radius, 0.05f, 5.0f, "%.2f");
            ImGui::Checkbox("Increase radius with distance", &g_solidAngle.distanceScale);
            ImGui::SliderFloat("AO power", &g_solidAngle.power, 0.1f, 4.0f, "%.2f");
            ImGui::SliderFloat("AO strength", &g_solidAngle.strength, 0.0f, 1.0f, "%.2f");
            ImGui::SliderFloat("AO fade distance", &g_solidAngle.fadeDistance, 1.0f, 200.0f, "%.1f");
            ImGui::SliderInt("Filter radius", &g_solidAngle.filterRadius, 0, 5);
            ImGui::Checkbox("Compute denoiser (8x8 tiles)", &g_solidAngle.computeDenoiser);
            ImGui::Checkbox("Fast AO upsampler", &g_solidAngle.fastUpsampler);
            ImGui::Checkbox("Full compute AO", &g_solidAngle.fullCompute);
            ImGui::Checkbox("Async compute AO (experimental)", &g_solidAngle.asyncCompute);
            ImGui::Checkbox("Depth prepass + async shadow/opaque overlap", &g_solidAngle.depthPrepass);
            ImGui::Combo(
                "AO lighting", &g_solidAngle.indirectAOMode,
                "Legacy HDR multiply\0Indirect diffuse (scalar)\0Diffuse + Frostbite specular\0Bent diffuse\0Bent diffuse + Frostbite\0Bent normals (debug)\0Specular visibility (debug)\0");
            const bool wantsBent = g_solidAngle.indirectAOMode >= 3 && g_solidAngle.indirectAOMode <= 5;
            const bool indirectActive = g_solidAngle.indirectAOMode != 0 && g_solidAngle.depthPrepass &&
                                        g_solidAngle.enabled && g_solidAngle.fullCompute &&
                                        g_solidAngle.computeDenoiser && g_renderer.SupportsFullComputeAO() &&
                                        g_solidAngle.debugMode == 0 &&
                                        (!wantsBent || g_renderer.SupportsBentAO());
            if (g_solidAngle.indirectAOMode != 0)
            {
                ImGui::TextColored(
                    indirectActive ? ImVec4(0.3f, 1.0f, 0.3f, 1.0f) : ImVec4(1.0f, 0.4f, 0.3f, 1.0f),
                    "Indirect AO: %s", indirectActive ? "ACTIVE" : "INACTIVE (legacy fallback)");
                ImGui::TextDisabled("Requires depth prepass + full compute; legacy diagnostics Off");
                if (wantsBent && !g_renderer.SupportsBentAO())
                    ImGui::TextDisabled("RGBA8 bent UAV unavailable");
                if (indirectActive)
                    ImGui::TextDisabled("HDR multiply bypassed; async optional");
            }
            const bool prepassActive =
                indirectActive ||
                (g_solidAngle.depthPrepass && g_solidAngle.enabled && g_solidAngle.fullCompute &&
                 g_solidAngle.computeDenoiser && g_solidAngle.asyncCompute &&
                 g_renderer.SupportsFullComputeAO() && g_renderer.SupportsAsyncAO());

            ImGui::TextColored(prepassActive ? ImVec4(0.3f, 1.0f, 0.3f, 1.0f)
                                             : ImVec4(1.0f, 0.4f, 0.3f, 1.0f),
                               prepassActive ? "Depth prepass: ACTIVE" : "Depth prepass: INACTIVE");
            if (!g_renderer.SupportsAsyncAO())
                ImGui::TextDisabled("Dedicated AO compute queue unavailable");
            else if (!g_solidAngle.fullCompute || !g_solidAngle.computeDenoiser)
                ImGui::TextDisabled("Async AO requires full compute and compute denoiser");
            if (!g_renderer.SupportsFullComputeAO())
                ImGui::TextDisabled("Typed HDR UAV load/store unavailable: mixed AO path");
            else if (!g_solidAngle.computeDenoiser)
                ImGui::TextDisabled("Full compute AO requires compute denoiser enabled");
            if (!g_renderer.SupportsComputeDenoiser())
                ImGui::TextDisabled("R8 UAV unsupported: using pixel denoiser");
            ImGui::Combo("AO diagnostic", &g_solidAngle.debugMode,
                         "Off\0Filtered AO\0Raw AO\0Linear depth\0View normals\0");
            if (ImGui::Button("Reset AO"))
                g_solidAngle = SolidAngleSettings{};
            ImGui::TextDisabled("Half resolution / full-resolution depth / solid angle");
        }

        if (ImGui::CollapsingHeader("Tonemapping", ImGuiTreeNodeFlags_DefaultOpen))
        {
            ImGui::Checkbox("ACES Filmic", &g_acesEnabled);
            ImGui::SliderFloat("Exposure (EV)", &g_exposureEV, -6.0f, 6.0f, "%.2f");
            ImGui::TextDisabled("HDR: %s",
                                g_renderer.UsesPackedHDR() ? "R11G11B10_FLOAT" : "RGBA16_FLOAT fallback");
            if (ImGui::Button("Reset tonemapping"))
            {
                g_acesEnabled = true;
                g_exposureEV = 0.0f;
            }
        }

        if (!g_status.empty())
        {
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 18.0f);
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", g_status.c_str());
            ImGui::PopTextWrapPos();
        }

        ImGui::Separator();
        ImGui::TextDisabled("WASD/QE move, RMB look, Shift fast");
    }
    ImGui::End();
}
