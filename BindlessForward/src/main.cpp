#include "Renderer.h"

#include "imgui.h"
#include "imgui_impl_win32.h"

#include <commdlg.h>

#include <cfloat>
#include <cstdlib>
#include <filesystem>

#pragma comment(lib, "comdlg32.lib")

// Declared in imgui_impl_win32.cpp (intentionally hidden behind #if 0 in the header).
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

using namespace DirectX;

namespace
{
Renderer g_renderer;
bool     g_ready  = false;
bool     g_failed = false;

// ---- Camera ------------------------------------------------------------------------------------
struct Camera
{
    XMFLOAT3 pos   = { 0.0f, 3.0f, -11.0f };
    float    yaw   = 0.0f;
    float    pitch = -0.15f;

    XMVECTOR Forward() const
    {
        return XMVectorSet(cosf(pitch) * sinf(yaw), sinf(pitch), cosf(pitch) * cosf(yaw), 0);
    }
} g_cam;

bool  g_looking   = false;
POINT g_lastMouse = {};

// ---- Scene / UI state --------------------------------------------------------------------------
bool        g_openRequested = false; // set by UI, handled outside the ImGui frame
bool        g_demoRequested = false;
std::string g_sceneName     = "Demo scene";
std::string g_status;                 // last error shown in the UI
size_t      g_triangles = 0, g_draws = 0;
DirectionalLightSettings g_directionalLight{};
ShadowSettings g_shadows{};
SolidAngleSettings g_solidAngle{};
bool g_acesEnabled = true;
float g_exposureEV = 0.0f;

float g_frameMs[120] = {};
int   g_frameOffset  = 0;

std::string Utf8(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

// Demo scene, or ground plane + all meshes/materials from the imported glTF scene.
void ApplyScene(const ModelData* imported, const std::string& name)
{
    ModelData md = procedural::MakeDemoScene();
    if (imported) {
        md.nodes.erase(md.nodes.begin() + 1, md.nodes.end()); // keep only the ground plane

        const int meshBase = static_cast<int>(md.meshes.size());
        const int materialBase = static_cast<int>(md.materials.size());
        const int textureBase = static_cast<int>(md.textures.size());
        md.textures.insert(md.textures.end(), imported->textures.begin(), imported->textures.end());

        for (MaterialData material : imported->materials) {
            auto offsetTexture = [&](int& index) { if (index >= 0) index += textureBase; };
            offsetTexture(material.baseColorTexture);
            offsetTexture(material.metallicRoughnessTexture);
            offsetTexture(material.normalTexture);
            offsetTexture(material.emissiveTexture);
            offsetTexture(material.occlusionTexture);
            md.materials.push_back(material);
        }
        md.meshes.insert(md.meshes.end(), imported->meshes.begin(), imported->meshes.end());
        for (NodeData node : imported->nodes) {
            node.mesh += meshBase;
            node.material += materialBase;
            md.nodes.push_back(node);
        }
    }
    g_triangles = 0;
    for (const NodeData& n : md.nodes) g_triangles += md.meshes[n.mesh].indices.size() / 3;
    g_draws = md.nodes.size();

    g_renderer.LoadModel(md); // exceptions here are fatal (handled in wWinMain)
    g_sceneName = name;
}

bool LoadGltfScene(const std::filesystem::path& path)
{
    ModelData imported;
    std::string error;
    if (!procedural::LoadGltf(path, imported, &error)) {
        g_status = "Could not load '" + Utf8(path.filename().wstring()) + "': " + error;
        return false;
    }
    ApplyScene(&imported, Utf8(path.filename().wstring()));
    g_status.clear();
    return true;
}

bool PickGltfFile(HWND owner, std::wstring& out)
{
    wchar_t buf[MAX_PATH] = {};
    OPENFILENAMEW ofn     = { sizeof(ofn) };
    ofn.hwndOwner         = owner;
    ofn.lpstrFilter       = L"glTF 2.0 (*.gltf;*.glb)\0*.gltf;*.glb\0All files (*.*)\0*.*\0\0";
    ofn.lpstrFile         = buf;
    ofn.nMaxFile          = MAX_PATH;
    ofn.lpstrTitle        = L"Open glTF / GLB";
    ofn.Flags             = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return false;
    out = buf;
    return true;
}

void DrawUI()
{
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(10, 10), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowBgAlpha(0.85f);
    if (ImGui::Begin("Renderer", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
        const float fps = io.Framerate > 0.0f ? io.Framerate : 0.0f;
        ImGui::Text("%.1f FPS", fps);
        ImGui::Text("%.2f ms / frame", fps > 0.0f ? 1000.0f / fps : 0.0f);
        ImGui::PlotLines("##frametime", g_frameMs, IM_ARRAYSIZE(g_frameMs), g_frameOffset, nullptr, 0.0f, FLT_MAX,
                         ImVec2(240.0f * io.FontGlobalScale, 48.0f * io.FontGlobalScale));

        bool vsync = g_renderer.GetVSync();
        if (ImGui::Checkbox("VSync (F2)", &vsync)) g_renderer.SetVSync(vsync);
        if (!vsync && !g_renderer.TearingSupported())
            ImGui::TextDisabled("Tearing unsupported - may stay capped");

        ImGui::Separator();
        if (ImGui::Button("Open glTF / GLB...")) g_openRequested = true;
        ImGui::SameLine();
        if (ImGui::Button("Demo scene")) g_demoRequested = true;

        ImGui::Text("Scene: %s", g_sceneName.c_str());
        ImGui::Text("%zu triangles, %zu draws", g_triangles, g_draws);

        ImGui::Checkbox("Glass-style alpha reflections", &g_directionalLight.glassReflections);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Approximate glass for all BLEND materials; disable for standard glTF alpha.");

        if (ImGui::CollapsingHeader("Directional Light", ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::SliderFloat("Azimuth", &g_directionalLight.azimuthDegrees, -180.0f, 180.0f, "%.1f deg");
            ImGui::SliderFloat("Elevation", &g_directionalLight.elevationDegrees, -90.0f, 90.0f, "%.1f deg");
            ImGui::SliderFloat("Intensity", &g_directionalLight.intensity, 0.0f, 20.0f, "%.2f");
            ImGui::ColorEdit3("Color (linear)", &g_directionalLight.color.x);
            if (ImGui::Button("Reset light")) g_directionalLight = DirectionalLightSettings{};
            if (ImGui::TreeNode("Atmosphere")) {
                ImGui::Checkbox("Enable atmosphere", &g_directionalLight.atmosphereEnabled);
                ImGui::SliderFloat("Sky intensity", &g_directionalLight.skyIntensity, 0.0f, 4.0f);
                ImGui::SliderFloat("Sky diffuse", &g_directionalLight.skyDiffuse, 0.0f, 2.0f);
                ImGui::SliderFloat("Sky reflections", &g_directionalLight.skyReflections, 0.0f, 2.0f);
                ImGui::SliderFloat("Sun glow", &g_directionalLight.sunGlow, 0.0f, 2.0f);
                ImGui::TreePop();
            }
            if (ImGui::TreeNodeEx("Shadows", ImGuiTreeNodeFlags_DefaultOpen)) {
                ImGui::Checkbox("Cast shadows", &g_shadows.enabled);
                const int resolutions[] = { 512, 1024, 2048, 4096 };
                const char* resolutionNames[] = { "512", "1024", "2048", "4096" };
                int resolutionIndex = 0;
                for (int i = 0; i < 4; ++i)
                    if (g_shadows.resolution == resolutions[i]) resolutionIndex = i;
                if (ImGui::Combo("Resolution / cascade", &resolutionIndex, resolutionNames, 4))
                    g_shadows.resolution = resolutions[resolutionIndex];
                ImGui::SliderInt("Cascades", &g_shadows.cascadeCount, 1, 4);
                const char* filters[] = { "Point comparison", "Hardware PCF 2x2", "Hardware PCF 6x6 tent (9 taps)" };
                ImGui::Combo("Filtering", &g_shadows.filterMode, filters, 3);
                ImGui::SliderFloat("Shadow distance", &g_shadows.distance, 1.0f, 300.0f, "%.1f");
                ImGui::SliderFloat("Split lambda", &g_shadows.splitLambda, 0.0f, 1.0f, "%.2f");
                ImGui::SliderFloat("Cascade blend", &g_shadows.cascadeBlend, 0.0f, 0.30f, "%.2f");
                ImGui::SliderFloat("Distance fade", &g_shadows.distanceFade, 0.0f, 0.50f, "%.2f");
                ImGui::SliderFloat("Depth bias (texels)", &g_shadows.depthBias, 0.0f, 5.0f, "%.2f");
                ImGui::SliderFloat("Slope bias (texels)", &g_shadows.slopeBias, 0.0f, 8.0f, "%.2f");
                ImGui::SliderFloat("Shadow strength", &g_shadows.strength, 0.0f, 1.0f, "%.2f");
                float mib = float(g_shadows.resolution) * float(g_shadows.resolution) * float(g_shadows.cascadeCount) * 4.0f / (1024.0f * 1024.0f);
                ImGui::Text("Depth data: %.1f MiB (before overhead)", mib);
                if (ImGui::Button("Reset shadows")) g_shadows = ShadowSettings{};
                ImGui::Separator();
                ImGui::Checkbox("Cache static cascades", &g_shadows.cacheEnabled);
                if (g_shadows.cacheEnabled) {
                    ImGui::SliderFloat("Cache padding", &g_shadows.cachePadding, 0.0f, 0.5f, "%.2f");
                    ImGui::SliderInt("Max cache age (frames)", &g_shadows.cacheMaxAge, 0, 600);
                    ImGui::TextDisabled("0 = refresh only on invalidation or coverage miss");
                }
                if (ImGui::Button("Refresh shadow cache")) g_renderer.InvalidateShadowCache();
                ImGui::Text("Last frame: %u updated / %u reused", g_renderer.GetShadowUpdates(), g_renderer.GetShadowReuses());
                ImGui::Text("Shadow triangles submitted: %.3f M", double(g_renderer.GetShadowTriangles()) / 1000000.0);
                ImGui::TreePop();
            }
        }

        if (ImGui::CollapsingHeader("Solid Angle AO", ImGuiTreeNodeFlags_DefaultOpen)) {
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
            const bool prepassActive =
                g_solidAngle.depthPrepass &&
                g_solidAngle.enabled &&
                g_solidAngle.fullCompute &&
                g_solidAngle.computeDenoiser &&
                g_solidAngle.asyncCompute &&
                g_renderer.SupportsFullComputeAO() &&
                g_renderer.SupportsAsyncAO();

            ImGui::TextColored(
                prepassActive
                ? ImVec4(0.3f, 1.0f, 0.3f, 1.0f)
                : ImVec4(1.0f, 0.4f, 0.3f, 1.0f),
                prepassActive
                ? "Depth prepass: ACTIVE"
                : "Depth prepass: INACTIVE"
            );
            if (!g_renderer.SupportsAsyncAO()) ImGui::TextDisabled("Dedicated AO compute queue unavailable");
            else if (!g_solidAngle.fullCompute || !g_solidAngle.computeDenoiser) ImGui::TextDisabled("Async AO requires full compute and compute denoiser");
            if (!g_renderer.SupportsFullComputeAO()) ImGui::TextDisabled("Typed HDR UAV load/store unavailable: mixed AO path");
            else if (!g_solidAngle.computeDenoiser) ImGui::TextDisabled("Full compute AO requires compute denoiser enabled");
            if (!g_renderer.SupportsComputeDenoiser()) ImGui::TextDisabled("R8 UAV unsupported: using pixel denoiser");
            ImGui::Combo("AO diagnostic", &g_solidAngle.debugMode, "Off\0Filtered AO\0Raw AO\0Linear depth\0View normals\0");
            if (ImGui::Button("Reset AO")) g_solidAngle = SolidAngleSettings{};
            ImGui::TextDisabled("Half resolution / full-resolution depth / solid angle");
        }

        if (ImGui::CollapsingHeader("Tonemapping", ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::Checkbox("ACES Filmic", &g_acesEnabled);
            ImGui::SliderFloat("Exposure (EV)", &g_exposureEV, -6.0f, 6.0f, "%.2f");
            ImGui::TextDisabled("HDR: %s", g_renderer.UsesPackedHDR() ? "R11G11B10_FLOAT" : "RGBA16_FLOAT fallback");
            if (ImGui::Button("Reset tonemapping")) { g_acesEnabled = true; g_exposureEV = 0.0f; }
        }

        if (!g_status.empty()) {
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 18.0f);
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", g_status.c_str());
            ImGui::PopTextWrapPos();
        }

        ImGui::Separator();
        ImGui::TextDisabled("WASD/QE move, RMB look, Shift fast");
    }
    ImGui::End();
}

// ---- Win32 -------------------------------------------------------------------------------------
void Fail(const char* msg)
{
    g_failed = true;
    MessageBoxA(nullptr, msg, "BindlessForward", MB_OK | MB_ICONERROR);
    PostQuitMessage(1);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (g_ready && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return true;

    switch (msg) {
    case WM_SIZE:
        if (g_ready && wp != SIZE_MINIMIZED) {
            try { g_renderer.Resize(LOWORD(lp), HIWORD(lp)); }
            catch (const std::exception& e) { Fail(e.what()); }
        }
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) PostQuitMessage(0);
        if (wp == VK_F2 && g_ready && !(lp & (1 << 30))) // F2 toggles vsync (ignore key repeat)
            g_renderer.SetVSync(!g_renderer.GetVSync());
        return 0;
    case WM_RBUTTONDOWN:
        if (g_ready && ImGui::GetIO().WantCaptureMouse) return 0; // click landed on the UI
        g_looking   = true;
        g_lastMouse = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        SetCapture(hwnd);
        return 0;
    case WM_RBUTTONUP:
        g_looking = false;
        ReleaseCapture();
        return 0;
    case WM_MOUSEMOVE:
        if (g_looking) {
            const POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            g_cam.yaw += float(p.x - g_lastMouse.x) * 0.0025f;
            g_cam.pitch -= float(p.y - g_lastMouse.y) * 0.0025f;
            g_cam.pitch = std::max(-1.55f, std::min(1.55f, g_cam.pitch));
            g_lastMouse = p;
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void UpdateCamera(float dt)
{
    const XMVECTOR fwd   = g_cam.Forward();
    const XMVECTOR up    = XMVectorSet(0, 1, 0, 0);
    const XMVECTOR right = XMVector3Normalize(XMVector3Cross(up, fwd)); // left-handed
    float speed = 6.0f * dt;
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000) speed *= 4.0f;

    XMVECTOR p = XMLoadFloat3(&g_cam.pos);
    if (GetAsyncKeyState('W') & 0x8000) p += fwd * speed;
    if (GetAsyncKeyState('S') & 0x8000) p -= fwd * speed;
    if (GetAsyncKeyState('D') & 0x8000) p += right * speed;
    if (GetAsyncKeyState('A') & 0x8000) p -= right * speed;
    if (GetAsyncKeyState('E') & 0x8000) p += up * speed;
    if (GetAsyncKeyState('Q') & 0x8000) p -= up * speed;
    XMStoreFloat3(&g_cam.pos, p);
}
} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nShow)
{
    try {
        ImGui_ImplWin32_EnableDpiAwareness(); // crisp UI on high-DPI displays; must precede window creation

        WNDCLASSEXW wc = { sizeof(wc) };
        wc.style         = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc   = WndProc;
        wc.hInstance     = hInst;
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BindlessForwardWnd";
        RegisterClassExW(&wc);

        RECT rc = { 0, 0, 1280, 720 };
        AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Bindless DX12 Forward Renderer", WS_OVERLAPPEDWINDOW,
                                    CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
                                    nullptr, nullptr, hInst, nullptr);
        if (!hwnd) throw std::runtime_error("CreateWindow failed");
        ShowWindow(hwnd, nShow);

        RECT client;
        GetClientRect(hwnd, &client);
        g_renderer.Init(hwnd, client.right - client.left, client.bottom - client.top);
        g_renderer.InitImGui(hwnd);

        // Optional: BindlessForward.exe model.gltf or model.glb
        if (__argc > 1) {
            if (!LoadGltfScene(std::filesystem::path(__wargv[1]))) ApplyScene(nullptr, "Demo scene");
        } else {
            ApplyScene(nullptr, "Demo scene");
        }
        g_ready = true;

        LARGE_INTEGER freq, prev;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&prev);

        MSG msg = {};
        while (msg.message != WM_QUIT) {
            if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
                continue;
            }
            if (g_failed) break;

            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            float dt = float(double(now.QuadPart - prev.QuadPart) / double(freq.QuadPart));
            prev = now;
            dt = std::min(dt, 0.1f); // don't fly across the map after a stall

            if (!IsIconic(hwnd)) {
                g_frameMs[g_frameOffset] = dt * 1000.0f;
                g_frameOffset            = (g_frameOffset + 1) % IM_ARRAYSIZE(g_frameMs);

                if (GetForegroundWindow() == hwnd && !ImGui::GetIO().WantCaptureKeyboard) UpdateCamera(dt);

                g_renderer.BeginUI();
                DrawUI();
                g_renderer.SetDirectionalLight(g_directionalLight);
                g_renderer.SetShadows(g_shadows);
                g_renderer.SetSolidAngle(g_solidAngle);
                g_renderer.SetACES(g_acesEnabled, g_exposureEV);
                const XMVECTOR eye = XMLoadFloat3(&g_cam.pos);
                g_renderer.Render(XMMatrixLookToLH(eye, g_cam.Forward(), XMVectorSet(0, 1, 0, 0)), g_cam.pos);
            } else {
                Sleep(50);
            }

            // UI requests are handled here, outside the ImGui frame and with the command list closed.
            if (g_demoRequested) {
                g_demoRequested = false;
                g_status.clear();
                ApplyScene(nullptr, "Demo scene");
            }
            if (g_openRequested) {
                g_openRequested = false;
                std::wstring path;
                if (PickGltfFile(hwnd, path)) LoadGltfScene(path);
                QueryPerformanceCounter(&prev); // ignore the time spent in the dialog
            }
        }
        return (int)msg.wParam;
    } catch (const std::exception& e) {
        MessageBoxA(nullptr, e.what(), "BindlessForward - fatal error", MB_OK | MB_ICONERROR);
        return 1;
    }
}
