#include "Renderer.h"

#include "imgui.h"
#include "imgui_impl_win32.h"

#include <commdlg.h>

#include <cfloat>
#include <cmath>
#include <vector>
#include <utility>
#include <cstring>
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

// -3 = nothing, -2 = sun, -1 = imported asset group, >=0 = primitive.
int g_selection = -3;
int g_operation = 0; // translate / rotate / scale
bool g_gizmoDragging = false;
bool g_localGizmo = false;
bool g_numericEditing = false;
bool g_hasImported = false;
XMFLOAT4X4 g_assetWorld{}; // editor group transform; origin is initial group center
struct TransformUndo {
    int selection = -3;
    float azimuth = 0, elevation = 0;
    XMFLOAT4X4 assetWorld{};
    std::vector<std::pair<size_t, XMFLOAT4X4>> worlds;
};
std::vector<TransformUndo> g_undo, g_redo;
void PushHistory(std::vector<TransformUndo>& history, TransformUndo entry)
{
    if (history.size() >= 128) history.erase(history.begin());
    history.push_back(std::move(entry));
}
void PushUndo(TransformUndo entry)
{
    PushHistory(g_undo, std::move(entry));
    g_redo.clear();
}
void ExchangeHistory(std::vector<TransformUndo>& from, std::vector<TransformUndo>& to)
{
    if (from.empty() || g_gizmoDragging || g_numericEditing) return;
    TransformUndo entry = std::move(from.back());
    from.pop_back();
    TransformUndo inverse;
    inverse.selection = entry.selection;
    inverse.azimuth = g_directionalLight.azimuthDegrees;
    inverse.elevation = g_directionalLight.elevationDegrees;
    inverse.assetWorld = g_assetWorld;
    if (entry.selection == -2) {
        g_directionalLight.azimuthDegrees = entry.azimuth;
        g_directionalLight.elevationDegrees = entry.elevation;
    } else {
        for (const auto& w : entry.worlds) {
            inverse.worlds.emplace_back(w.first, g_renderer.EditorWorld(w.first));
            g_renderer.EditorSetWorld(w.first, w.second);
        }
        g_assetWorld = entry.assetWorld;
    }
    PushHistory(to, std::move(inverse));
    g_selection = entry.selection;
}
void UndoTransform() { ExchangeHistory(g_undo, g_redo); }
void RedoTransform() { ExchangeHistory(g_redo, g_undo); }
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
    g_hasImported = imported != nullptr;
    g_undo.clear();
    g_redo.clear();
    g_numericEditing = false;
    XMVECTOR center = XMVectorZero();
    if (g_hasImported && g_renderer.EditorDrawCount() > 1) {
        for (size_t i = 1; i < g_renderer.EditorDrawCount(); ++i) {
            const auto c = g_renderer.EditorCenter(i);
            center += XMLoadFloat3(&c);
        }
        center /= float(g_renderer.EditorDrawCount() - 1);
    }
    XMStoreFloat4x4(&g_assetWorld, XMMatrixTranslationFromVector(center));
    g_selection = g_hasImported && g_renderer.EditorDrawCount() > 1 ? -1 : -3;
    g_gizmoDragging = false;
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

// Dependency-free world-space gizmo, drawn in ImGui over the render viewport.
struct GizmoDrag {
    int selection = -3, operation = 0, axis = 0;
    XMFLOAT3 pivot{}, sun{};
    ImVec2 mouse{}, direction{};
    float worldPerPixel = 1.0f;
    XMFLOAT4X4 inverseVP{}, assetWorld{};
    ImVec2 viewport{};
    XMFLOAT3 planeStart{};
    XMFLOAT3 axes[3]{};
    float azimuth = 0, elevation = 0;
    bool undoSaved = false;
    std::vector<std::pair<size_t, XMFLOAT4X4>> original;
} g_drag;

