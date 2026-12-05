# AnchorEngine

Minimal Direct3D 12 forward renderer with a fully bindless model path.

| File | Responsibility |
| --- | --- |
| `Common/Bindings.hlsli` | Shared per-frame/per-draw constants, materials and bindless resource registers |
| `Common/Geometry.hlsli` | Packed vertex decoding, normal matrix, camera vertex shader |
| `Depth/DepthAndShadow.hlsli` | Camera depth prepass and opaque/masked shadow depth entry points |
| `Lighting/Shadows.hlsli` | Cascade selection, PCF, slope bias and shadow blending |
| `Lighting/BRDF.hlsli` | GGX, Fresnel, geometry terms and normal-map reconstruction |
| `Lighting/ForwardLighting.hlsli` | PBR lighting, alpha blending, bent diffuse and Frostbite specular AO |
| `Atmosphere/Sky.hlsli` | Analytical sky and sky draw |
| `AO/DepthAndGeometry.hlsli` | Depth linearization, deinterleaved atlas mapping and view-space geometry |
| `AO/SolidAngle.hlsli` | Scalar AO horizon search and integration |
| `AO/BentNormals.hlsli` | Directional moment generation and packed encoding |
| `AO/Denoiser.hlsli` | Shared-memory scalar/bent filtering and legacy pixel passes |
| `AO/Upsampler.hlsli` | Receiver-plane reconstruction, fast upsampler, AO diagnostics and indirect AO sampling |
| `AO/ComputePasses.hlsli` | Compute depth/AO/HDR composition entry points |
| `Postprocess/Tonemap.hlsli` | ACES fit and full-screen tonemap |

### Renderer C++

- `src/Renderer.h`: public API, settings, descriptors and private resources.
- `src/Renderer.cpp`: initialization, resize, synchronization, settings and ImGui setup.
- `src/Renderer/RendererInternal.h`: shared private implementation helpers and CPU/GPU data layouts.
- `src/Renderer/RendererResources.cpp`: size-dependent textures, descriptors and uploads.
- `src/Renderer/RendererPipeline.cpp`: shader compilation, root signatures and PSOs.
- `src/Renderer/RendererGeometry.cpp`: model upload, shared geometry pages and editor matrix updates.
- `src/Renderer/RendererFrame.cpp`: frame entry/exit, presentation, and ordered pass includes.
- `src/Renderer/Passes/`: frame constants, cascade setup, depth prepass, shadow rendering, opaque rendering, legacy AO and postprocessing.

The pass `.inl` files are intentionally included inside `Renderer::Render`, not compiled separately. This preserves the frame-local variables, resource state tracking and GPU queue/fence sequencing without introducing a new render graph or changing control flow. They can be converted into independent methods with an explicit frame context in a later architectural refactor.
