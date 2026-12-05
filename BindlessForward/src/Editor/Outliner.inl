// Right-side scene outliner and transform controls.
// Included in the application-private namespace in main.cpp.

void DrawOutliner()
{
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float width = std::min(300.0f * ImGui::GetIO().FontGlobalScale, display.x * 0.45f);
    ImGui::SetNextWindowPos(ImVec2(display.x - width - 10, 10), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(width, std::max(100.0f, display.y - 20)), ImGuiCond_Always);
    if (ImGui::Begin("Outliner", nullptr,
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings))
    {
        auto select = [](const char* name, int id)
        {
            if (ImGui::Selectable(name, g_selection == id))
            {
                g_selection = id;
                g_gizmoDragging = false;
            }
        };
        select("Sun / Directional light", -2);
        if (g_hasImported)
        {
            select(g_sceneName.c_str(), -1);
            if (ImGui::TreeNode("Imported mesh primitives"))
            {
                for (size_t i = 1; i < g_renderer.EditorDrawCount(); ++i)
                {
                    ImGui::PushID(int(i));
                    const std::string name = "Primitive " + std::to_string(i);
                    select(name.c_str(), int(i));
                    ImGui::PopID();
                }
                ImGui::TreePop();
            }
            select("Ground plane", 0);
        }
        else
        {
            for (size_t i = 0; i < g_renderer.EditorDrawCount(); ++i)
            {
                ImGui::PushID(int(i));
                const std::string name = "Demo primitive " + std::to_string(i);
                select(name.c_str(), int(i));
                ImGui::PopID();
            }
        }
        if (ImGui::Button("Deselect"))
        {
            g_selection = -3;
            g_gizmoDragging = false;
        }
        ImGui::SameLine();
        if (ImGui::Button("Undo (Ctrl+Z)"))
            UndoTransform();
        ImGui::SameLine();
        if (ImGui::Button("Redo"))
            RedoTransform();
        ImGui::Separator();
        if (g_selection == -2)
        {
            ImGui::TextUnformatted("Sun rotation (world)");
            SunAngleSlider("Azimuth##editor", &g_directionalLight.azimuthDegrees, -180, 180);
            SunAngleSlider("Elevation##editor", &g_directionalLight.elevationDegrees, -90, 90);
            ImGui::TextWrapped("Directional lights have no position or scale.");
        }
        else if (g_selection != -3)
        {
            ImGui::TextUnformatted("World transform (editable)");
            ImGui::RadioButton("World", !g_localGizmo);
            if (ImGui::IsItemClicked())
                g_localGizmo = false;
            ImGui::SameLine();
            ImGui::RadioButton("Local", g_localGizmo);
            if (ImGui::IsItemClicked())
                g_localGizmo = true;
            ImGui::RadioButton("Move", &g_operation, 0);
            ImGui::SameLine();
            ImGui::RadioButton("Rotate", &g_operation, 1);
            ImGui::SameLine();
            ImGui::RadioButton("Scale", &g_operation, 2);
            if (g_selection == -1)
                DisplayTransform(g_assetWorld);
            else if (g_selection >= 0 && size_t(g_selection) < g_renderer.EditorDrawCount())
                DisplayTransform(g_renderer.EditorWorld(size_t(g_selection)));
            ImGui::TextWrapped(
                "Drag an axis or XY/XZ/YZ plane. Ctrl-click a value to type. Ctrl+Shift+Z / Ctrl+Y: redo.");
        }
    }
    ImGui::End();
}
