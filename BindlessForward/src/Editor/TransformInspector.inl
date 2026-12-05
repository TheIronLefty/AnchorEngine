// Editable world-space transforms and sun-angle undo.
// Included in the application-private namespace in main.cpp.

// Numerical values are absolute world TRS. Local mode affects gizmo axes only.
void DisplayTransform(XMFLOAT4X4 world)
{
    ImGui::PushID(g_selection);
    float pos[3] = {world._41, world._42, world._43};
    XMVECTOR scale, rotation, translation;
    const bool trs = XMMatrixDecompose(&scale, &rotation, &translation, XMLoadFloat4x4(&world));
    static ImGuiID saved = 0;
    auto edit = [&](const char* label, float* value, float speed, int kind)
    {
        ImGui::TextUnformatted(label);
        ImGui::PushID(label);
        bool changed = false;
        ImGuiID id = 0;
        bool ended = false;
        const float width =
            std::max(20.0f, (ImGui::GetContentRegionAvail().x - 2 * ImGui::GetStyle().ItemSpacing.x) / 3);
        for (int component = 0; component < 3; ++component)
        {
            if (component)
                ImGui::SameLine();
            ImGui::PushID(component);
            ImGui::SetNextItemWidth(width);
            const ImGuiID field = ImGui::GetID("##value");
            const bool modified = ImGui::DragFloat("##value", &value[component], speed, 0.0f, 0.0f,
                                                   component == 0   ? "X %.3f"
                                                   : component == 1 ? "Y %.3f"
                                                                    : "Z %.3f");
            if (ImGui::IsItemActivated())
                saved = 0;
            if (modified)
            {
                changed = true;
                id = field;
            }
            g_numericEditing |= ImGui::IsItemActive();
            if (ImGui::IsItemDeactivated() && (saved == field || modified))
                ended = true;
            ImGui::PopID();
        }
        ImGui::PopID();
        if (changed && std::isfinite(value[0]) && std::isfinite(value[1]) && std::isfinite(value[2]))
        {
            XMMATRIX oldWorld = XMLoadFloat4x4(&world);
            XMMATRIX newWorld = oldWorld;
            if (kind == 0)
                newWorld.r[3] = XMVectorSet(value[0], value[1], value[2], 1);
            else if (kind == 1)
                newWorld =
                    XMMatrixScalingFromVector(scale) *
                    XMMatrixRotationRollPitchYaw(XMConvertToRadians(value[0]), XMConvertToRadians(value[1]),
                                                 XMConvertToRadians(value[2])) *
                    XMMatrixTranslationFromVector(translation);
            else
            {
                // Avoid singular transforms; retain negative scale when explicitly entered.
                for (int i = 0; i < 3; ++i)
                    if (fabsf(value[i]) < 0.001f)
                        value[i] = value[i] < 0 ? -0.001f : 0.001f;
                newWorld = XMMatrixScaling(value[0], value[1], value[2]) *
                           XMMatrixRotationQuaternion(rotation) * XMMatrixTranslationFromVector(translation);
            }
            const float det = XMVectorGetX(XMMatrixDeterminant(oldWorld));
            const auto indices = SelectedDraws();
            if (!indices.empty() && (g_selection != -1 || (std::isfinite(det) && fabsf(det) > 1e-12f)))
            {
                if (saved != id)
                {
                    TransformUndo entry;
                    entry.selection = g_selection;
                    entry.assetWorld = g_assetWorld;
                    for (size_t i : indices)
                        entry.worlds.emplace_back(i, g_renderer.EditorWorld(i));
                    PushUndo(std::move(entry));
                    saved = id;
                }
                if (g_selection == -1)
                {
                    const XMMATRIX delta = XMMatrixInverse(nullptr, oldWorld) * newWorld;
                    XMStoreFloat4x4(&g_assetWorld, newWorld);
                    for (size_t i : indices)
                    {
                        const auto previous = g_renderer.EditorWorld(i);
                        XMFLOAT4X4 next;
                        XMStoreFloat4x4(&next, XMLoadFloat4x4(&previous) * delta);
                        g_renderer.EditorSetWorld(i, next);
                    }
                }
                else
                {
                    XMFLOAT4X4 next;
                    XMStoreFloat4x4(&next, newWorld);
                    g_renderer.EditorSetWorld(indices.front(), next);
                }
            }
        }
        if (ended)
            saved = 0;
    };
    // Work on a snapshot: only one field can be actively edited at a time.
    edit("Position", pos, 0.01f, 0);
    if (trs)
    {
        XMFLOAT3 sc;
        XMStoreFloat3(&sc, scale);
        XMFLOAT4X4 r;
        XMStoreFloat4x4(&r, XMMatrixRotationQuaternion(rotation));
        const float pitch = asinf(std::max(-1.0f, std::min(1.0f, -r._32)));
        const bool singular = fabsf(cosf(pitch)) < 1e-4f;
        float angles[3] = {XMConvertToDegrees(pitch),
                           XMConvertToDegrees(singular ? atan2f(-r._13, r._11) : atan2f(r._31, r._33)),
                           XMConvertToDegrees(singular ? 0.0f : atan2f(r._12, r._22))};
        float scales[3] = {sc.x, sc.y, sc.z};
        edit("Rotation (deg)", angles, 0.25f, 1);
        edit("Scale", scales, 0.01f, 2);
    }
    else
        ImGui::TextWrapped("Rotation / scale unavailable: matrix contains shear.");
    ImGui::PopID();
}

void SunAngleSlider(const char* label, float* value, float lo, float hi, const char* format = "%.1f deg")
{
    const float azimuth = g_directionalLight.azimuthDegrees, elevation = g_directionalLight.elevationDegrees;
    const bool changed = ImGui::SliderFloat(label, value, lo, hi, format);
    g_numericEditing |= ImGui::IsItemActive();
    // One undo record per slider interaction, even if it takes multiple frames.
    static ImGuiID saved = 0;
    const ImGuiID id = ImGui::GetID(label);
    if (ImGui::IsItemActivated())
        saved = 0;
    if (changed && saved != id)
    {
        TransformUndo entry;
        entry.selection = -2;
        entry.azimuth = azimuth;
        entry.elevation = elevation;
        PushUndo(std::move(entry));
        saved = id;
    }
    if (ImGui::IsItemDeactivated() && saved == id)
        saved = 0;
}