std::vector<size_t> SelectedDraws()
{
    std::vector<size_t> indices;
    const size_t count = g_renderer.EditorDrawCount();
    if (g_selection == -1 && g_hasImported) {
        for (size_t i = 1; i < count; ++i) indices.push_back(i);
    } else if (g_selection >= 0 && size_t(g_selection) < count) {
        indices.push_back(size_t(g_selection));
    }
    return indices;
}

XMVECTOR SunDirection()
{
    const float a = XMConvertToRadians(g_directionalLight.azimuthDegrees);
    const float e = XMConvertToRadians(g_directionalLight.elevationDegrees);
    return XMVectorSet(cosf(e)*sinf(a), sinf(e), cosf(e)*cosf(a), 0);
}

void SetSunDirection(FXMVECTOR direction)
{
    XMFLOAT3 d;
    XMStoreFloat3(&d, XMVector3Normalize(direction));
    g_directionalLight.azimuthDegrees = XMConvertToDegrees(atan2f(d.x, d.z));
    g_directionalLight.elevationDegrees = XMConvertToDegrees(asinf(std::max(-1.0f, std::min(1.0f, d.y))));
}

// Numerical values are absolute world TRS. Local mode affects gizmo axes only.
void DisplayTransform(XMFLOAT4X4 world)
{
    ImGui::PushID(g_selection);
    float pos[3] = {world._41, world._42, world._43};
    XMVECTOR scale, rotation, translation;
    const bool trs = XMMatrixDecompose(&scale, &rotation, &translation, XMLoadFloat4x4(&world));
    static ImGuiID saved = 0;
    auto edit = [&](const char* label, float* value, float speed, int kind) {
        ImGui::TextUnformatted(label);
        ImGui::PushID(label);
        bool changed = false;
        ImGuiID id = 0;
        bool ended = false;
        const float width = std::max(20.0f, (ImGui::GetContentRegionAvail().x - 2*ImGui::GetStyle().ItemSpacing.x)/3);
        for (int component=0; component<3; ++component) {
            if (component) ImGui::SameLine();
            ImGui::PushID(component);
            ImGui::SetNextItemWidth(width);
            const ImGuiID field = ImGui::GetID("##value");
            const bool modified = ImGui::DragFloat("##value", &value[component], speed, 0.0f, 0.0f,
                component==0 ? "X %.3f" : component==1 ? "Y %.3f" : "Z %.3f");
            if (ImGui::IsItemActivated()) saved=0;
            if (modified) { changed=true; id=field; }
            g_numericEditing |= ImGui::IsItemActive();
            if (ImGui::IsItemDeactivated() && (saved==field || modified)) ended=true;
            ImGui::PopID();
        }
        ImGui::PopID();
        if (changed && std::isfinite(value[0]) && std::isfinite(value[1]) && std::isfinite(value[2])) {
            XMMATRIX oldWorld = XMLoadFloat4x4(&world);
            XMMATRIX newWorld = oldWorld;
            if (kind == 0) newWorld.r[3] = XMVectorSet(value[0],value[1],value[2],1);
            else if (kind == 1) newWorld = XMMatrixScalingFromVector(scale) *
                XMMatrixRotationRollPitchYaw(XMConvertToRadians(value[0]),XMConvertToRadians(value[1]),XMConvertToRadians(value[2])) *
                XMMatrixTranslationFromVector(translation);
            else {
                // Avoid singular transforms; retain negative scale when explicitly entered.
                for (int i=0;i<3;++i) if (fabsf(value[i]) < 0.001f) value[i] = value[i]<0 ? -0.001f : 0.001f;
                newWorld = XMMatrixScaling(value[0],value[1],value[2]) * XMMatrixRotationQuaternion(rotation) * XMMatrixTranslationFromVector(translation);
            }
            const float det = XMVectorGetX(XMMatrixDeterminant(oldWorld));
            const auto indices = SelectedDraws();
            if (!indices.empty() && (g_selection != -1 || (std::isfinite(det) && fabsf(det)>1e-12f))) {
                if (saved != id) {
                    TransformUndo entry; entry.selection=g_selection; entry.assetWorld=g_assetWorld;
                    for (size_t i:indices) entry.worlds.emplace_back(i,g_renderer.EditorWorld(i));
                    PushUndo(std::move(entry)); saved=id;
                }
                if (g_selection == -1) {
                    const XMMATRIX delta = XMMatrixInverse(nullptr,oldWorld)*newWorld;
                    XMStoreFloat4x4(&g_assetWorld,newWorld);
                    for (size_t i:indices) {
                        const auto previous=g_renderer.EditorWorld(i);
                        XMFLOAT4X4 next; XMStoreFloat4x4(&next,XMLoadFloat4x4(&previous)*delta);
                        g_renderer.EditorSetWorld(i,next);
                    }
                } else {
                    XMFLOAT4X4 next; XMStoreFloat4x4(&next,newWorld);
                    g_renderer.EditorSetWorld(indices.front(),next);
                }
            }
        }
        if (ended) saved=0;
    };
    // Work on a snapshot: only one field can be actively edited at a time.
    edit("Position",pos,0.01f,0);
    if (trs) {
        XMFLOAT3 sc; XMStoreFloat3(&sc,scale);
        XMFLOAT4X4 r; XMStoreFloat4x4(&r,XMMatrixRotationQuaternion(rotation));
        const float pitch=asinf(std::max(-1.0f,std::min(1.0f,-r._32)));
        const bool singular=fabsf(cosf(pitch))<1e-4f;
        float angles[3]={XMConvertToDegrees(pitch),XMConvertToDegrees(singular?atan2f(-r._13,r._11):atan2f(r._31,r._33)),
                         XMConvertToDegrees(singular?0.0f:atan2f(r._12,r._22))};
        float scales[3]={sc.x,sc.y,sc.z};
        edit("Rotation (deg)",angles,0.25f,1);
        edit("Scale",scales,0.01f,2);
    } else ImGui::TextWrapped("Rotation / scale unavailable: matrix contains shear.");
    ImGui::PopID();
}

