// Axis/plane picking and world/local transform gizmos.
// Included in the application-private namespace in main.cpp.

float GizmoSegmentDistance(ImVec2 p, ImVec2 a, ImVec2 b)
{
    const float x = b.x - a.x, y = b.y - a.y;
    const float t =
        std::max(0.0f, std::min(1.0f, ((p.x - a.x) * x + (p.y - a.y) * y) / std::max(x * x + y * y, 1e-6f)));
    const float dx = p.x - a.x - t * x, dy = p.y - a.y - t * y;
    return sqrtf(dx * dx + dy * dy);
}

// Intersect the mouse ray with the fixed world-space translation plane.
bool GizmoPlanePoint(ImVec2 mouse, ImVec2 viewport, FXMMATRIX inverseVP, FXMVECTOR pivot, GXMVECTOR normal,
                     XMVECTOR& point)
{
    const float x = 2.0f * mouse.x / viewport.x - 1.0f;
    const float y = 1.0f - 2.0f * mouse.y / viewport.y;
    const XMVECTOR nearP = XMVector3TransformCoord(XMVectorSet(x, y, 0, 1), inverseVP);
    const XMVECTOR farP = XMVector3TransformCoord(XMVectorSet(x, y, 1, 1), inverseVP);
    const XMVECTOR dir = XMVector3Normalize(farP - nearP);
    const float denom = XMVectorGetX(XMVector3Dot(dir, normal));
    if (fabsf(denom) < 0.04f)
        return false;
    const float t = XMVectorGetX(XMVector3Dot(pivot - nearP, normal)) / denom;
    if (t < 0 || !std::isfinite(t))
        return false;
    point = nearP + dir * t;
    return true;
}

