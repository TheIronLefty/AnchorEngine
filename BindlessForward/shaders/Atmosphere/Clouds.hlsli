#ifndef ANCHOR_CLOUDS_HLSLI
#define ANCHOR_CLOUDS_HLSLI
// Single spherical shell, texture-based optical depth, no ray marching.
float CloudShape(float4 n)
{
    return dot(n.rgb, float3(.82f,.13f,.05f)) - n.a*gCloudShape.z*.45f;
}
float3 ApplyClouds(float3 sky, float3 dir, float3 sun)
{
    [branch] if (gCloudParams.x < .5f || gCloudParams.y <= 0.f) return sky;
    // Stable ray/sphere intersection, camera-relative tangent Earth model.
    const float earth = 6371000.f;
    float h = gCloudParams.z - gCamPos.y;
    // This prototype is intended for cameras below the cloud layer.
    float b = (earth + gCamPos.y)*dir.y;
    float c = max(h, 1.f)*(2.f*earth + gCloudParams.z + gCamPos.y);
    float root = sqrt(max(b*b+c, 0.f));
    float distance = b >= 0.f ? c/max(root+b,1.f) : root-b;
    float2 uv = (gCamPos.xz + dir.xz*distance)/gCloudParams.w + gCloudMotion.yz;
    // Compute derivatives before divergent early-out; use explicit gradients.
    float2 dx = ddx(uv), dy = ddy(uv);
    float horizon = smoothstep(.015f,.13f,dir.y);
    [branch] if (h <= 0.f || horizon <= 0.f) return sky;
    uint slot = (uint)gCloudMotion.x;
    float threshold = lerp(.76f,.24f,gCloudParams.y);
    float softness = max(gCloudShape.y,.015f);
    float base = CloudShape(gTextures[slot].SampleGrad(gSampler,uv,dx,dy));
    // One bounded height-field parallax offset; no iterative ray marching.
    float height = smoothstep(threshold-.04f,threshold+.22f,base);
    float2 parallax = dir.xz * (.018f*height/max(dir.y,.22f));
    uv += parallax;
    float shape = CloudShape(gTextures[slot].SampleGrad(gSampler,uv,dx,dy));
    float density = smoothstep(threshold,threshold+softness,shape);
    float thickness = sqrt(saturate((shape-threshold)*4.f));
    float alpha = (1.f-exp2(-density*gCloudShape.x*3.f))*horizon;
    [branch] if (alpha <= .001f) return sky;
    // Two directional height probes estimate slope and optical thickness.
    float nearShape = CloudShape(gTextures[slot].SampleGrad(gSampler,uv+sun.xz*.012f,dx,dy));
    float farShape = CloudShape(gTextures[slot].SampleGrad(gSampler,uv+sun.xz*.035f,dx,dy));
    float nearHeight = sqrt(saturate((nearShape-threshold)*4.f));
    float farHeight = sqrt(saturate((farShape-threshold)*4.f));
    float slope = (thickness-nearHeight)*gCloudShape.w;
    float facing = saturate(.35f + slope*2.f + max(sun.y,0.f)*.35f);
    float optical = (.65f*nearHeight+.35f*farHeight)*gCloudShape.x;
    float transmission = exp2(-optical*1.5f);
    float mu = saturate(dot(dir,sun));
    float mu2=mu*mu, mu4=mu2*mu2, mu8=mu4*mu4, mu16=mu8*mu8;
    float edge = 4.f*density*(1.f-density);
    float scatter = edge*(.55f*mu16+.16f*mu2+.06f*mu);
    float daylight = smoothstep(-.06f,.18f,sun.y);
    float3 ambient = gSkyHorizon.rgb*.22f + gSkyZenith.rgb*.28f;
    ambient *= lerp(1.f,.48f,thickness);
    float3 warm = lerp(float3(1.f,.48f,.23f),float3(1.f,1.f,1.f),daylight);
    float3 direct = gSkySun.rgb*warm*daylight;
    float3 color = ambient + direct*(.08f+.65f*facing*transmission+scatter);
    return lerp(sky,color,alpha);
}
#endif