void SunAngleSlider(const char* label, float* value, float lo, float hi, const char* format = "%.1f deg")
{
    const float azimuth=g_directionalLight.azimuthDegrees, elevation=g_directionalLight.elevationDegrees;
    const bool changed=ImGui::SliderFloat(label,value,lo,hi,format);
    g_numericEditing |= ImGui::IsItemActive();
    // One undo record per slider interaction, even if it takes multiple frames.
    static ImGuiID saved=0;
    const ImGuiID id=ImGui::GetID(label);
    if (ImGui::IsItemActivated()) saved=0;
    if (changed && saved!=id) {
        TransformUndo entry; entry.selection=-2; entry.azimuth=azimuth; entry.elevation=elevation;
        PushUndo(std::move(entry)); saved=id;
    }
    if (ImGui::IsItemDeactivated() && saved==id) saved=0;
}

void DrawOutliner()
{
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float width = std::min(300.0f * ImGui::GetIO().FontGlobalScale, display.x * 0.45f);
    ImGui::SetNextWindowPos(ImVec2(display.x - width - 10, 10), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(width, std::max(100.0f, display.y - 20)), ImGuiCond_Always);
    if (ImGui::Begin("Outliner", nullptr, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings)) {
        auto select = [](const char* name, int id) {
            if (ImGui::Selectable(name, g_selection == id)) { g_selection = id; g_gizmoDragging = false; }
        };
        select("Sun / Directional light", -2);
        if (g_hasImported) {
            select(g_sceneName.c_str(), -1);
            if (ImGui::TreeNode("Imported mesh primitives")) {
                for (size_t i = 1; i < g_renderer.EditorDrawCount(); ++i) {
                    ImGui::PushID(int(i));
                    const std::string name = "Primitive " + std::to_string(i);
                    select(name.c_str(), int(i));
                    ImGui::PopID();
                }
                ImGui::TreePop();
            }
            select("Ground plane", 0);
        } else {
            for (size_t i = 0; i < g_renderer.EditorDrawCount(); ++i) {
                ImGui::PushID(int(i));
                const std::string name = "Demo primitive " + std::to_string(i);
                select(name.c_str(), int(i));
                ImGui::PopID();
            }
        }
        if (ImGui::Button("Deselect")) { g_selection = -3; g_gizmoDragging = false; }
        ImGui::SameLine();
        if (ImGui::Button("Undo (Ctrl+Z)")) UndoTransform();
        ImGui::SameLine();
        if (ImGui::Button("Redo")) RedoTransform();
        ImGui::Separator();
        if (g_selection == -2) {
            ImGui::TextUnformatted("Sun rotation (world)");
            SunAngleSlider("Azimuth##editor", &g_directionalLight.azimuthDegrees, -180, 180);
            SunAngleSlider("Elevation##editor", &g_directionalLight.elevationDegrees, -90, 90);
            ImGui::TextWrapped("Directional lights have no position or scale.");
        } else if (g_selection != -3) {
            ImGui::TextUnformatted("World transform (editable)");
            ImGui::RadioButton("World", !g_localGizmo);
            if (ImGui::IsItemClicked()) g_localGizmo=false;
            ImGui::SameLine();
            ImGui::RadioButton("Local", g_localGizmo);
            if (ImGui::IsItemClicked()) g_localGizmo=true;
            ImGui::RadioButton("Move", &g_operation, 0); ImGui::SameLine();
            ImGui::RadioButton("Rotate", &g_operation, 1); ImGui::SameLine();
            ImGui::RadioButton("Scale", &g_operation, 2);
            if (g_selection == -1) DisplayTransform(g_assetWorld);
            else if (g_selection >= 0 && size_t(g_selection) < g_renderer.EditorDrawCount())
                DisplayTransform(g_renderer.EditorWorld(size_t(g_selection)));
            ImGui::TextWrapped("Drag an axis or XY/XZ/YZ plane. Ctrl-click a value to type. Ctrl+Shift+Z / Ctrl+Y: redo.");
        }
    }
    ImGui::End();
}

