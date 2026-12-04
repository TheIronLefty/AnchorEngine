# BindlessForward

Minimal Direct3D 12 forward renderer with a fully bindless model path. Visual Studio 2022 solution, no external dependencies.

## Build & run
1. Open `BindlessForward.sln` (VS 2022, "Desktop development with C++", Windows 10/11 SDK).
2. Select **x64** Debug or Release, press F5.
3. Use the on-screen panel: **Open OBJ...** loads a model at runtime (ground plane + your model), **Demo scene** goes back, **VSync** checkbox toggles vsync, and FPS / frame time (with a frame-time graph) are shown live.
   You can also pass an `.obj` path as a command-line argument.

Controls: **F2** toggle vsync, **WASD** move, **Q/E** down/up, **Shift** fast, **hold RMB** to look, **Esc** quit.
Requires a GPU with D3D12 Resource Binding Tier 2+ (virtually anything from the last ~8 years).

## How the bindless model works
| Resource | Where it lives | How a draw reaches it |
|---|---|---|
| Textures | heap slots `[0, 256)` as `Texture2D` SRVs | `gTextures[material.albedoSlot]` |
| Vertex data | heap slots `[256, 512)` as raw-buffer SRVs | `gBuffers[vbIndex]`, pulled with `SV_VertexID` (no input layout, no vertex buffers bound) |
| Indices | regular index buffer (IBV) | `DrawIndexedInstanced`, so the GPU's post-transform vertex cache dedups shared vertices |
| Materials | one structured buffer (root SRV) | `gMaterials[materialIndex]` |
| Per-frame data | root CBV | view-projection, light, camera |
| Per-draw data | 20 root constants | world matrix + `vbIndex`, `materialIndex` |

Descriptor tables, heap and root signature are set **once per frame**; each draw only updates root constants and calls `DrawInstanced`.
Unused slots hold null descriptors so the tables are always valid. Loading a new model waits for the GPU, releases the old scene, resets the slots and uploads the new one.
ImGui's font texture sits in one extra heap slot after the bindless ranges, and the UI is drawn last into a non-sRGB view of the back buffer.

## Layout
- `src/Common.h` - includes, `CHECK`, tiny d3dx12 replacements
- `src/Model.h` - CPU model data, procedural meshes/textures, OBJ loader
- `src/Renderer.*` - device, swap chain (flip model, 3 frames in flight), bindless heap, root signature, PSO, upload, draw loop
- `src/main.cpp` - window, fly camera, loop
- `third_party/imgui/` - Dear ImGui v1.91.9 (MIT, see `LICENSE.txt`) with the Win32 + DX12 backends, compiled into the project
- `shaders/Forward.hlsl` - vertex pulling + Blinn-Phong; compiled at runtime with FXC (SM 5.1); copied next to the exe by a post-build step

## Upgrading to SM 6.6 dynamic resources
Swap `D3DCompileFromFile` for DXC (`dxcompiler`), target `vs_6_6/ps_6_6`, replace `gTextures[]`/`gBuffers[]` with
`ResourceDescriptorHeap[idx]`, create the root signature with `CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED`, and drop both descriptor tables.
The CPU side (slots in one heap, indices in constants) stays the same.