bool GizmoQuadHit(ImVec2 p, const ImVec2* q)
{
    float area = 0;
    bool pos = false, neg = false;
    for (int i = 0; i < 4; ++i)
    {
        const ImVec2 a = q[i], b = q[(i + 1) % 4];
        const float side = (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
        pos |= side > 0;
        neg |= side < 0;
        area += a.x * b.y - a.y * b.x;
    }
    return fabsf(area) > 40.0f && !(pos && neg);
}

void DrawGizmo()
{
    ImGuiIO& io = ImGui::GetIO();
    if (!io.MouseDown[0] || g_looking || g_drag.selection != g_selection)
        g_gizmoDragging = false;
    if (g_selection == -3 || io.DisplaySize.x < 1 || io.DisplaySize.y < 1)
        return;
    const bool sun = g_selection == -2;
    const int operation = sun ? 1 : g_operation;
    const auto indices = SelectedDraws();
    if (!sun && indices.empty())
        return;
    const XMVECTOR eye = XMLoadFloat3(&g_cam.pos);
    const XMVECTOR forward = g_cam.Forward();
    const XMMATRIX view = XMMatrixLookToLH(eye, forward, XMVectorSet(0, 1, 0, 0));
    const XMMATRIX vp =
        view * XMMatrixPerspectiveFovLH(XM_PIDIV4, io.DisplaySize.x / io.DisplaySize.y, 0.1f, 300.0f);
    XMVECTOR pivot = XMVectorZero();
    if (sun)
    {
        // Camera-relative handle, independent of the actual light position.
        pivot = eye + forward * 5.0f +
                XMVector3Normalize(XMVector3Cross(XMVectorSet(0, 1, 0, 0), forward)) * 1.0f;
    }
    else if (g_selection == -1)
    {
        pivot = XMLoadFloat4x4(&g_assetWorld).r[3];
    }
    else
    {
        for (size_t i : indices)
        {
            const auto c = g_renderer.EditorCenter(i);
            pivot += XMLoadFloat3(&c);
        }
        pivot /= float(indices.size());
    }
    if (g_gizmoDragging && g_drag.operation != 0)
        pivot = XMLoadFloat3(&g_drag.pivot);
    auto project = [&](FXMVECTOR p, ImVec2& screen)
    {
        XMFLOAT4 clip;
        XMStoreFloat4(&clip, XMVector4Transform(XMVectorSetW(p, 1), vp));
        if (clip.w <= 0.1f || clip.z < 0 || clip.z > clip.w)
            return false;
        screen = ImVec2((clip.x / clip.w * 0.5f + 0.5f) * io.DisplaySize.x,
                        (0.5f - clip.y / clip.w * 0.5f) * io.DisplaySize.y);
        return true;
    };
    ImVec2 center;
    if (!project(pivot, center))
    {
        g_gizmoDragging = false;
        return;
    }
    const float depth = XMVectorGetX(XMVector3Dot(pivot - eye, forward));
    const float worldPerPixel = 2.0f * depth * tanf(XM_PIDIV4 * 0.5f) / io.DisplaySize.y;
    const float length = worldPerPixel * 84.0f;
    XMVECTOR axes[3] = {XMVectorSet(1, 0, 0, 0), XMVectorSet(0, 1, 0, 0), XMVectorSet(0, 0, 1, 0)};
    if (g_gizmoDragging)
    {
        for (int i = 0; i < 3; ++i)
            axes[i] = XMLoadFloat3(&g_drag.axes[i]);
    }
    else if (g_localGizmo && !sun)
    {
        const auto world = g_selection == -1 ? g_assetWorld : g_renderer.EditorWorld(indices.front());
        XMVECTOR sc, q, tr;
        if (XMMatrixDecompose(&sc, &q, &tr, XMLoadFloat4x4(&world)))
        {
            for (int i = 0; i < 3; ++i)
                axes[i] = XMVector3Rotate(axes[i], q);
        }
    }
    const ImU32 colors[3] = {IM_COL32(245, 80, 80, 255), IM_COL32(80, 230, 110, 255),
                             IM_COL32(85, 150, 255, 255)};
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    int hovered = -1;
    float nearest = 10.0f;
    ImVec2 dragDir{};
    auto hit = [&](int axis, ImVec2 a, ImVec2 b)
    {
        const float dx = b.x - a.x, dy = b.y - a.y, len = sqrtf(dx * dx + dy * dy);
        if (len < 2)
            return;
        const float dist = GizmoSegmentDistance(io.MousePos, a, b);
        if (dist < nearest)
        {
            nearest = dist;
            hovered = axis;
            dragDir = ImVec2(dx / len, dy / len);
        }
    };
    for (int i = 0; i < 3; ++i)
    {
        if (operation == 1)
        {
            const XMVECTOR u = axes[(i + 1) % 3], v = axes[(i + 2) % 3];
            for (int j = 0; j < 64; ++j)
            {
                const float a = float(j) * XM_2PI / 64, b = float(j + 1) * XM_2PI / 64;
                ImVec2 p, q;
                if (project(pivot + (u * cosf(a) + v * sinf(a)) * length, p) &&
                    project(pivot + (u * cosf(b) + v * sinf(b)) * length, q))
                {
                    dl->AddLine(p, q, colors[i], 2.5f);
                    hit(i, p, q);
                }
            }
        }
        else
        {
            ImVec2 end;
            if (!project(pivot + axes[i] * length, end))
                continue;
            dl->AddLine(center, end, colors[i], 3.0f);
            if (operation == 2)
                dl->AddRectFilled(ImVec2(end.x - 5, end.y - 5), ImVec2(end.x + 5, end.y + 5), colors[i]);
            else
                dl->AddCircleFilled(end, 5, colors[i]);
            dl->AddText(ImVec2(end.x + 6, end.y - 7), colors[i], i == 0 ? "X" : i == 1 ? "Y" : "Z");
            // Exclude the center to make overlapping axis handles easier to select.
            hit(i, ImVec2(center.x + (end.x - center.x) * 0.18f, center.y + (end.y - center.y) * 0.18f), end);
        }
    }
    // Plane handles 4..6: XY, XZ, YZ. Normal axis is the unused axis.
    const int planeAxes[3][3] = {{0, 1, 2}, {0, 2, 1}, {1, 2, 0}};
    const char* planeNames[3] = {"XY", "XZ", "YZ"};
    if (operation == 0)
    {
        for (int i = 0; i < 3; ++i)
        {
            const XMVECTOR u = axes[planeAxes[i][0]], v = axes[planeAxes[i][1]];
            const XMVECTOR normal = axes[planeAxes[i][2]];
            const float lo = length * 0.22f, hi = length * 0.43f;
            ImVec2 q[4];
            XMVECTOR intersection;
            if (!project(pivot + u * lo + v * lo, q[0]) || !project(pivot + u * hi + v * lo, q[1]) ||
                !project(pivot + u * hi + v * hi, q[2]) || !project(pivot + u * lo + v * hi, q[3]))
                continue;
            const bool over = GizmoQuadHit(io.MousePos, q) &&
                              GizmoPlanePoint(io.MousePos, io.DisplaySize, XMMatrixInverse(nullptr, vp),
                                              pivot, normal, intersection);
            if (over)
                hovered = 4 + i;
            const bool active = over || (g_gizmoDragging && g_drag.axis == 4 + i);
            const ImU32 c = colors[planeAxes[i][2]];
            dl->AddQuadFilled(q[0], q[1], q[2], q[3],
                              (c & 0x00ffffffu) | (active ? 0x99000000u : 0x44000000u));
            dl->AddQuad(q[0], q[1], q[2], q[3], c, 1.5f);
            if (active)
                dl->AddText(q[2], IM_COL32_WHITE, planeNames[i]);
        }
    }
    if (operation == 2)
    {
        dl->AddRectFilled(ImVec2(center.x - 6, center.y - 6), ImVec2(center.x + 6, center.y + 6),
                          IM_COL32_WHITE);
        if (fabsf(io.MousePos.x - center.x) < 9 && fabsf(io.MousePos.y - center.y) < 9)
        {
            hovered = 3;
            dragDir = ImVec2(0, -1);
        }
    }
    if (sun)
    {
        ImVec2 end;
        if (project(pivot + SunDirection() * length * 1.35f, end))
        {
            dl->AddLine(center, end, IM_COL32(255, 215, 70, 255), 3);
            dl->AddCircleFilled(end, 7, IM_COL32(255, 215, 70, 255));
        }
    }
    dl->AddText(ImVec2(center.x + 12, center.y + 12), IM_COL32_WHITE,
                sun              ? "Sun"
                : operation == 0 ? "Move"
                : operation == 1 ? "Rotate"
                                 : "Scale");
    if (!g_looking && !io.WantCaptureMouse && hovered >= 0 && ImGui::IsMouseClicked(0))
    {
        g_gizmoConsumedClick = true;
        g_drag = {};
        g_drag.selection = g_selection;
        g_drag.operation = operation;
        g_drag.axis = hovered;
        XMStoreFloat3(&g_drag.pivot, pivot);
        XMStoreFloat3(&g_drag.sun, SunDirection());
        g_drag.mouse = io.MousePos;
        g_drag.direction = dragDir;
        g_drag.worldPerPixel = worldPerPixel;
        g_drag.assetWorld = g_assetWorld;
        for (int i = 0; i < 3; ++i)
            XMStoreFloat3(&g_drag.axes[i], axes[i]);
        g_drag.azimuth = g_directionalLight.azimuthDegrees;
        g_drag.elevation = g_directionalLight.elevationDegrees;
        if (operation == 0 && hovered >= 4)
        {
            const XMMATRIX inverse = XMMatrixInverse(nullptr, vp);
            XMVECTOR start;
            if (!GizmoPlanePoint(io.MousePos, io.DisplaySize, inverse, pivot, axes[planeAxes[hovered - 4][2]],
                                 start))
                return;
            XMStoreFloat4x4(&g_drag.inverseVP, inverse);
            XMStoreFloat3(&g_drag.planeStart, start);
            g_drag.viewport = io.DisplaySize;
        }
        else if (operation == 0)
        {
            ImVec2 end;
            if (project(pivot + axes[hovered] * length, end))
            {
                const float dx = end.x - center.x, dy = end.y - center.y;
                g_drag.worldPerPixel = length / std::max(12.0f, sqrtf(dx * dx + dy * dy));
            }
        }
        for (size_t i : indices)
            g_drag.original.emplace_back(i, g_renderer.EditorWorld(i));
        g_gizmoDragging = true;
    }
    if (!g_gizmoDragging)
        return;
    const float amount = (io.MousePos.x - g_drag.mouse.x) * g_drag.direction.x +
                         (io.MousePos.y - g_drag.mouse.y) * g_drag.direction.y;
    const int axis = g_drag.axis;
    auto saveUndo = [&]()
    {
        if (g_drag.undoSaved)
            return;
        TransformUndo entry;
        entry.selection = g_drag.selection;
        entry.azimuth = g_drag.azimuth;
        entry.elevation = g_drag.elevation;
        entry.assetWorld = g_drag.assetWorld;
        entry.worlds = g_drag.original;
        PushUndo(std::move(entry));
        g_drag.undoSaved = true;
    };
    if (sun)
    {
        if (!g_drag.undoSaved && fabsf(amount) < 0.01f)
            return;
        saveUndo();
        SetSunDirection(XMVector3TransformNormal(XMLoadFloat3(&g_drag.sun),
                                                 XMMatrixRotationAxis(axes[axis], amount * 0.012f)));
        return;
    }
    XMMATRIX delta = XMMatrixIdentity();
    if (g_drag.operation == 0 && axis >= 4)
    {
        XMVECTOR point;
        const XMVECTOR normal = axes[planeAxes[axis - 4][2]];
        if (!GizmoPlanePoint(io.MousePos, g_drag.viewport, XMLoadFloat4x4(&g_drag.inverseVP),
                             XMLoadFloat3(&g_drag.pivot), normal, point))
            return;
        XMVECTOR movement = point - XMLoadFloat3(&g_drag.planeStart);
        movement -= normal * XMVectorGetX(XMVector3Dot(movement, normal));
        if (!g_drag.undoSaved && XMVectorGetX(XMVector3LengthSq(movement)) < 1e-12f)
            return;
        delta = XMMatrixTranslationFromVector(movement);
    }
    else if (g_drag.operation == 0)
        delta = XMMatrixTranslationFromVector(axes[axis] * amount * g_drag.worldPerPixel);
    else
    {
        const XMVECTOR origin = XMLoadFloat3(&g_drag.pivot);
        XMMATRIX transform;
        if (g_drag.operation == 1)
            transform = XMMatrixRotationAxis(axes[axis], amount * 0.012f);
        else
        {
            const float scale = expf(std::max(-4.0f, std::min(4.0f, amount * 0.012f)));
            const XMMATRIX basis(XMVectorSetW(axes[0], 0), XMVectorSetW(axes[1], 0), XMVectorSetW(axes[2], 0),
                                 XMVectorSet(0, 0, 0, 1));
            transform =
                XMMatrixTranspose(basis) *
                XMMatrixScaling(axis == 0 || axis == 3 ? scale : 1, axis == 1 || axis == 3 ? scale : 1,
                                axis == 2 || axis == 3 ? scale : 1) *
                basis;
        }
        delta = XMMatrixTranslationFromVector(-origin) * transform * XMMatrixTranslationFromVector(origin);
    }
    if (axis < 4 && !g_drag.undoSaved && fabsf(amount) < 0.01f)
        return;
    saveUndo();
    if (g_drag.selection == -1)
        XMStoreFloat4x4(&g_assetWorld, XMLoadFloat4x4(&g_drag.assetWorld) * delta);
    for (const auto& entry : g_drag.original)
    {
        XMFLOAT4X4 world;
        XMStoreFloat4x4(&world, XMLoadFloat4x4(&entry.second) * delta);
        g_renderer.EditorSetWorld(entry.first, world);
    }
}

// Click-only raycast. Local-space bounds reject most meshes before triangle tests.
void PickViewportObject()
{
    const ImGuiIO& io = ImGui::GetIO();
    if (!ImGui::IsMouseClicked(0) || io.WantCaptureMouse || g_looking ||
        g_gizmoDragging || g_gizmoConsumedClick || io.DisplaySize.x < 1 || io.DisplaySize.y < 1)
        return;
    if (io.MousePos.x < 0 || io.MousePos.y < 0 ||
        io.MousePos.x >= io.DisplaySize.x || io.MousePos.y >= io.DisplaySize.y)
        return;

    const XMMATRIX view = XMMatrixLookToLH(XMLoadFloat3(&g_cam.pos), g_cam.Forward(),
                                           XMVectorSet(0, 1, 0, 0));
    const XMMATRIX projection = XMMatrixPerspectiveFovLH(XM_PIDIV4,
        io.DisplaySize.x / io.DisplaySize.y, 0.1f, 300.0f);
    const XMMATRIX inverse = XMMatrixInverse(nullptr, view * projection);
    const float x = 2.0f * io.MousePos.x / io.DisplaySize.x - 1.0f;
    const float y = 1.0f - 2.0f * io.MousePos.y / io.DisplaySize.y;
    const XMVECTOR origin = XMVector3TransformCoord(XMVectorSet(x, y, 0, 1), inverse);
    const XMVECTOR end = XMVector3TransformCoord(XMVectorSet(x, y, 1, 1), inverse);
    const XMVECTOR ray = end - origin;
    float nearest = XMVectorGetX(XMVector3Length(ray));
    const XMVECTOR direction = XMVector3Normalize(ray);
    int hit = -3;
    for (size_t i = 0; i < g_pickDrawMeshes.size(); ++i)
    {
        const PickMesh& mesh = g_pickMeshes[g_pickDrawMeshes[i]];
        if (mesh.positions.empty())
            continue;
        const auto world = g_renderer.EditorWorld(i);
        XMVECTOR determinant;
        const XMMATRIX invWorld = XMMatrixInverse(&determinant, XMLoadFloat4x4(&world));
        if (fabsf(XMVectorGetX(determinant)) < 1e-12f)
            continue;
        const XMVECTOR localOrigin = XMVector3TransformCoord(origin, invWorld);
        const XMVECTOR localRay = XMVector3TransformNormal(direction, invWorld);
        const float scale = XMVectorGetX(XMVector3Length(localRay));
        if (!(scale > 0) || !std::isfinite(scale))
            continue;
        const XMVECTOR localDirection = localRay / scale;
        float distance;
        if (!mesh.bounds.Intersects(localOrigin, localDirection, distance) ||
            distance / scale > nearest)
            continue;
        for (size_t j = 0; j + 2 < mesh.indices.size(); j += 3)
        {
            if (TriangleTests::Intersects(localOrigin, localDirection,
                XMLoadFloat3(&mesh.positions[mesh.indices[j]]),
                XMLoadFloat3(&mesh.positions[mesh.indices[j + 1]]),
                XMLoadFloat3(&mesh.positions[mesh.indices[j + 2]]), distance) &&
                distance >= 0 && distance / scale < nearest)
            {
                nearest = distance / scale;
                hit = int(i);
            }
        }
    }
    // Imported primitives belong to one asset; Shift selects a single primitive.
    g_selection = (hit > 0 && g_hasImported && !io.KeyShift) ? -1 : hit;
}
