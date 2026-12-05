// Right-side scene outliner and transform controls.
// Included in the application-private namespace in main.cpp.

// Shaded orthographic preview of the selected primitive in its current transform.
void DrawMeshPreview(const PickMesh& mesh, size_t draw)
{
    static float yaw = 0.65f, pitch = 0.35f;
    const float width = std::max(40.0f, ImGui::GetContentRegionAvail().x);
    const float height = 180.0f;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##meshPreview", ImVec2(width, height));
    if (ImGui::IsItemActive())
    {
        yaw += ImGui::GetIO().MouseDelta.x * 0.012f;
        pitch = std::max(-1.5f, std::min(1.5f, pitch + ImGui::GetIO().MouseDelta.y * 0.012f));
    }
    ImDrawList* list = ImGui::GetWindowDrawList();
    const ImVec2 end(origin.x + width, origin.y + height);
    list->AddRectFilled(origin, end, IM_COL32(22, 25, 30, 255));
    list->PushClipRect(origin, end, true);

    const XMFLOAT4X4 world = g_renderer.EditorWorld(draw);
    const XMMATRIX transform = XMLoadFloat4x4(&world);
    const XMMATRIX rotation = XMMatrixRotationRollPitchYaw(pitch, yaw, 0.0f);
    const XMVECTOR center = XMLoadFloat3(&mesh.bounds.Center);
    std::vector<XMFLOAT3> points(mesh.positions.size());
    float radius = 0.0f;
    for (size_t i = 0; i < points.size(); ++i)
    {
        const XMVECTOR local = XMLoadFloat3(&mesh.positions[i]) - center;
        const XMVECTOR p = XMVector3TransformNormal(local, transform);
        radius = std::max(radius, XMVectorGetX(XMVector3Length(p)));
        XMStoreFloat3(&points[i], XMVector3TransformNormal(p, rotation));
    }
    const float scale = std::min(width, height) * 0.45f / std::max(radius, 1e-6f);
    auto project = [&](const XMFLOAT3& p)
    {
        return ImVec2(origin.x + width * 0.5f + p.x * scale,
                      origin.y + height * 0.5f - p.y * scale);
    };
    struct PreviewTriangle { uint32_t a, b, c; float depth; ImU32 color; };
    std::vector<PreviewTriangle> faces;
    const size_t triangles = mesh.indices.size() / 3;
    // Do not sample disconnected triangles: that creates holes in the silhouette.
    // For very large primitives, show statistics instead of flooding ImGui.
    if (triangles <= 50000)
    {
        faces.reserve(triangles);
        for (size_t t = 0; t < triangles; ++t)
        {
            const uint32_t a = mesh.indices[t * 3], b = mesh.indices[t * 3 + 1], c = mesh.indices[t * 3 + 2];
            if (a >= points.size() || b >= points.size() || c >= points.size())
                continue;
            const XMVECTOR pa = XMLoadFloat3(&points[a]);
            const XMVECTOR normal = XMVector3Cross(XMLoadFloat3(&points[b]) - pa, XMLoadFloat3(&points[c]) - pa);
            const float length = XMVectorGetX(XMVector3Length(normal));
            if (length <= 1e-12f)
                continue;
            const float light = std::abs(XMVectorGetZ(normal)) / length;
            const int shade = int(65.0f + 150.0f * light);
            faces.push_back({a, b, c, (points[a].z + points[b].z + points[c].z) / 3.0f,
                             IM_COL32(shade * 3 / 4, shade * 9 / 10, shade, 255)});
        }
        // Orthographic camera looks along +Z: paint distant triangles first.
        std::sort(faces.begin(), faces.end(), [](const PreviewTriangle& a, const PreviewTriangle& b)
        {
            return a.depth > b.depth;
        });
        for (const PreviewTriangle& face : faces)
            list->AddTriangleFilled(project(points[face.a]), project(points[face.b]), project(points[face.c]), face.color);
    }
    else
        list->AddText(ImVec2(origin.x + 8, origin.y + 8), IM_COL32(200, 200, 200, 255), "Preview: mesh too dense");
    list->PopClipRect();
    ImGui::TextDisabled("Drag to orbit | Shaded preview");
}