float GizmoSegmentDistance(ImVec2 p, ImVec2 a, ImVec2 b)
{
    const float x = b.x-a.x, y = b.y-a.y;
    const float t = std::max(0.0f, std::min(1.0f, ((p.x-a.x)*x+(p.y-a.y)*y)/std::max(x*x+y*y, 1e-6f)));
    const float dx = p.x-a.x-t*x, dy = p.y-a.y-t*y;
    return sqrtf(dx*dx+dy*dy);
}

// Intersect the mouse ray with the fixed world-space translation plane.
bool GizmoPlanePoint(ImVec2 mouse, ImVec2 viewport, FXMMATRIX inverseVP,
                     FXMVECTOR pivot, GXMVECTOR normal, XMVECTOR& point)
{
    const float x = 2.0f * mouse.x / viewport.x - 1.0f;
    const float y = 1.0f - 2.0f * mouse.y / viewport.y;
    const XMVECTOR nearP = XMVector3TransformCoord(XMVectorSet(x,y,0,1), inverseVP);
    const XMVECTOR farP = XMVector3TransformCoord(XMVectorSet(x,y,1,1), inverseVP);
    const XMVECTOR dir = XMVector3Normalize(farP - nearP);
    const float denom = XMVectorGetX(XMVector3Dot(dir, normal));
    if (fabsf(denom) < 0.04f) return false;
    const float t = XMVectorGetX(XMVector3Dot(pivot - nearP, normal)) / denom;
    if (t < 0 || !std::isfinite(t)) return false;
    point = nearP + dir * t;
    return true;
}

bool GizmoQuadHit(ImVec2 p, const ImVec2* q)
{
    float area = 0;
    bool pos = false, neg = false;
    for (int i=0; i<4; ++i) {
        const ImVec2 a=q[i], b=q[(i+1)%4];
        const float side=(b.x-a.x)*(p.y-a.y)-(b.y-a.y)*(p.x-a.x);
        pos |= side > 0; neg |= side < 0;
        area += a.x*b.y-a.y*b.x;
    }
    return fabsf(area) > 40.0f && !(pos && neg);
}

