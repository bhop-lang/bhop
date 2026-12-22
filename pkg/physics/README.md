# `pkg/physics`

Pure-BunnyHopper 3D rigid-body physics engine built on [`pkg/math3d`](../math3d/README.md).

## Batched `@device kernel fn` simulation (CPU & Metal)

`WorldBatch` ([batch.bhop](batch.bhop), [kernels.bhop](kernels.bhop)) runs
batched multi-world rollouts using portable BunnyHopper `@device(metal) kernel fn`s
dispatched through the language's typed `dispatch(...)` builtin and
[`pkg/compute/session`](../compute/session/session.bhop), with an exact CPU
reference path sharing the same `@inline kernel fn` physics math:

- **Three-tier fused GPU kernels (`physics_step_world_small`, `physics_step_world_wg32`, `physics_step_world_wg`) with adaptive `KernelStrategy.Auto`:**
  - `ThreadPerWorld` (`physics_step_world_small`, 64 worlds/workgroup, 0 bytes `@workgroup` SRAM, 0 barriers, 100% SIMD lane occupancy — eligible up to `MAX_SMALL_BODIES = 8`, `MAX_SMALL_JOINTS = 8`).
  - `Workgroup32` (`physics_step_world_wg32`, 1 SIMD-group/world, ~9.6 KiB SRAM, `MAX_WG32_CONTACTS = 128` — eligible up to `MAX_WG32_BODIES = 32`).
  - `Workgroup64` (`physics_step_world_wg`, 2 SIMD-groups/world, ~15.0 KiB SRAM, `MAX_WG_CONTACTS = 192` — eligible up to `MAX_WG_BODIES = 64`).
  Under `KernelStrategy.Auto` (default), when multiple kernels are eligible, `WorldBatch.open` applies an analytical SIMD-width lower bound (`world_count <= subgroup_min` → `Workgroup32`) and otherwise runs a brief on-device micro-probe on the actual scene and GPU (automatically disqualifying any candidate that overflows contacts) to pick the fastest kernel with zero hardcoded world-count thresholds. Callers can also override via `BatchConfig{ strategy = ... }`.
- **Contact-parallel & joint-parallel solver:** Active contacts are compacted
  with `subgroup.prefix_count` / `subgroup.count`. Each solver iteration
  evaluates contact impulses (`k_contact_total_impulse`) and joint constraint
  impulses (`k_joint_constraint_impulse`) in parallel, then each body gathers
  impulses over its register-resident `ContactAdj` list and joint list for
  deterministic CPU/Metal parity (< 1 mm).
- **Articulated joints, actuators & GPU control buffer:** `Joint.ball`,
  `Joint.hinge`, `Joint.slider`, and `Joint.fixed` support limits, compliance,
  passive damping, and torque/force or PD position actuators (`stiffness > 0`).
  Call `set_controls(ctrl)` from CPU or bind `control_binding()` directly in a
  composed `compute/session.Batch` so GPU RL policy kernels write actions with
  zero host sync.
- **Device-resident resets & zero-sync composition:** `save_checkpoint()` and
  `restore_worlds(first, count)` copy world ranges on-device via
  `physics_copy_worlds`. Callers can compose `encode_step`,
  `encode_save_checkpoint`, `encode_restore_worlds`, `body_binding()`, and
  `control_binding()` with external policy or observation `kernel fn`s in a
  single `compute/session.Batch` via `run_batch(...)`.

The [headless scaling sample](../../samples/physics_rollout/main.bhop) benchmarks
batched multi-world rollouts (`WorldBatch` on Metal/CPU vs. sequential
`PhysicsWorld.step`):

```sh
bhopc run --opt=2 samples/physics_rollout
bhopc test samples/physics_rollout
```

## Headless single-world simulation

A rollout can own a `PhysicsWorld`, apply actions to its bodies, advance a
fixed number of ticks with `world.step(dt)`, and read positions, velocities
or ray hits as observations. The caller chooses simulated time independently
of elapsed wall time. Episode initialization, rewards and termination belong
to the environment. Rendering is optional and can sample the resulting poses
at a different frequency.

## Capabilities
- **Rigid bodies & shapes (`body.bhop`):** `Static`, `Dynamic`, and `Kinematic`
  `RigidBody` with `Sphere`, `BoxShape` (OBB), `Capsule` (Y-aligned local
  segment + hemisphere caps), and `Plane` colliders, analytical inertia tensors,
  restitution, friction, linear/angular damping, and tight world AABBs.
- **Collision detection (`collide.bhop`, `kernels.bhop`):** AABB broadphase +
  analytical narrowphase for `Sphere`–`Sphere`, `Sphere`–`Plane`, `Box`–`Plane`
  (all 8 rotated corners), `Sphere`–`Box` (rotated OBB), rotated 15-axis OBB SAT
  `Box`–`Box`, and full `Capsule`–`Plane`/`Sphere`/`Capsule`/`Box` collisions.
- **Articulated joints & actuators (`joint.bhop`, `kernels.bhop`):** `Ball`,
  `Hinge`, `Slider`, and `Fixed` joints with limits, compliance, passive
  damping, motor/PD actuators, and self-collision suppression for linked pairs.
- **Simulation & queries (`world.bhop`):** `PhysicsWorld` with semi-implicit
  Euler integration, iterative Sequential Impulse contact + joint solver,
  positional correction, fixed-timestep accumulator (`step_fixed`), and
  `raycast(ray, max_dist)`.
