# `pkg/physics`

Pure-BunnyHopper 3D rigid-body physics engine built on [`pkg/math3d`](../math3d/README.md).

## Batched `kernel fn` simulation (CPU & Metal)

`WorldBatch` ([batch.bhop](batch.bhop), [kernels.bhop](kernels.bhop)) runs
batched multi-world rollouts using portable BunnyHopper `kernel fn`s compiled
directly to Metal MSL on macOS (`macos: kernel metal ...` in `bhop.manifest`)
and executed directly on the CPU with the same `@inline kernel fn` physics math:

- **Workgroup-per-world fused kernel (`physics_step_world_wg`, `@workgroup_size(64, 4)`):**
  Each 64-thread workgroup owns one world (up to `MAX_WG_BODIES = 64` bodies and
  `MAX_WG_CONTACTS = 256` active contacts), staging hot body state and contacts
  in `@workgroup var` shared memory (~16.8 KiB) and executing `ticks` substeps
  inside a single GPU launch without global atomics.
- **Deterministic lock-free compaction & Jacobi solver:** Active contacts are
  compacted with `subgroup.prefix_count` / `subgroup.count` and a workgroup
  prefix sum. Impulse + Coulomb friction and positional correction use
  body-owned Projected Jacobi updates across `workgroup.barrier()` boundaries,
  giving deterministic CPU/Metal parity.
- **Device-resident resets & composition:** `save_checkpoint()` and
  `restore_worlds(first, count)` copy world ranges on-device via
  `physics_copy_worlds`. On Metal, `metal_body_binding()` and
  `encode_metal_step(...)` allow policy, reset, and observation `kernel fn`s to
  share the same `metal.Batch` without host round-trips.

## Headless simulation

A rollout can own a `PhysicsWorld`, apply actions to its bodies, advance a
fixed number of ticks with `world.step(dt)`, and read positions, velocities
or ray hits as observations. The caller chooses simulated time independently
of elapsed wall time. Episode initialization, rewards and termination belong
to the environment. Rendering is optional and can sample the resulting poses
at a different frequency.

The CPU solver depends only on math. On Windows, [pkg/physics/gpu](gpu/)
uploads batches of these same rigid bodies to a headless D3D12 device.
The GPU solver handles dynamic spheres and boxes, static and kinematic bodies,
planes, friction, restitution, angular impulses and positional correction.
Inputs use the same collider approximations as the CPU solver, including
world-space bounding boxes for box-box contacts. Contact visitation order
can vary. Comparisons of interacting stacks should use physical tolerances.

### Device-resident rollouts on Windows

1. Create each `PhysicsWorld` on the host. A batch groups worlds with the same
   body count and solver iteration count. Shapes, poses, gravity and material
   properties may differ. Choose a D3D12 device, a supported threadgroup width
   and a contact-point capacity for the entire batch.
2. Call `gpu.WorldBatch.upload` with that configuration and the path to the
   Windows SDK's ARM64 or x64 `dxcompiler.dll` for the host. Compilation and
   the initial state transfer happen at setup.
3. Call `batch.step(dt, ticks)` to submit fixed simulation ticks. Successive
   submissions run in order. Broadphase, contact generation, coloring and
   both impulse and position updates run on the GPU. The CPU records commands
   and does not read contact counts or wait between ticks.
4. For independent episode resets, enqueue `save_checkpoint()` and later
   `restore_worlds(first, count)`. Snapshot storage is allocated on demand.
   Both operations copy device memory on the solver queue.
5. For a GPU policy, reset or observation kernel, `with_device_state` lends
   the D3D12 queue and resident state resource to a native callback. Submit
   work on that queue before returning. For CPU consumers, `wait()` checks
   completion and `observe` explicitly downloads poses and velocities.
   Dropping the batch waits for outstanding work. A contact overflow makes
   the rollout invalid and is reported on synchronization.

The state resource contains nine consecutive float4s per body, ordered by
world then body. They hold position/inverse mass, quaternion (xyzw),
velocity/restitution, angular velocity/friction, force/linear damping,
torque/angular damping, local inverse inertia/dynamic flag, shape data/tag
(sphere 0, box 1, plane 2), and plane offset/world gravity (xyz in yzw).
Force is cleared each tick. External commands must preserve this layout,
ensure GPU ordering and leave the resource in COMMON state. CPU raycasts
and fixed-time accumulation remain available on the host world.

The broadphase sorts bounds per world and sweeps along X. Each finite body
tests shared planes independently. Active contact points are assigned to eight
conflict-free groups. The solver processes each group in parallel and
handles excess conflicts sequentially per affected world. Scenes overlapping
heavily along X can still require quadratic pair tests. Dense contact graphs
can also exhaust the parallel groups. Budget workspace and measure both
throughput and contact quality for the actual environment.

The [headless scaling sample](../../samples/physics_rollout/main.bhop) measures
many small worlds and a large contact-rich world on the same adapter. Set
`BHOP_DXCOMPILER` and run `bhopc run --backend=native --opt=2 samples/physics_rollout`.
It reports enqueue and completion time, stack overlap, speed and throughput,
with a sequential CPU reference. Pass `--large` to the built executable
to measure a 65,537-body world on the GPU alone. Run `bhopc test samples/physics_rollout`
to check collisions, batch isolation, partial resets and capacity handling. Shader compilation, upload and host
observation are outside the timed interval.

## Capabilities
- **Rigid bodies & shapes (`body.bhop`):** `Static`, `Dynamic`, and `Kinematic`
  `RigidBody` with `Sphere`, `BoxShape` (OBB), and `Plane` colliders, diagonal
  inertia tensors, restitution, friction, linear/angular damping, and world AABBs.
- **Collision detection (`collide.bhop`):** AABB broadphase + analytical
  narrowphase for `Sphere`–`Sphere`, `Sphere`–`Plane`, `Box`–`Plane` (all 8
  rotated corners for tumbling torque), `Sphere`–`Box` (rotated OBB), and `Box`–`Box`.
- **Simulation & queries (`world.bhop`):** `PhysicsWorld` with semi-implicit
  Euler integration, iterative Sequential Impulse normal + Coulomb friction
  solver, positional correction, fixed-timestep accumulator (`step_fixed`), and
  `raycast(ray, max_dist)`.
