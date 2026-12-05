// Editor selection, undo and redo snapshots.
// Included in the application-private namespace in main.cpp.

// -3 = nothing, -2 = sun, -1 = imported asset group, >=0 = primitive.
int g_selection = -3;
int g_operation = 0; // translate / rotate / scale
bool g_gizmoDragging = false;
bool g_localGizmo = false;
bool g_numericEditing = false;
bool g_hasImported = false;
XMFLOAT4X4 g_assetWorld{}; // editor group transform; origin is initial group center
struct TransformUndo
{
    int selection = -3;
    float azimuth = 0, elevation = 0;
    XMFLOAT4X4 assetWorld{};
    std::vector<std::pair<size_t, XMFLOAT4X4>> worlds;
};
std::vector<TransformUndo> g_undo, g_redo;
void PushHistory(std::vector<TransformUndo>& history, TransformUndo entry)
{
    if (history.size() >= 128)
        history.erase(history.begin());
    history.push_back(std::move(entry));
}
void PushUndo(TransformUndo entry)
{
    PushHistory(g_undo, std::move(entry));
    g_redo.clear();
}
void ExchangeHistory(std::vector<TransformUndo>& from, std::vector<TransformUndo>& to)
{
    if (from.empty() || g_gizmoDragging || g_numericEditing)
        return;
    TransformUndo entry = std::move(from.back());
    from.pop_back();
    TransformUndo inverse;
    inverse.selection = entry.selection;
    inverse.azimuth = g_directionalLight.azimuthDegrees;
    inverse.elevation = g_directionalLight.elevationDegrees;
    inverse.assetWorld = g_assetWorld;
    if (entry.selection == -2)
    {
        g_directionalLight.azimuthDegrees = entry.azimuth;
        g_directionalLight.elevationDegrees = entry.elevation;
    }
    else
    {
        for (const auto& w : entry.worlds)
        {
            inverse.worlds.emplace_back(w.first, g_renderer.EditorWorld(w.first));
            g_renderer.EditorSetWorld(w.first, w.second);
        }
        g_assetWorld = entry.assetWorld;
    }
    PushHistory(to, std::move(inverse));
    g_selection = entry.selection;
}
void UndoTransform()
{
    ExchangeHistory(g_undo, g_redo);
}
void RedoTransform()
{
    ExchangeHistory(g_redo, g_undo);
}
