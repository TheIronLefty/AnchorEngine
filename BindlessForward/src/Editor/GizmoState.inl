// Gizmo drag state, selected objects and sun orientation.
// Included in the application-private namespace in main.cpp.

// Dependency-free world-space gizmo, drawn in ImGui over the render viewport.
struct GizmoDrag
{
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
    if (g_selection == -1 && g_hasImported)
    {
        for (size_t i = 1; i < count; ++i)
            indices.push_back(i);
    }
    else if (g_selection >= 0 && size_t(g_selection) < count)
    {
        indices.push_back(size_t(g_selection));
    }
    return indices;
}

XMVECTOR SunDirection()
{
    const float a = XMConvertToRadians(g_directionalLight.azimuthDegrees);
    const float e = XMConvertToRadians(g_directionalLight.elevationDegrees);
    return XMVectorSet(cosf(e) * sinf(a), sinf(e), cosf(e) * cosf(a), 0);
}

void SetSunDirection(FXMVECTOR direction)
{
    XMFLOAT3 d;
    XMStoreFloat3(&d, XMVector3Normalize(direction));
    g_directionalLight.azimuthDegrees = XMConvertToDegrees(atan2f(d.x, d.z));
    g_directionalLight.elevationDegrees = XMConvertToDegrees(asinf(std::max(-1.0f, std::min(1.0f, d.y))));
}
