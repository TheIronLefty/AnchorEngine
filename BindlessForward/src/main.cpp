#include "Renderer.h"

#include "imgui.h"
#include "imgui_impl_win32.h"

#include <commdlg.h>

#include <cfloat>
#include <DirectXCollision.h>
#include <cmath>
#include <vector>
#include <utility>
#include <cstring>
#include <cstdlib>
#include <filesystem>

#pragma comment(lib, "comdlg32.lib")

// Declared in imgui_impl_win32.cpp (intentionally hidden behind #if 0 in the header).
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam,
                                                             LPARAM lParam);

using namespace DirectX;

namespace
{
Renderer g_renderer;
bool g_ready = false;
bool g_failed = false;

#include "Editor/Camera.inl"
#include "Editor/SceneState.inl"
#include "Editor/History.inl"
#include "Editor/FrameStats.inl"
#include "Editor/SceneLoading.inl"
#include "Editor/GizmoState.inl"
#include "Editor/TransformInspector.inl"
#include "Editor/Outliner.inl"
#include "Editor/Gizmo.inl"
#include "Editor/RendererSettings.inl"

// ---- Win32 -------------------------------------------------------------------------------------
void Fail(const char* msg)
{
    g_failed = true;
    MessageBoxA(nullptr, msg, "BindlessForward", MB_OK | MB_ICONERROR);
    PostQuitMessage(1);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (g_ready && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp))
        return true;

    switch (msg)
    {
    case WM_SIZE:
        if (g_ready && wp != SIZE_MINIMIZED)
        {
            try
            {
                g_renderer.Resize(LOWORD(lp), HIWORD(lp));
            }
            catch (const std::exception& e)
            {
                Fail(e.what());
            }
        }
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE)
            PostQuitMessage(0);
        if (wp == VK_F2 && g_ready && !(lp & (1 << 30))) // F2 toggles vsync (ignore key repeat)
            g_renderer.SetVSync(!g_renderer.GetVSync());
        return 0;
    case WM_RBUTTONDOWN:
        if (g_ready && (ImGui::GetIO().WantCaptureMouse || g_gizmoDragging))
            return 0; // click landed on the UI
        g_looking = true;
        g_lastMouse = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        SetCapture(hwnd);
        return 0;
    case WM_RBUTTONUP:
        g_looking = false;
        ReleaseCapture();
        return 0;
    case WM_MOUSEMOVE:
        if (g_looking)
        {
            const POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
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
    const XMVECTOR fwd = g_cam.Forward();
    const XMVECTOR up = XMVectorSet(0, 1, 0, 0);
    const XMVECTOR right = XMVector3Normalize(XMVector3Cross(up, fwd)); // left-handed
    float speed = 6.0f * dt;
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000)
        speed *= 4.0f;

