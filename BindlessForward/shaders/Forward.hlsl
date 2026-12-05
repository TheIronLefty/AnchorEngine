// AnchorEngine runtime shader entry-point hub (FXC / Shader Model 5.1).
// The modules below retain the original declaration order and register layout.
// Keep this file as the D3DCompileFromFile target for all graphics/compute PSOs.
// ANCHOR_INDIRECT_AO: 0 = legacy, 1 = scalar indirect, 2 = directional indirect.

#include "Common/Bindings.hlsli"
#include "Common/Geometry.hlsli"
#include "Depth/DepthAndShadow.hlsli"
#include "Lighting/Shadows.hlsli"
#include "Atmosphere/Clouds.hlsli"
#include "Atmosphere/Sky.hlsli"
#include "Lighting/BRDF.hlsli"
#include "Lighting/ForwardLighting.hlsli"
#include "Postprocess/Tonemap.hlsli"
#include "AO/DepthAndGeometry.hlsli"
#include "AO/SolidAngle.hlsli"
#include "AO/BentNormals.hlsli"
#include "AO/Denoiser.hlsli"
#include "AO/Upsampler.hlsli"
#include "AO/ComputePasses.hlsli"
