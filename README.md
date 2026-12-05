# AnchorEngine

Minimal Direct3D 12 forward renderer with a fully bindless model path.

## Refactored source layout

This version reorganizes the supplied project without intentionally changing its rendering or editor behavior. Existing shader entry-point names, root signatures, descriptor slots, defaults, feature switches, queue dependencies, and resource formats are retained. The uploaded version uses native `sincos` and `acos` in both scalar and bent-normal AO; those calls remain unchanged.

### Build (Windows)

1. Prefer applying the accompanying refactor patch to your existing working Git checkout, where the meshoptimizer submodule is already present.
2. If building from this ZIP, restore `BindlessForward/third_party/meshoptimizer/` from your original working checkout. The supplied source archive did not contain the submodule's files. In the original Git checkout, `git submodule update --init --recursive` restores the pinned dependency; a standalone ZIP is not a Git checkout and cannot run that command successfully on its own. The ZIP does not identify the submodule commit, so no replacement version has been silently downloaded or substituted.
3. Open `BindlessForward.sln` in Visual Studio with the original v145 toolset, Windows SDK, and x64 configuration. The existing project settings and third-party sources are retained.
4. Clean/rebuild the solution. The original recursive shader-copy step copies all `.hlsl` and `.hlsli` files to `bin/<Configuration>/shaders/`. Rebuild or copy the shader tree after shader-only edits to ensure the runtime files are current.
5. For PIX markers, keep your existing WinPixEventRuntime setup and `ANCHOR_PIX_MARKERS` preprocessor definition. These remain optional, just as in the original project.

### Shaders

`BindlessForward/shaders/Forward.hlsl` is the runtime FXC include hub. All existing `D3DCompileFromFile` calls continue to target it; the feature modules below are **includes**, not independent compilation targets. Their inclusion order preserves declarations and the `ANCHOR_INDIRECT_AO` variants (0, 1, 2).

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

### Editor C++

`src/main.cpp` contains Win32 startup, window messages, camera input, and the main loop. `src/Editor/` contains the scene loading/state, history, transform inspector, outliner, renderer settings and gizmo implementations as private `.inl` modules. They retain the original application's anonymous namespace and initialization order.

The `.vcxproj` and new `.vcxproj.filters` include every module. `.clang-format` records the four-space, Allman-brace style. Third-party sources were not reformatted.

## Validation

- Formatting was checked against original source tokens before the targeted local-variable renames in scalar/bent horizon evaluation; the renames were checked by reversing them and comparing expressions.
- Shader include expansion and preprocessing were verified for all three `ANCHOR_INDIRECT_AO` variants. The local name edits were checked independently to preserve their expression tokens.
- Main and frame include fragments were checked by expanding them and comparing the resulting tokens to the original.
- All listed project file paths exist, except the three original meshoptimizer paths that were absent in the supplied archive.
- Third-party files included in the original archive are byte-identical.
- Windows/MSVC build, FXC shader compilation, D3D12 debug-layer execution, GPU timing and image comparisons were not performed in the Linux environment. Treat this as a source-verified refactor; rebuild and test on Windows.
