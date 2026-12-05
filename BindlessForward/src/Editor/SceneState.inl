// Scene and renderer UI state.
// Included in the application-private namespace in main.cpp.

// ---- Scene / UI state --------------------------------------------------------------------------
// CPU picking data is retained once per mesh, not once per instance.
struct PickMesh
{
    std::vector<XMFLOAT3> positions;
    std::vector<uint32_t> indices;
    BoundingBox bounds;
};
std::vector<PickMesh> g_pickMeshes;
std::vector<size_t> g_pickDrawMeshes;
struct InspectorTexture
{
    uint32_t width, height;
    bool srgb;
};
std::vector<InspectorTexture> g_inspectorTextures;
std::vector<MaterialData> g_inspectorMaterials;
std::vector<int> g_inspectorDrawMaterials;
bool g_gizmoConsumedClick = false;
bool g_outlineEnabled = true;
bool g_openRequested = false; // set by UI, handled outside the ImGui frame
bool g_demoRequested = false;
std::string g_sceneName = "Demo scene";
std::string g_status; // last error shown in the UI
size_t g_triangles = 0, g_draws = 0;
DirectionalLightSettings g_directionalLight{};
ShadowSettings g_shadows{};
SolidAngleSettings g_solidAngle{};
bool g_acesEnabled = true;
float g_exposureEV = 0.0f;