    XMVECTOR p = XMLoadFloat3(&g_cam.pos);
    if (GetAsyncKeyState('W') & 0x8000)
        p += fwd * speed;
    if (GetAsyncKeyState('S') & 0x8000)
        p -= fwd * speed;
    if (GetAsyncKeyState('D') & 0x8000)
        p += right * speed;
    if (GetAsyncKeyState('A') & 0x8000)
        p -= right * speed;
    if (GetAsyncKeyState('E') & 0x8000)
        p += up * speed;
    if (GetAsyncKeyState('Q') & 0x8000)
        p -= up * speed;
    XMStoreFloat3(&g_cam.pos, p);
}
} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nShow)
{
    try
    {
        ImGui_ImplWin32_EnableDpiAwareness(); // crisp UI on high-DPI displays; must precede window creation

        WNDCLASSEXW wc = {sizeof(wc)};
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = WndProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"BindlessForwardWnd";
        RegisterClassExW(&wc);

        RECT rc = {0, 0, 1280, 720};
        AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Bindless DX12 Forward Renderer",
                                    WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left,
                                    rc.bottom - rc.top, nullptr, nullptr, hInst, nullptr);
        if (!hwnd)
            throw std::runtime_error("CreateWindow failed");
        ShowWindow(hwnd, nShow);

        RECT client;
        GetClientRect(hwnd, &client);
        g_renderer.Init(hwnd, client.right - client.left, client.bottom - client.top);
        g_renderer.InitImGui(hwnd);

        // Optional: BindlessForward.exe model.gltf or model.glb
        if (__argc > 1)
        {
            if (!LoadGltfScene(std::filesystem::path(__wargv[1])))
                ApplyScene(nullptr, "Demo scene");
        }
        else
        {
            ApplyScene(nullptr, "Demo scene");
        }
        g_ready = true;

        LARGE_INTEGER freq, prev;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&prev);

        MSG msg = {};
        while (msg.message != WM_QUIT)
        {
            if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
                continue;
            }
            if (g_failed)
                break;

            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            float dt = float(double(now.QuadPart - prev.QuadPart) / double(freq.QuadPart));
            prev = now;
            dt = std::min(dt, 0.1f); // don't fly across the map after a stall

            if (!IsIconic(hwnd))
            {
                g_frameMs[g_frameOffset] = dt * 1000.0f;
                g_frameOffset = (g_frameOffset + 1) % IM_ARRAYSIZE(g_frameMs);

                if (GetForegroundWindow() == hwnd && !ImGui::GetIO().WantCaptureKeyboard && !g_gizmoDragging)
                    UpdateCamera(dt);

                g_renderer.BeginUI();
                g_numericEditing = false;
                DrawUI();
                // Viewport gizmo shortcuts: do not interrupt text editing or an active drag.
                const ImGuiIO& shortcutIO = ImGui::GetIO();
                if (GetForegroundWindow() == hwnd && !shortcutIO.WantCaptureKeyboard &&
                    !shortcutIO.WantTextInput && !ImGui::IsAnyItemActive() &&
                    !shortcutIO.KeyCtrl && !shortcutIO.KeyAlt && !shortcutIO.KeyShift &&
                    !shortcutIO.KeySuper && !g_gizmoDragging && !g_looking)
                {
                    if (ImGui::IsKeyPressed(ImGuiKey_1, false))
                        g_operation = 0; // Move
                    else if (ImGui::IsKeyPressed(ImGuiKey_2, false))
                        g_operation = 1; // Rotate
                    else if (ImGui::IsKeyPressed(ImGuiKey_3, false))
                        g_operation = 2; // Scale
                }
                DrawOutliner();
                if (ImGui::GetIO().KeyCtrl && !ImGui::GetIO().WantTextInput && !ImGui::IsAnyItemActive())
                {
                    if (ImGui::IsKeyPressed(ImGuiKey_Z, false))
                    {
                        if (ImGui::GetIO().KeyShift)
                            RedoTransform();
                        else
                            UndoTransform();
                    }
                    else if (ImGui::IsKeyPressed(ImGuiKey_Y, false))
                        RedoTransform();
                }
                g_gizmoConsumedClick = false;
                DrawGizmo();
                PickViewportObject();
                g_renderer.EditorSetSelection(g_outlineEnabled ? SelectedDraws() : std::vector<size_t>{});
                g_renderer.SetDirectionalLight(g_directionalLight);
                g_renderer.SetShadows(g_shadows);
                g_renderer.SetSolidAngle(g_solidAngle);
                g_renderer.SetACES(g_acesEnabled, g_exposureEV);
                const XMVECTOR eye = XMLoadFloat3(&g_cam.pos);
                g_renderer.Render(XMMatrixLookToLH(eye, g_cam.Forward(), XMVectorSet(0, 1, 0, 0)), g_cam.pos);
            }
            else
            {
                Sleep(50);
            }

            // UI requests are handled here, outside the ImGui frame and with the command list closed.
            if (g_demoRequested)
            {
                g_demoRequested = false;
                g_status.clear();
                ApplyScene(nullptr, "Demo scene");
            }
            if (g_openRequested)
            {
                g_openRequested = false;
                std::wstring path;
                if (PickGltfFile(hwnd, path))
                    LoadGltfScene(path);
                QueryPerformanceCounter(&prev); // ignore the time spent in the dialog
            }
        }
        return (int)msg.wParam;
    }
    catch (const std::exception& e)
    {
        MessageBoxA(nullptr, e.what(), "BindlessForward - fatal error", MB_OK | MB_ICONERROR);
        return 1;
    }
}
