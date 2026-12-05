#include "RendererInternal.h"

// ------------------------------------------------------------------------------------------------
// Pipeline: root signature + PSO
// ------------------------------------------------------------------------------------------------
void Renderer::CreatePipeline()
{
    // Main root signature (6 params, 27 DWORDs); shadow root uses the first five:
    //  0: 20 root constants  b0         per-draw: world matrix + {geometry page, byte offset, material}
    //  1: root CBV           b1         per-frame
    //  2: root SRV           t0,space0  material StructuredBuffer
    //  3: table              t0,space1  Texture2D  gTextures[kMaxTextures]
    //  4: table              t0,space2  ByteAddressBuffer gBuffers[kMaxBuffers]
    D3D12_DESCRIPTOR_RANGE texRange = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kMaxTextures, 0, 1, 0};
    D3D12_DESCRIPTOR_RANGE bufRange = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kMaxBuffers, 0, 2, 0};

    D3D12_DESCRIPTOR_RANGE shadowRanges[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 3, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 3, kEnvironmentSlot - kShadowSlot}};
    D3D12_ROOT_PARAMETER p[10] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants = {0, 0, 20};
    p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[1].Descriptor = {1, 0};
    p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    p[2].Descriptor = {0, 0};
    p[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[3].DescriptorTable = {1, &texRange};
    p[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[4].DescriptorTable = {1, &bufRange};
    p[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

    D3D12_STATIC_SAMPLER_DESC ss = {};
    ss.Filter = D3D12_FILTER_ANISOTROPIC;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    ss.MaxAnisotropy = 16;
    ss.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    ss.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE;
    ss.MinLOD = 0.0f;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderRegister = 0;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    p[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[5].DescriptorTable = {2, shadowRanges};
    p[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC samplers[4] = {ss, ss, ss, ss};
    samplers[1].Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    samplers[1].AddressU = samplers[1].AddressV = samplers[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    samplers[1].ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    samplers[1].MaxAnisotropy = 1;
    samplers[1].MaxLOD = 0.0f;
    samplers[1].ShaderRegister = 1;
    samplers[2] = samplers[1];
    samplers[2].Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
    samplers[2].ShaderRegister = 2;

    // Gather uses an ordinary sampler: the receiver compares each texel itself.
    samplers[3] = samplers[2];
    samplers[3].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    samplers[3].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    samplers[3].ShaderRegister = 3;

    D3D12_ROOT_SIGNATURE_DESC rs = {6, p, 4, samplers, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, err;
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)))
        throw std::runtime_error(std::string("Root signature: ") +
                                 (err ? (const char*)err->GetBufferPointer() : "?"));
    CHECK(dev_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                    IID_PPV_ARGS(&rootSig_)));

    // Indirect lighting variant only: t1 depth atlas, t3 scalar AO, t4 bent AO.
    D3D12_DESCRIPTOR_RANGE indirectRanges[3] = {};
    const UINT indirectRegs[3] = {1, 3, 4};
    for (UINT j = 0; j < 3; ++j)
    {
        indirectRanges[j] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, indirectRegs[j], 5, 0};
        p[6 + j].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[6 + j].DescriptorTable = {1, &indirectRanges[j]};
        p[6 + j].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    p[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[9].Constants = {3, 0, 16};
    p[9].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    rs.NumParameters = 10;
    blob.Reset();
    err.Reset();
    CHECK(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err));
    CHECK(dev_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                    IID_PPV_ARGS(&indirectRootSig_)));

    // Depth pass has no shadow SRV binding: the array is in DEPTH_WRITE state.
    rs.NumParameters = 5;
    rs.NumStaticSamplers = 1;
    rs.pStaticSamplers = &ss;
    blob.Reset();
    err.Reset();
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)))
        throw std::runtime_error(std::string("Shadow root signature: ") +
                                 (err ? (const char*)err->GetBufferPointer() : "?"));
    CHECK(dev_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                    IID_PPV_ARGS(&shadowRootSig_)));

    const std::wstring path = ExeDir() + L"shaders\\Forward.hlsl";
    ComPtr<ID3DBlob> vs = CompileShader(path, "VSMain", "vs_5_1");
    ComPtr<ID3DBlob> ps = CompileShader(path, "PSMain", "ps_5_1");

    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = rootSig_.Get();
    d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    d.SampleMask = UINT_MAX;

    D3D12_RENDER_TARGET_BLEND_DESC& rt = d.BlendState.RenderTarget[0];
    rt.BlendEnable = FALSE;
    rt.SrcBlend = D3D12_BLEND_ONE;
    rt.DestBlend = D3D12_BLEND_ZERO;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlendAlpha = D3D12_BLEND_ZERO;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.LogicOp = D3D12_LOGIC_OP_NOOP;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_BACK; // front = clockwise (D3D default)
    d.RasterizerState.DepthClipEnable = TRUE;

    d.DepthStencilState.DepthEnable = TRUE;
    d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    d.DepthStencilState.FrontFace = d.DepthStencilState.BackFace = {
        D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};

    d.InputLayout = {nullptr, 0}; // no IA - vertices are pulled in the shader
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = hdrFormat_;
    d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    d.SampleDesc.Count = 1;
    CHECK(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso_)));

    auto outlineVS = CompileShader(path, "VSSelectionOutline", "vs_5_1");
    auto outlinePS = CompileShader(path, "PSSelectionOutline", "ps_5_1");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC outline = d;
    outline.VS = {outlineVS->GetBufferPointer(), outlineVS->GetBufferSize()};
    outline.PS = {outlinePS->GetBufferPointer(), outlinePS->GetBufferSize()};
    outline.RasterizerState.CullMode = D3D12_CULL_MODE_FRONT;
    outline.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    outline.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    CHECK(dev_->CreateGraphicsPipelineState(&outline, IID_PPV_ARGS(&psoOutline_)));

    // Camera depth prepass: match forward culling, viewport, and depth format.
    auto depthVS = CompileShader(path, "VSDepthOpaque", "vs_5_1");
    auto depthMaskVS = CompileShader(path, "VSDepthMask", "vs_5_1");
    auto depthMaskPS = CompileShader(path, "PSShadowMask", "ps_5_1");
    auto equalPS = CompileShader(path, "PSMainPrepass", "ps_5_1");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pre = d;
    pre.pRootSignature = shadowRootSig_.Get();
    pre.NumRenderTargets = 0;
    pre.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
    pre.VS = {depthVS->GetBufferPointer(), depthVS->GetBufferSize()};
    pre.PS = {};
    CHECK(dev_->CreateGraphicsPipelineState(&pre, IID_PPV_ARGS(&psoDepthPrepass_)));
    pre.VS = {depthMaskVS->GetBufferPointer(), depthMaskVS->GetBufferSize()};
    pre.PS = {depthMaskPS->GetBufferPointer(), depthMaskPS->GetBufferSize()};
    CHECK(dev_->CreateGraphicsPipelineState(&pre, IID_PPV_ARGS(&psoDepthMaskPrepass_)));
    auto equal = d;
    equal.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    equal.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL;
    equal.PS = {equalPS->GetBufferPointer(), equalPS->GetBufferSize()};
    CHECK(dev_->CreateGraphicsPipelineState(&equal, IID_PPV_ARGS(&psoOpaqueEqual_)));

    if (aoFullComputeSupported_)
    {
        auto makeIndirect = [&](const char* mode, ComPtr<ID3D12PipelineState>& pso)
        {
            const D3D_SHADER_MACRO defines[] = {{"ANCHOR_INDIRECT_AO", mode}, {nullptr, nullptr}};
            auto code = CompileShader(path, "PSMainPrepass", "ps_5_1", defines);
            auto variant = equal;
            variant.pRootSignature = indirectRootSig_.Get();
            variant.PS = {code->GetBufferPointer(), code->GetBufferSize()};
            CHECK(dev_->CreateGraphicsPipelineState(&variant, IID_PPV_ARGS(&pso)));
        };
        makeIndirect("1", psoIndirectScalar_);
        if (aoBentSupported_)
            makeIndirect("2", psoIndirectBent_);
    }

    // Sky is rendered after opaque geometry, only at untouched far-depth pixels.
    auto skyVS = CompileShader(path, "VSSky", "vs_5_1");
    auto skyPS = CompileShader(path, "PSSky", "ps_5_1");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC sky = d;
    sky.VS = {skyVS->GetBufferPointer(), skyVS->GetBufferSize()};
    sky.PS = {skyPS->GetBufferPointer(), skyPS->GetBufferSize()};
    sky.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    sky.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    sky.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL;
    CHECK(dev_->CreateGraphicsPipelineState(&sky, IID_PPV_ARGS(&psoSky_)));

    // Cache sky radiance in a dedicated HDR cube, independent of viewport size.
    D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
    environmentArray_ = SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS,
        &options, sizeof(options))) && options.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation;
    auto envVS = CompileShader(path, environmentArray_ ? "VSEnvironmentArray" : "VSEnvironment", "vs_5_1");
    auto envPS = CompileShader(path, "PSEnvironment", "ps_5_1");
    auto env = sky;
    env.pRootSignature = shadowRootSig_.Get(); // no environment SRV while rendering it
    env.VS = {envVS->GetBufferPointer(), envVS->GetBufferSize()};
    env.PS = {envPS->GetBufferPointer(), envPS->GetBufferSize()};
    env.DepthStencilState.DepthEnable = FALSE;
    env.DSVFormat = DXGI_FORMAT_UNKNOWN;
    env.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    CHECK(dev_->CreateGraphicsPipelineState(&env, IID_PPV_ARGS(&psoEnvironment_)));
    environmentSampleSupported_[1] = true;
    for (UINT samples : {2u, 4u, 8u})
    {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q = {env.RTVFormats[0], samples,
            D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE, 0};
        if (FAILED(dev_->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof(q))) || !q.NumQualityLevels)
            continue;
        auto ms = env;
        ms.SampleDesc = {samples, 0};
        ms.RasterizerState.MultisampleEnable = TRUE;
        environmentSampleSupported_[samples] = SUCCEEDED(dev_->CreateGraphicsPipelineState(&ms,
            IID_PPV_ARGS(&environmentMSAAPso_[samples])));
    }
    EnsureEnvironmentResources();


    // glTF alphaMode=BLEND: conventional source-over blending. Keep depth
    // testing enabled, but do not write transparent surfaces into the depth buffer.
    D3D12_GRAPHICS_PIPELINE_STATE_DESC blend = d;
    D3D12_RENDER_TARGET_BLEND_DESC& blendRT = blend.BlendState.RenderTarget[0];
    blendRT.BlendEnable = TRUE;
    blendRT.SrcBlend = D3D12_BLEND_ONE; // PSMain outputs premultiplied RGB
    blendRT.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    blendRT.BlendOp = D3D12_BLEND_OP_ADD;
    blendRT.SrcBlendAlpha = D3D12_BLEND_ONE;
    blendRT.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    blendRT.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    CHECK(dev_->CreateGraphicsPipelineState(&blend, IID_PPV_ARGS(&psoBlend_)));

    auto shadowOpaqueVS = CompileShader(path, "VSShadowOpaque", "vs_5_1");
    auto shadowVS = CompileShader(path, "VSShadow", "vs_5_1");
    auto shadowPS = CompileShader(path, "PSShadowMask", "ps_5_1");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC shadow = d;
    shadow.pRootSignature = shadowRootSig_.Get();
    shadow.VS = {shadowOpaqueVS->GetBufferPointer(), shadowOpaqueVS->GetBufferSize()};
    shadow.PS = {}; // opaque casters require no pixel shader
    shadow.NumRenderTargets = 0;
    shadow.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
    // Render both sides to avoid missing thin/open glTF geometry.
    shadow.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    CHECK(dev_->CreateGraphicsPipelineState(&shadow, IID_PPV_ARGS(&psoShadow_)));
    shadow.VS = {shadowVS->GetBufferPointer(), shadowVS->GetBufferSize()};
    shadow.PS = {shadowPS->GetBufferPointer(), shadowPS->GetBufferSize()};
    CHECK(dev_->CreateGraphicsPipelineState(&shadow, IID_PPV_ARGS(&psoShadowMask_)));

    // Orthographic shadow depths are linear. Hardware slope bias uses
    // max(abs(dz/dx), abs(dz/dy)); the conservative L1 footprint bounds
    // are 1, 2 and 6 texels for point, bilinear and 6x6 tent PCF.
    // A fixed normalized depth clamp prevents runaway bias on steep casters.
    const float footprintBounds[] = {1.0f, 2.0f, 6.0f};
    for (int preset = 0; preset < 2; ++preset)
    {
        for (int filter = 0; filter < 3; ++filter)
        {
            auto biased = shadow;
            biased.RasterizerState.DepthBias = 0;
            biased.RasterizerState.SlopeScaledDepthBias = footprintBounds[filter] *
                                                         (preset == 0 ? 0.5f : 1.0f);
            biased.RasterizerState.DepthBiasClamp = 0.005f;
            biased.VS = {shadowOpaqueVS->GetBufferPointer(), shadowOpaqueVS->GetBufferSize()};
            biased.PS = {};
            CHECK(dev_->CreateGraphicsPipelineState(&biased,
                IID_PPV_ARGS(&psoShadowCasterBias_[preset][filter][0])));
            biased.VS = {shadowVS->GetBufferPointer(), shadowVS->GetBufferSize()};
            biased.PS = {shadowPS->GetBufferPointer(), shadowPS->GetBufferSize()};
            CHECK(dev_->CreateGraphicsPipelineState(&biased,
                IID_PPV_ARGS(&psoShadowCasterBias_[preset][filter][1])));
        }
    }

    D3D12_DESCRIPTOR_RANGE hdrRange = {};
    hdrRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    hdrRange.NumDescriptors = 1;
    hdrRange.BaseShaderRegister = 0;
    hdrRange.RegisterSpace = 4;
    D3D12_ROOT_PARAMETER postParams[2] = {};
    postParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    postParams[0].DescriptorTable = {1, &hdrRange};
    postParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    postParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    postParams[1].Constants = {2, 0, 2}; // b2, space0, two DWORDs
    postParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC postRoot = {};
    postRoot.NumParameters = 2;
    postRoot.pParameters = postParams;
    ComPtr<ID3DBlob> postBlob, postError;
    CHECK(D3D12SerializeRootSignature(&postRoot, D3D_ROOT_SIGNATURE_VERSION_1, &postBlob, &postError));
    CHECK(dev_->CreateRootSignature(0, postBlob->GetBufferPointer(), postBlob->GetBufferSize(),
                                    IID_PPV_ARGS(&tonemapRoot_)));
    auto postVS = CompileShader(path, "VSTonemap", "vs_5_1");
    auto postPS = CompileShader(path, "PSTonemap", "ps_5_1");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC post = d;
    post.pRootSignature = tonemapRoot_.Get();
    post.VS = {postVS->GetBufferPointer(), postVS->GetBufferSize()};
    post.PS = {postPS->GetBufferPointer(), postPS->GetBufferSize()};
    post.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    post.DSVFormat = DXGI_FORMAT_UNKNOWN;
    post.DepthStencilState.DepthEnable = FALSE;
    post.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    post.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    CHECK(dev_->CreateGraphicsPipelineState(&post, IID_PPV_ARGS(&tonemapPSO_)));

    // AO root: independent tables so an active RTV is never bound as a sampled texture.
    D3D12_DESCRIPTOR_RANGE aoRanges[4] = {};
    D3D12_ROOT_PARAMETER aoParams[5] = {};
    for (UINT i = 0; i < 4; ++i)
    {
        aoRanges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        aoRanges[i].NumDescriptors = 1;
        aoRanges[i].BaseShaderRegister = i;
        aoRanges[i].RegisterSpace = 5;
        aoParams[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        aoParams[i].DescriptorTable = {1, &aoRanges[i]};
        aoParams[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    aoParams[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    aoParams[4].Constants = {3, 0, 16}; // b3, space0, four float4s
    aoParams[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC aoRootDesc = {};
    aoRootDesc.NumParameters = 5;
    aoRootDesc.pParameters = aoParams;
    ComPtr<ID3DBlob> aoBlob, aoError;
    CHECK(D3D12SerializeRootSignature(&aoRootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &aoBlob, &aoError));
    CHECK(dev_->CreateRootSignature(0, aoBlob->GetBufferPointer(), aoBlob->GetBufferSize(),
                                    IID_PPV_ARGS(&aoRoot_)));
    auto makeAO = [&](const char* entry, DXGI_FORMAT format, bool multiply, ComPtr<ID3D12PipelineState>& pso)
    {
        auto shader = CompileShader(path, entry, "ps_5_1");
        auto p = post;
        p.pRootSignature = aoRoot_.Get();
        p.PS = {shader->GetBufferPointer(), shader->GetBufferSize()};
        p.RTVFormats[0] = format;
        if (multiply)
        {
            auto& b = p.BlendState.RenderTarget[0];
            b.BlendEnable = TRUE;
            b.SrcBlend = D3D12_BLEND_DEST_COLOR;
            b.DestBlend = D3D12_BLEND_ZERO;
        }
        CHECK(dev_->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&pso)));
    };
    makeAO("PSSolidDepth", DXGI_FORMAT_R32_FLOAT, false, aoDepthPSO_);
    makeAO("PSSolidAngle", DXGI_FORMAT_R8_UNORM, false, aoPSO_);
    makeAO("PSSolidHorizontal", DXGI_FORMAT_R8_UNORM, false, aoFilterPSO_);
    makeAO("PSSolidVertical", DXGI_FORMAT_R8_UNORM, false, aoVerticalPSO_);
    makeAO("PSSolidComposite", hdrFormat_, true, aoCompositePSO_);
    makeAO("PSSolidComposite", hdrFormat_, false, aoDebugPSO_);
    if (aoComputeSupported_)
    {
        // t1 linear atlas, t2 raw atlas, t3 horizontal, u0 output; no graphics root visibility restrictions.
        D3D12_DESCRIPTOR_RANGE ranges[10] = {};
        D3D12_ROOT_PARAMETER params[11] = {};
        for (UINT i = 0; i < 4; ++i)
        {
            ranges[i].RangeType = i == 3 ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            ranges[i].NumDescriptors = 1;
            ranges[i].BaseShaderRegister = i == 3 ? 0 : i + 1;
            ranges[i].RegisterSpace = 5;
            params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[i].DescriptorTable = {1, &ranges[i]};
            params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[4].Constants = {3, 0, 16};
        // Preserve the existing filter root indices. Add t0, u1, u2, u3.
        for (UINT j = 0; j < 4; ++j)
        {
            auto& range = ranges[4 + j];
            range.RangeType = j == 0 ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            range.NumDescriptors = 1;
            range.BaseShaderRegister = j;
            range.RegisterSpace = 5;
            auto& param = params[5 + j];
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            param.DescriptorTable = {1, &range};
            param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        ranges[8] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 4, 5, 0};
        ranges[9] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 4, 5, 0};
        for (UINT j = 0; j < 2; ++j)
        {
            params[9 + j].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[9 + j].DescriptorTable = {1, &ranges[8 + j]};
            params[9 + j].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        D3D12_ROOT_SIGNATURE_DESC rd = {};
        rd.NumParameters = 11;
        rd.pParameters = params;
        ComPtr<ID3DBlob> blob, error;
        CHECK(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error));
        CHECK(dev_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                        IID_PPV_ARGS(&aoComputeRoot_)));
        auto cs = CompileShader(path, "CSSolidFilter", "cs_5_1");
        D3D12_COMPUTE_PIPELINE_STATE_DESC cp = {};
        cp.pRootSignature = aoComputeRoot_.Get();
        cp.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        CHECK(dev_->CreateComputePipelineState(&cp, IID_PPV_ARGS(&aoComputePSO_)));
        if (aoFullComputeSupported_)
        {
            auto makeCompute = [&](const char* entry, ComPtr<ID3D12PipelineState>& pso)
            {
                auto shader = CompileShader(path, entry, "cs_5_1");
                cp.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
                CHECK(dev_->CreateComputePipelineState(&cp, IID_PPV_ARGS(&pso)));
            };
            makeCompute("CSSolidDepth", aoDepthComputePSO_);
            makeCompute("CSSolidAngle", aoAngleComputePSO_);
            if (aoBentSupported_)
            {
                makeCompute("CSSolidBentAngle", aoBentAnglePSO_);
                makeCompute("CSSolidBentFilter", aoBentFilterPSO_);
            }
            makeCompute(hdrFormat_ == DXGI_FORMAT_R11G11B10_FLOAT ? "CSSolidCompositePacked"
                                                                  : "CSSolidCompositeRGBA",
                        aoCompositeComputePSO_);
        }
    }
}

void Renderer::EnsureEnvironmentResources()
{
    UINT size = 256;
    for (UINT candidate : {64u,128u,256u,512u,1024u})
        if (directionalLight_.environmentResolution == int(candidate)) size = candidate;
    UINT samples = 1;
    for (UINT candidate : {2u,4u,8u})
        if (int(candidate) <= directionalLight_.environmentMSAA && environmentSampleSupported_[candidate]) samples = candidate;
    if (environment_ && size == environmentSize_ && samples == environmentSamples_) return;
    if (environment_) WaitIdle(); // descriptors and resources may still be in flight
    environment_.Reset();
    environmentRtvs_.Reset();
    environmentMSAA_.Reset();
    environmentMSAARtvs_.Reset();
    environmentSize_ = size;
    environmentSamples_ = samples;
    auto ed = Tex2DDesc(DXGI_FORMAT_R16G16B16A16_FLOAT, size, size,
                        kEnvironmentMips, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    ed.DepthOrArraySize = 6;
    auto eh = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    CHECK(dev_->CreateCommittedResource(&eh, D3D12_HEAP_FLAG_NONE, &ed,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&environment_)));
    environment_->SetName(L"Cached sky and clouds");
    D3D12_SHADER_RESOURCE_VIEW_DESC es = {};
    es.Format = ed.Format;
    es.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    es.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    es.TextureCube.MipLevels = kEnvironmentMips;
    dev_->CreateShaderResourceView(environment_.Get(), &es, SrvCpu(kEnvironmentSlot));
    D3D12_DESCRIPTOR_HEAP_DESC er = {};
    er.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    er.NumDescriptors = (environmentArray_ ? 1 : 6) * kEnvironmentMips;
    CHECK(dev_->CreateDescriptorHeap(&er, IID_PPV_ARGS(&environmentRtvs_)));
    auto handle = environmentRtvs_->GetCPUDescriptorHandleForHeapStart();
    for (UINT mip = 0; mip < kEnvironmentMips; ++mip)
        for (UINT face = 0; face < (environmentArray_ ? 1u : 6u); ++face)
        {
            D3D12_RENDER_TARGET_VIEW_DESC rv = {};
            rv.Format = ed.Format;
            rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            rv.Texture2DArray = {mip, face, environmentArray_ ? 6u : 1u, 0};
            dev_->CreateRenderTargetView(environment_.Get(), &rv, handle);
            handle.ptr += rtvInc_;
        }
    environmentValid_ = false;
    if (samples > 1)
    {
        ed.MipLevels = 1;
        ed.SampleDesc = {samples, 0};
        CHECK(dev_->CreateCommittedResource(&eh, D3D12_HEAP_FLAG_NONE, &ed,
            D3D12_RESOURCE_STATE_RESOLVE_SOURCE, nullptr, IID_PPV_ARGS(&environmentMSAA_)));
        environmentMSAA_->SetName(L"Environment MSAA capture");
        er.NumDescriptors = environmentArray_ ? 1 : 6;
        CHECK(dev_->CreateDescriptorHeap(&er, IID_PPV_ARGS(&environmentMSAARtvs_)));
        auto h = environmentMSAARtvs_->GetCPUDescriptorHandleForHeapStart();
        for (UINT face = 0; face < er.NumDescriptors; ++face)
        {
            D3D12_RENDER_TARGET_VIEW_DESC rv = {};
            rv.Format = ed.Format;
            rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
            rv.Texture2DMSArray = {face, environmentArray_ ? 6u : 1u};
            dev_->CreateRenderTargetView(environmentMSAA_.Get(), &rv, h);
            h.ptr += rtvInc_;
        }
    }
}
