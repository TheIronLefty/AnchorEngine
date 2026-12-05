// Scene import, replacement and file selection.
// Included in the application-private namespace in main.cpp.

std::string Utf8(const std::wstring& w)
{
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

// Demo scene, or ground plane + all meshes/materials from the imported glTF scene.
void ApplyScene(const ModelData* imported, const std::string& name)
{
    ModelData md = procedural::MakeDemoScene();
    if (imported)
    {
        md.nodes.erase(md.nodes.begin() + 1, md.nodes.end()); // keep only the ground plane

        const int meshBase = static_cast<int>(md.meshes.size());
        const int materialBase = static_cast<int>(md.materials.size());
        const int textureBase = static_cast<int>(md.textures.size());
        md.textures.insert(md.textures.end(), imported->textures.begin(), imported->textures.end());

        for (MaterialData material : imported->materials)
        {
            auto offsetTexture = [&](int& index)
            {
                if (index >= 0)
                    index += textureBase;
            };
            offsetTexture(material.baseColorTexture);
            offsetTexture(material.metallicRoughnessTexture);
            offsetTexture(material.normalTexture);
            offsetTexture(material.emissiveTexture);
            offsetTexture(material.occlusionTexture);
            md.materials.push_back(material);
        }
        md.meshes.insert(md.meshes.end(), imported->meshes.begin(), imported->meshes.end());
        for (NodeData node : imported->nodes)
        {
            node.mesh += meshBase;
            node.material += materialBase;
            md.nodes.push_back(node);
        }
    }
    g_triangles = 0;
    for (const NodeData& n : md.nodes)
        g_triangles += md.meshes[n.mesh].indices.size() / 3;
    g_draws = md.nodes.size();

    g_renderer.LoadModel(md); // exceptions here are fatal (handled in wWinMain)
    g_inspectorMaterials = md.materials;
    g_inspectorTextures.clear();
    g_inspectorDrawMaterials.clear();
    for (const TextureData& texture : md.textures)
        g_inspectorTextures.push_back({texture.width, texture.height, texture.srgb});
    for (const NodeData& node : md.nodes)
        g_inspectorDrawMaterials.push_back(node.material);
    g_pickMeshes.clear();
    g_pickMeshes.resize(md.meshes.size());
    g_pickDrawMeshes.clear();
    for (const NodeData& node : md.nodes)
    {
        const size_t meshIndex = size_t(node.mesh);
        g_pickDrawMeshes.push_back(meshIndex);
        PickMesh& pick = g_pickMeshes[meshIndex];
        if (!pick.positions.empty())
            continue;
        MeshData& mesh = md.meshes[meshIndex];
        for (const Vertex& vertex : mesh.vertices)
            pick.positions.push_back(vertex.pos);
        pick.indices = std::move(mesh.indices);
        if (!pick.positions.empty())
            BoundingBox::CreateFromPoints(pick.bounds, pick.positions.size(),
                                          pick.positions.data(), sizeof(XMFLOAT3));
    }
    g_sceneName = name;
    g_hasImported = imported != nullptr;
    g_undo.clear();
    g_redo.clear();
    g_numericEditing = false;
    XMVECTOR center = XMVectorZero();
    if (g_hasImported && g_renderer.EditorDrawCount() > 1)
    {
        for (size_t i = 1; i < g_renderer.EditorDrawCount(); ++i)
        {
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
    if (!procedural::LoadGltf(path, imported, &error))
    {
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
    OPENFILENAMEW ofn = {sizeof(ofn)};
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"glTF 2.0 (*.gltf;*.glb)\0*.gltf;*.glb\0All files (*.*)\0*.*\0\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"Open glTF / GLB";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn))
        return false;
    out = buf;
    return true;
}
