// Scene and renderer UI state.
// Included in the application-private namespace in main.cpp.

// ---- Scene / UI state --------------------------------------------------------------------------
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
