#pragma once

// Private implementation helpers. Do not include from public engine headers.
#include "../Renderer.h"

#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "imgui_impl_win32.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

// Enable ANCHOR_PIX_MARKERS in the project when WinPixEventRuntime is installed.
#if defined(ANCHOR_PIX_MARKERS)
#ifndef USE_PIX
#define USE_PIX
#endif
#include <pix3.h>
#pragma comment(lib, "WinPixEventRuntime.lib")
#endif

using namespace DirectX;

namespace
{
// Scoped markers never span command-list Close/Reset or queue handoffs.
struct GpuEvent
{
    ID3D12GraphicsCommandList* list;
    GpuEvent(ID3D12GraphicsCommandList* cmd, const char* name, UINT64 color) : list(cmd)
    {
#if defined(ANCHOR_PIX_MARKERS)
        PIXBeginEvent(list, color, "%s", name);
#else
        (void)name;
        (void)color;
#endif
    }
    ~GpuEvent()
    {
#if defined(ANCHOR_PIX_MARKERS)
        PIXEndEvent(list);
#endif
    }
    GpuEvent(const GpuEvent&) = delete;
    GpuEvent& operator=(const GpuEvent&) = delete;
};
constexpr UINT64 kGraphicsEvent = 0xff478bd6;
constexpr UINT64 kAOEvent = 0xffd5a038;
constexpr UINT64 kPostEvent = 0xff55ad81;

float ClampFloat(float v, float lo, float hi)
{
    return std::max(lo, std::min(v, hi));
}

struct FrameConstants // matches cbuffer Frame in Forward.hlsl
{
    XMFLOAT4X4 viewProj;
    XMFLOAT3 camPos;
    float glassReflections;
    XMFLOAT3 lightDir;
    float lightIntensity;
    XMFLOAT3 lightColor;
    float ambient;
    XMFLOAT4X4 shadowMatrices[Renderer::kMaxCascades];
    XMFLOAT4 shadowSplits;
    XMFLOAT4 shadowDepthPerTexel;
    XMFLOAT4 shadowParams; // inv resolution, depth bias, slope bias, strength
    uint32_t shadowCascadeCount, shadowFilterMode;
    float shadowBlend, shadowFade;
    XMFLOAT4 skyZenith, skyHorizon, skyGround, skySun; // RGB linear, sun.w = disk intensity
    XMFLOAT4 skyParams;                                // enabled, diffuse, reflections, glow
    XMFLOAT4 skyRight, skyUp, skyForward;              // world-space frustum ray basis
    XMFLOAT4 shadowBiasOptions; // mode, normalized epsilon, plane slope limit, toward-light-only
    XMFLOAT4 cloudParams, cloudShape, cloudMotion;
};

struct GpuMaterial // matches struct Material in Forward.hlsl (80 bytes)
{
    XMFLOAT4 baseColorFactor;
    XMFLOAT3 emissiveFactor;
    float metallicFactor;
    float roughnessFactor, normalScale, occlusionStrength, alphaCutoff;
    uint32_t baseColorTexture, metallicRoughnessTexture, normalTexture, emissiveTexture;
    uint32_t occlusionTexture, alphaMode, pad0, pad1;
};
static_assert(sizeof(GpuMaterial) == 80, "GpuMaterial layout");

float SrgbToLinear(float value)
{
    return value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f);
}
float LinearToSrgb(float value)
{
    value = std::max(0.0f, value);
    return value <= 0.0031308f ? value * 12.92f : 1.055f * std::pow(value, 1.0f / 2.4f) - 0.055f;
}
static_assert(sizeof(Vertex) == 20, "Vertex layout");
static_assert(sizeof(FrameConstants) == 624, "Frame CB layout must match HLSL");
constexpr UINT kCbSize = (sizeof(FrameConstants) + 255u) & ~255u;
constexpr float kCameraNear = 0.1f, kCameraFar = 300.0f;
constexpr float kCameraFov = XM_PIDIV4;

// Transform an axis-aligned bounding box's half extents by the absolute linear part.
XMFLOAT3 TransformExtents(const XMFLOAT3& e, FXMMATRIX matrix)
{
    XMFLOAT4X4 m;
    XMStoreFloat4x4(&m, matrix);
    return {fabsf(m._11) * e.x + fabsf(m._21) * e.y + fabsf(m._31) * e.z,
            fabsf(m._12) * e.x + fabsf(m._22) * e.y + fabsf(m._32) * e.z,
            fabsf(m._13) * e.x + fabsf(m._23) * e.y + fabsf(m._33) * e.z};
}
struct ShadowBounds
{
    XMFLOAT3 center, extent;
};
struct CascadeBounds
{
    float x, y, radius, minZ, maxZ;
};
bool OverlapsXY(const ShadowBounds& b, const CascadeBounds& c)
{
    return fabsf(b.center.x - c.x) <= b.extent.x + c.radius &&
           fabsf(b.center.y - c.y) <= b.extent.y + c.radius;
}

std::wstring ExeDir()
{
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s(p);
    return s.substr(0, s.find_last_of(L"\\/") + 1);
}

ComPtr<ID3DBlob> CompileShader(const std::wstring& path, const char* entry, const char* target,
                               const D3D_SHADER_MACRO* defines = nullptr)
{
    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS;
#ifdef _DEBUG
    flags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#else
    flags |= D3DCOMPILE_OPTIMIZATION_LEVEL3;
#endif
    ComPtr<ID3DBlob> code, err;
    HRESULT hr = D3DCompileFromFile(path.c_str(), defines, D3D_COMPILE_STANDARD_FILE_INCLUDE, entry, target,
                                    flags, 0, &code, &err);
    if (FAILED(hr))
    {
        std::string msg = "Shader compile failed: ";
        msg += err ? (const char*)err->GetBufferPointer() : "(Forward.hlsl not found next to the exe?)";
        throw std::runtime_error(msg);
    }
    return code;
}
} // namespace
