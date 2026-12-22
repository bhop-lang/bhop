# `pkg/gfx3d`

Renderer-agnostic Three.js-style 3D scene engine and Z-buffered CPU software
rasterizer built on [`pkg/math3d`](../math3d/README.md) and [`pkg/termgfx`](../termgfx/README.md).

## What belongs in gfx3d

The starting point is a scene, a camera and a renderer. An application can add
a textured mesh, place a light and draw the scene without writing a shader.
The scene graph, cameras, geometry, material models, lights, shadow passes
and instance submission are the reusable parts. Hardware backends implement
those operations using their native pipelines. The software renderer also
consumes the scene and materials, with its own supported shading features.

Simulation has a separate owner. [PhysicsWorld](../physics/README.md) advances
rigid bodies on the CPU, and [WorldBatch](../physics/README.md#batched-device-kernel-fn-simulation-cpu--metal)
steps batches of rigid-body worlds via portable `@device kernel fn`s. The [GPU particle sample](../../samples/gfx3d/particles/)
advances its own simulation in a compute kernel. An application can copy body
transforms to scene nodes, or pass live instance buffers from the same GPU
device to the hardware renderer after the producer finishes writing them.
The simulation owns those buffers, its timestep and collision rules. The
renderer owns the draw and its synchronization contract.

The application owns the meaning of its vertex data and its quality choices.
For example, the horde selects visible IDs, detail distances and a shadow mesh.
The D3D12 backend can submit those ID lists while preserving each instance's
original ID. This lets a game change its crowd budget independently of the
renderer or the simulation.

## Customizing the default hardware shaders

Ordinary materials use texture coordinates as UVs, including values outside
the unit square for tiling. For procedural instance animation, use
`Window.open_with_instance_deformation` and supply an `InstanceDeformation`
with source for each intended backend. The window compiles the active
backend's function once. Set `material.deform_instances = true` on each
instance batch that uses it. The hardware renderer calls the function in
both color and shadow passes before applying the instance transform.

The function is named `gfx3d_deform_instance`. Its first two arguments are
writable local-space position and normal vectors. The remaining arguments
are UV, scene time in seconds and original instance ID. See the horde's
[MSL](../../samples/zombie_horde/gait.metal) and
[HLSL](../../samples/zombie_horde/gait.hlsl) definitions for exact signatures.
One window supports one such function at a time. `Window.set_shader` replaces
the whole hardware pipeline for applications that need different shading.
The software renderer does not execute native GPU shader source.

## Capabilities
- **Meshes & glTF 2.0 (`mesh.bhop`, `gltf.bhop`):** `Vertex`, `Mesh`,
  `compute_normals`, procedural primitives (`cube`, `box_mesh`, `plane`,
  `sphere`, `torus`), Wavefront `.obj` (`Mesh.from_obj`), and binary **glTF 2.0
  (`.glb`)** scene loading (`Scene.load_glb` / `Scene.load_glb_bytes`).
- **Materials & Lights (`material.bhop`):** `Texture2D` (with `checkerboard`
  generator and wrapped UV sampling), `Material` (`Unlit`, `BlinnPhong`,
  metallic-roughness `Pbr`, wireframe), and `Light` (`Ambient`, `Directional`, `Point`).
- **Scene & Camera (`scene.bhop`):** Hierarchical `Scene` graph (`SceneNode`
  parent/child world matrices), `Camera`, and `OrbitCamera` controller.
- **Software Rasterizer (`raster.bhop`):** `SoftwareRenderer` with Z-buffering,
  backface culling, perspective-correct barycentric interpolation, Blinn-Phong
  & Cook-Torrance GGX PBR shading, Reinhard tone-mapping, and direct output to
  `termgfx.Image` (ready for `pkg/termgfx` / `pkg/tui` display).
- **Backend-Agnostic Hardware Window (`window.bhop`, `backend.h`):**
  Platform-neutral `Window` (with `MetalWindow` compatibility alias),
  `GpuBackend` (`Metal`, `Vulkan`, `OpenGL`, `D3d12`, `Software`), `GpuDeviceInfo`,
  `ShaderLang` (`Msl`, `Glsl`, `Spirv`, `Wgsl`, `Hlsl`), GPU mesh/texture caching with
  invalidation, 4× MSAA, 2048×2048 PCF soft shadows, and persistent GPU
  instancing.
  - **macOS (`metal_view.m`, `pbr.metal`):** Metal + Cocoa + `CAMetalLayer`
    implementing `backend.h`.
  - **Windows (`dx12_view.c`, `pbr.hlsl`)** uses a Win32 window and a D3D12
    swap chain. It selects 4x MSAA when both color and depth formats support
    it and single sampling otherwise. Instance streams can come from CPU arrays or resident D3D12 buffers.
    The renderer waits for its submitted frame before reusing upload memory.
  - **Linux (`linux_stub.c`):** Stub implementing `backend.h`, ready to be
    backed by Vulkan + Wayland/X11 (NVIDIA, AMD RADV, Intel ANV) or OpenGL 4.5+
    without changing any BunnyHopper caller code.

## Windowed physics demo

Run `bhopc run samples/gfx3d/metal3d_demo.bhop` on Windows or macOS.
Drag to orbit, scroll to zoom, press Space to drop a body, R to apply an
upward impulse, F to toggle wireframe, and Q or Escape to close the window.
The Windows graphics shaders use the system D3D compiler.

For the 8,192-sphere GPU simulation, run
`bhopc run samples/gfx3d/metal_gpu_physics.bhop`. On Windows set
`BHOP_DXCOMPILER` to the absolute path of a host-compatible
`dxcompiler.dll` first. Press V to toggle the vortex or Space to trigger
a blast. The simulation dispatch completes before the renderer reads its
position and color buffers, and drawing completes before the next dispatch.
Run `bhopc test samples/gfx3d/particles` on Windows with the same environment
to compare the simulation with host execution.

The 100,000-agent game runs with `bhopc run --opt=2 samples/zombie_horde`
using the same Windows DXC environment. WASD moves the survivor, Space
fires the nova, and R restarts. On Windows the GPU simulates all agents. Each frame the CPU uses cell indices to bin crowd density and select mesh
detail for the camera, and processes sampled combat events. Close zombies
use the sculpted mesh. Distant zombies and directional shadows use an
animated, lower-triangle proxy. Draw lists preserve the original agent ID
and animation phase. Instance positions, velocities, and colors stay on the GPU.