void DrawInspectorTexture(const char* label, int index, bool redOnly = false)
{
    ImGui::TextUnformatted(label);
    if (index < 0 || size_t(index) >= g_inspectorTextures.size())
    {
        ImGui::TextDisabled("Default texture");
        return;
    }
    const InspectorTexture& texture = g_inspectorTextures[size_t(index)];
    ImGui::TextDisabled("#%d | %u x %u | %s", index, texture.width, texture.height,
                        texture.srgb ? "sRGB" : "Linear");
    const auto desc = g_renderer.EditorTextureDesc(size_t(index));
    const char* format = "RGBA8";
    switch (desc.Format)
    {
    case DXGI_FORMAT_BC7_UNORM_SRGB: format = "BC7 sRGB"; break;
    case DXGI_FORMAT_BC7_UNORM: format = "BC7"; break;
    case DXGI_FORMAT_BC5_UNORM: format = "BC5"; break;
    case DXGI_FORMAT_BC4_UNORM: format = "BC4"; break;
    default: break;
    }
    ImGui::TextDisabled("%s | %u mips", format, unsigned(desc.MipLevels));
    const bool bc = desc.Format == DXGI_FORMAT_BC4_UNORM || desc.Format == DXGI_FORMAT_BC5_UNORM ||
                    desc.Format == DXGI_FORMAT_BC7_UNORM || desc.Format == DXGI_FORMAT_BC7_UNORM_SRGB;
    uint64_t bytes = 0, original = 0;
    for (unsigned level = 0; level < desc.MipLevels; ++level)
    {
        const uint64_t w = std::max<uint64_t>(1, desc.Width >> level);
        const uint64_t h = std::max<uint64_t>(1, uint64_t(desc.Height) >> level);
        original += w * h * 4;
        bytes += bc ? ((w + 3) / 4) * ((h + 3) / 4) *
                      (desc.Format == DXGI_FORMAT_BC4_UNORM ? 8 : 16) : w * h * 4;
    }
    ImGui::TextDisabled("%.2f MiB (%.2f MiB RGBA8)", double(bytes) / 1048576.0,
                        double(original) / 1048576.0);
    const UINT64 handle = g_renderer.EditorTextureHandle(size_t(index), redOnly);
    if (!handle && redOnly)
        ImGui::TextDisabled("No spare descriptor for channel preview");
    if (handle && texture.width && texture.height)
    {
        const float scale = 96.0f / float(std::max(texture.width, texture.height));
        ImGui::Image(ImTextureID(handle), ImVec2(texture.width * scale, texture.height * scale));
    }
}

void DrawSelectionInspector()
{
    if (g_selection < -1 || g_inspectorDrawMaterials.empty())
        return;
    static int assetPrimitive = 1;
    size_t draw = 0;
    if (g_selection == -1)
    {
        if (g_inspectorDrawMaterials.size() < 2)
            return;
        assetPrimitive = std::max(1, std::min(assetPrimitive, int(g_inspectorDrawMaterials.size()) - 1));
        ImGui::SliderInt("Inspect primitive", &assetPrimitive, 1, int(g_inspectorDrawMaterials.size()) - 1);
        draw = size_t(assetPrimitive);
    }
    else
        draw = size_t(g_selection);
    if (draw >= g_pickDrawMeshes.size() || draw >= g_inspectorDrawMaterials.size())
        return;
    const size_t meshIndex = g_pickDrawMeshes[draw];
    if (meshIndex >= g_pickMeshes.size())
        return;
    const PickMesh& mesh = g_pickMeshes[meshIndex];
    ImGui::Separator();
    if (ImGui::CollapsingHeader("Mesh", ImGuiTreeNodeFlags_DefaultOpen))
    {
        ImGui::Text("Mesh #%zu | Primitive #%zu", meshIndex, draw);
        ImGui::Text("Vertices: %zu", mesh.positions.size());
        ImGui::Text("Triangles: %zu", mesh.indices.size() / 3);
        if (!mesh.positions.empty())
            DrawMeshPreview(mesh, draw);
    }
    const int materialIndex = g_inspectorDrawMaterials[draw];
    if (materialIndex < 0 || size_t(materialIndex) >= g_inspectorMaterials.size())
        return;
    const MaterialData& material = g_inspectorMaterials[size_t(materialIndex)];
    if (ImGui::CollapsingHeader("Material", ImGuiTreeNodeFlags_DefaultOpen))
    {
        ImGui::Text("Material #%d", materialIndex);
        ImGui::TextWrapped("%s", material.name.empty() ? "Unnamed material" : material.name.c_str());
        ImGui::TextDisabled("Imported parameters (read only)");
        const auto& color = material.baseColorFactor;
        ImGui::ColorButton("##baseColor", ImVec4(color.x, color.y, color.z, color.w));
        ImGui::Text("Base RGBA: %.2f %.2f %.2f %.2f", color.x, color.y, color.z, color.w);
        ImGui::Text("Metallic: %.3f", material.metallicFactor);
        ImGui::Text("Roughness: %.3f", material.roughnessFactor);
        ImGui::Text("Normal scale: %.3f", material.normalScale);
        ImGui::Text("Occlusion strength: %.3f", material.occlusionStrength);
        ImGui::Text("Emissive: %.2f %.2f %.2f", material.emissiveFactor.x, material.emissiveFactor.y, material.emissiveFactor.z);
        ImGui::Text("Alpha: %s", material.alphaMode == MaterialAlphaMode::Blend ? "Blend" :
                    material.alphaMode == MaterialAlphaMode::Mask ? "Mask" : "Opaque");
        ImGui::Text("Alpha cutoff: %.3f", material.alphaCutoff);
        if (ImGui::TreeNode("Textures"))
        {
            DrawInspectorTexture("Base color", material.baseColorTexture);
            DrawInspectorTexture("Metallic / roughness (B / G)", material.metallicRoughnessTexture);
            DrawInspectorTexture("Normal", material.normalTexture);
            DrawInspectorTexture("Occlusion (R)", material.occlusionTexture, true);
            DrawInspectorTexture("Emissive", material.emissiveTexture);
            ImGui::TreePop();
        }
    }
}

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
        ImGui::Checkbox("Selection outline", &g_outlineEnabled);
        ImGui::TextWrapped("Click scene: select asset. Shift-click: primitive.");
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
            DrawSelectionInspector();
        }
    }
    ImGui::End();
}