void DrawGizmo()
{
    ImGuiIO& io = ImGui::GetIO();
    if (!io.MouseDown[0] || g_looking || g_drag.selection != g_selection) g_gizmoDragging = false;
    if (g_selection == -3 || io.DisplaySize.x < 1 || io.DisplaySize.y < 1) return;
    const bool sun = g_selection == -2;
    const int operation = sun ? 1 : g_operation;
    const auto indices = SelectedDraws();
    if (!sun && indices.empty()) return;
    const XMVECTOR eye = XMLoadFloat3(&g_cam.pos);
    const XMVECTOR forward = g_cam.Forward();
    const XMMATRIX view = XMMatrixLookToLH(eye, forward, XMVectorSet(0,1,0,0));
    const XMMATRIX vp = view * XMMatrixPerspectiveFovLH(XM_PIDIV4, io.DisplaySize.x/io.DisplaySize.y, 0.1f, 300.0f);
    XMVECTOR pivot = XMVectorZero();
    if (sun) {
        // Camera-relative handle, independent of the actual light position.
        pivot = eye + forward * 5.0f + XMVector3Normalize(XMVector3Cross(XMVectorSet(0,1,0,0), forward))*1.0f;
    } else if (g_selection == -1) {
        pivot = XMLoadFloat4x4(&g_assetWorld).r[3];
    } else {
        for (size_t i : indices) { const auto c = g_renderer.EditorCenter(i); pivot += XMLoadFloat3(&c); }
        pivot /= float(indices.size());
    }
    if (g_gizmoDragging && g_drag.operation != 0) pivot = XMLoadFloat3(&g_drag.pivot);
    auto project = [&](FXMVECTOR p, ImVec2& screen) {
        XMFLOAT4 clip; XMStoreFloat4(&clip, XMVector4Transform(XMVectorSetW(p,1),vp));
        if (clip.w <= 0.1f || clip.z < 0 || clip.z > clip.w) return false;
        screen = ImVec2((clip.x/clip.w*0.5f+0.5f)*io.DisplaySize.x, (0.5f-clip.y/clip.w*0.5f)*io.DisplaySize.y);
        return true;
    };
    ImVec2 center;
    if (!project(pivot,center)) { g_gizmoDragging=false; return; }
    const float depth = XMVectorGetX(XMVector3Dot(pivot-eye,forward));
    const float worldPerPixel = 2.0f*depth*tanf(XM_PIDIV4*0.5f)/io.DisplaySize.y;
    const float length = worldPerPixel*84.0f;
    XMVECTOR axes[3] = { XMVectorSet(1,0,0,0), XMVectorSet(0,1,0,0), XMVectorSet(0,0,1,0) };
    if (g_gizmoDragging) {
        for(int i=0;i<3;++i) axes[i]=XMLoadFloat3(&g_drag.axes[i]);
    } else if (g_localGizmo && !sun) {
        const auto world = g_selection==-1 ? g_assetWorld : g_renderer.EditorWorld(indices.front());
        XMVECTOR sc,q,tr;
        if (XMMatrixDecompose(&sc,&q,&tr,XMLoadFloat4x4(&world))) {
            for(int i=0;i<3;++i) axes[i]=XMVector3Rotate(axes[i],q);
        }
    }
    const ImU32 colors[3] = { IM_COL32(245,80,80,255), IM_COL32(80,230,110,255), IM_COL32(85,150,255,255) };
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    int hovered = -1; float nearest = 10.0f; ImVec2 dragDir{};
    auto hit = [&](int axis, ImVec2 a, ImVec2 b) {
        const float dx=b.x-a.x,dy=b.y-a.y, len=sqrtf(dx*dx+dy*dy);
        if (len < 2) return;
        const float dist=GizmoSegmentDistance(io.MousePos,a,b);
        if (dist < nearest) { nearest=dist; hovered=axis; dragDir=ImVec2(dx/len,dy/len); }
    };
    for (int i=0;i<3;++i) {
        if (operation==1) {
            const XMVECTOR u=axes[(i+1)%3], v=axes[(i+2)%3];
            for(int j=0;j<64;++j) {
                const float a=float(j)*XM_2PI/64, b=float(j+1)*XM_2PI/64;
                ImVec2 p,q;
                if(project(pivot+(u*cosf(a)+v*sinf(a))*length,p) && project(pivot+(u*cosf(b)+v*sinf(b))*length,q)) {
                    dl->AddLine(p,q,colors[i],2.5f); hit(i,p,q);
                }
            }
        } else {
            ImVec2 end;
            if(!project(pivot+axes[i]*length,end)) continue;
            dl->AddLine(center,end,colors[i],3.0f);
            if(operation==2) dl->AddRectFilled(ImVec2(end.x-5,end.y-5),ImVec2(end.x+5,end.y+5),colors[i]);
            else dl->AddCircleFilled(end,5,colors[i]);
            dl->AddText(ImVec2(end.x+6,end.y-7),colors[i],i==0?"X":i==1?"Y":"Z");
            // Exclude the center to make overlapping axis handles easier to select.
            hit(i,ImVec2(center.x+(end.x-center.x)*0.18f,center.y+(end.y-center.y)*0.18f),end);
        }
    }
    // Plane handles 4..6: XY, XZ, YZ. Normal axis is the unused axis.
    const int planeAxes[3][3] = {{0,1,2},{0,2,1},{1,2,0}};
    const char* planeNames[3] = {"XY", "XZ", "YZ"};
    if (operation==0) {
        for (int i=0; i<3; ++i) {
            const XMVECTOR u=axes[planeAxes[i][0]], v=axes[planeAxes[i][1]];
            const XMVECTOR normal=axes[planeAxes[i][2]];
            const float lo=length*0.22f, hi=length*0.43f;
            ImVec2 q[4]; XMVECTOR intersection;
            if (!project(pivot+u*lo+v*lo,q[0]) || !project(pivot+u*hi+v*lo,q[1]) ||
                !project(pivot+u*hi+v*hi,q[2]) || !project(pivot+u*lo+v*hi,q[3])) continue;
            const bool over=GizmoQuadHit(io.MousePos,q) && GizmoPlanePoint(io.MousePos,io.DisplaySize,
                XMMatrixInverse(nullptr,vp),pivot,normal,intersection);
            if (over) hovered=4+i;
            const bool active=over || (g_gizmoDragging && g_drag.axis==4+i);
            const ImU32 c=colors[planeAxes[i][2]];
            dl->AddQuadFilled(q[0],q[1],q[2],q[3],(c & 0x00ffffffu) | (active?0x99000000u:0x44000000u));
            dl->AddQuad(q[0],q[1],q[2],q[3],c,1.5f);
            if (active) dl->AddText(q[2],IM_COL32_WHITE,planeNames[i]);
        }
    }
    if (operation==2) {
        dl->AddRectFilled(ImVec2(center.x-6,center.y-6),ImVec2(center.x+6,center.y+6),IM_COL32_WHITE);
        if (fabsf(io.MousePos.x-center.x)<9 && fabsf(io.MousePos.y-center.y)<9) { hovered=3; dragDir=ImVec2(0,-1); }
    }
    if (sun) {
        ImVec2 end;
        if (project(pivot+SunDirection()*length*1.35f,end)) { dl->AddLine(center,end,IM_COL32(255,215,70,255),3); dl->AddCircleFilled(end,7,IM_COL32(255,215,70,255)); }
    }
    dl->AddText(ImVec2(center.x+12,center.y+12),IM_COL32_WHITE,sun?"Sun":operation==0?"Move":operation==1?"Rotate":"Scale");
    if (!g_looking && !io.WantCaptureMouse && hovered>=0 && ImGui::IsMouseClicked(0)) {
        g_drag={}; g_drag.selection=g_selection; g_drag.operation=operation; g_drag.axis=hovered;
        XMStoreFloat3(&g_drag.pivot,pivot); XMStoreFloat3(&g_drag.sun,SunDirection());
        g_drag.mouse=io.MousePos; g_drag.direction=dragDir; g_drag.worldPerPixel=worldPerPixel;
        g_drag.assetWorld=g_assetWorld;
        for(int i=0;i<3;++i) XMStoreFloat3(&g_drag.axes[i],axes[i]);
        g_drag.azimuth=g_directionalLight.azimuthDegrees;
        g_drag.elevation=g_directionalLight.elevationDegrees;
        if(operation==0 && hovered>=4) {
            const XMMATRIX inverse=XMMatrixInverse(nullptr,vp);
            XMVECTOR start;
            if (!GizmoPlanePoint(io.MousePos,io.DisplaySize,inverse,pivot,axes[planeAxes[hovered-4][2]],start)) return;
            XMStoreFloat4x4(&g_drag.inverseVP,inverse);
            XMStoreFloat3(&g_drag.planeStart,start);
            g_drag.viewport=io.DisplaySize;
        } else if(operation==0) {
            ImVec2 end;
            if(project(pivot+axes[hovered]*length,end)) {
                const float dx=end.x-center.x,dy=end.y-center.y;
                g_drag.worldPerPixel=length/std::max(12.0f,sqrtf(dx*dx+dy*dy));
            }
        }
        for(size_t i:indices) g_drag.original.emplace_back(i,g_renderer.EditorWorld(i));
        g_gizmoDragging=true;
    }
    if (!g_gizmoDragging) return;
    const float amount=(io.MousePos.x-g_drag.mouse.x)*g_drag.direction.x+(io.MousePos.y-g_drag.mouse.y)*g_drag.direction.y;
    const int axis=g_drag.axis;
    auto saveUndo = [&]() {
        if (g_drag.undoSaved) return;
        TransformUndo entry;
        entry.selection=g_drag.selection; entry.azimuth=g_drag.azimuth; entry.elevation=g_drag.elevation;
        entry.assetWorld=g_drag.assetWorld; entry.worlds=g_drag.original;
        PushUndo(std::move(entry)); g_drag.undoSaved=true;
    };
    if(sun) {
        if (!g_drag.undoSaved && fabsf(amount)<0.01f) return;
        saveUndo();
        SetSunDirection(XMVector3TransformNormal(XMLoadFloat3(&g_drag.sun),XMMatrixRotationAxis(axes[axis],amount*0.012f))); return;
    }
    XMMATRIX delta=XMMatrixIdentity();
    if(g_drag.operation==0 && axis>=4) {
        XMVECTOR point;
        const XMVECTOR normal=axes[planeAxes[axis-4][2]];
        if (!GizmoPlanePoint(io.MousePos,g_drag.viewport,XMLoadFloat4x4(&g_drag.inverseVP),
                            XMLoadFloat3(&g_drag.pivot),normal,point)) return;
        XMVECTOR movement=point-XMLoadFloat3(&g_drag.planeStart);
        movement-=normal*XMVectorGetX(XMVector3Dot(movement,normal));
        if (!g_drag.undoSaved && XMVectorGetX(XMVector3LengthSq(movement))<1e-12f) return;
        delta=XMMatrixTranslationFromVector(movement);
    } else if(g_drag.operation==0) delta=XMMatrixTranslationFromVector(axes[axis]*amount*g_drag.worldPerPixel);
    else {
        const XMVECTOR origin=XMLoadFloat3(&g_drag.pivot);
        XMMATRIX transform;
        if(g_drag.operation==1) transform=XMMatrixRotationAxis(axes[axis],amount*0.012f);
        else {
            const float scale=expf(std::max(-4.0f,std::min(4.0f,amount*0.012f)));
            const XMMATRIX basis(XMVectorSetW(axes[0],0), XMVectorSetW(axes[1],0), XMVectorSetW(axes[2],0), XMVectorSet(0,0,0,1));
            transform=XMMatrixTranspose(basis)*XMMatrixScaling(axis==0||axis==3?scale:1,axis==1||axis==3?scale:1,axis==2||axis==3?scale:1)*basis;
        }
        delta=XMMatrixTranslationFromVector(-origin)*transform*XMMatrixTranslationFromVector(origin);
    }
    if (axis<4 && !g_drag.undoSaved && fabsf(amount)<0.01f) return;
    saveUndo();
    if (g_drag.selection==-1) XMStoreFloat4x4(&g_assetWorld,XMLoadFloat4x4(&g_drag.assetWorld)*delta);
    for(const auto& entry:g_drag.original) {
        XMFLOAT4X4 world; XMStoreFloat4x4(&world,XMLoadFloat4x4(&entry.second)*delta);
        g_renderer.EditorSetWorld(entry.first,world);
    }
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
            SunAngleSlider("Azimuth", &g_directionalLight.azimuthDegrees, -180.0f, 180.0f, "%.1f deg");
            SunAngleSlider("Elevation", &g_directionalLight.elevationDegrees, -90.0f, 90.0f, "%.1f deg");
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
            ImGui::Combo("AO lighting", &g_solidAngle.indirectAOMode,
                "Legacy HDR multiply\0Indirect diffuse (scalar)\0Diffuse + Frostbite specular\0Bent diffuse\0Bent diffuse + Frostbite\0Bent normals (debug)\0Specular visibility (debug)\0");
            const bool wantsBent = g_solidAngle.indirectAOMode >= 3 && g_solidAngle.indirectAOMode <= 5;
            const bool indirectActive = g_solidAngle.indirectAOMode != 0 &&
                g_solidAngle.depthPrepass && g_solidAngle.enabled && g_solidAngle.fullCompute &&
                g_solidAngle.computeDenoiser && g_renderer.SupportsFullComputeAO() &&
                g_solidAngle.debugMode == 0 && (!wantsBent || g_renderer.SupportsBentAO());
            if (g_solidAngle.indirectAOMode != 0) {
                ImGui::TextColored(indirectActive ? ImVec4(0.3f,1.0f,0.3f,1.0f) : ImVec4(1.0f,0.4f,0.3f,1.0f),
                    "Indirect AO: %s", indirectActive ? "ACTIVE" : "INACTIVE (legacy fallback)");
                ImGui::TextDisabled("Requires depth prepass + full compute; legacy diagnostics Off");
                if (wantsBent && !g_renderer.SupportsBentAO()) ImGui::TextDisabled("RGBA8 bent UAV unavailable");
                if (indirectActive) ImGui::TextDisabled("HDR multiply bypassed; async optional");
            }
            const bool prepassActive = indirectActive || (
                g_solidAngle.depthPrepass &&
                g_solidAngle.enabled &&
                g_solidAngle.fullCompute &&
                g_solidAngle.computeDenoiser &&
                g_solidAngle.asyncCompute &&
                g_renderer.SupportsFullComputeAO() &&
                g_renderer.SupportsAsyncAO());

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
        if (g_ready && (ImGui::GetIO().WantCaptureMouse || g_gizmoDragging)) return 0; // click landed on the UI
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

                if (GetForegroundWindow() == hwnd && !ImGui::GetIO().WantCaptureKeyboard && !g_gizmoDragging) UpdateCamera(dt);

                g_renderer.BeginUI();
                g_numericEditing = false;
                DrawUI();
                DrawOutliner();
                if (ImGui::GetIO().KeyCtrl && !ImGui::GetIO().WantTextInput && !ImGui::IsAnyItemActive()) {
                    if (ImGui::IsKeyPressed(ImGuiKey_Z, false)) {
                        if (ImGui::GetIO().KeyShift) RedoTransform(); else UndoTransform();
                    } else if (ImGui::IsKeyPressed(ImGuiKey_Y, false)) RedoTransform();
                }
                DrawGizmo();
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
