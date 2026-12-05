// Camera state and forward direction.
// Included in the application-private namespace in main.cpp.

// ---- Camera ------------------------------------------------------------------------------------
struct Camera
{
    XMFLOAT3 pos = {0.0f, 3.0f, -11.0f};
    float yaw = 0.0f;
    float pitch = -0.15f;

    XMVECTOR Forward() const
    {
        return XMVectorSet(cosf(pitch) * sinf(yaw), sinf(pitch), cosf(pitch) * cosf(yaw), 0);
    }
} g_cam;

bool g_looking = false;
POINT g_lastMouse = {};
