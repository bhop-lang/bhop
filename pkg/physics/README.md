# `pkg/physics`

Pure-BunnyHopper 3D rigid-body physics engine built on [`pkg/math3d`](../math3d/README.md).

## Batched `@device kernel fn` simulation (CPU & Metal)

`WorldBatch` ([batch.bhop](batch.bhop), [kernels.bhop](kernels.bhop)) runs
batched multi-world rollouts using portable BunnyHopper `@device kernel fn`s
dispatched through the language's typed `dispatch(...)` builtin and
[`pkg/compute/session`](../compute/session/session.bhop):

- **Workgroup-per-world fused kernels:**
  - `physics_step_world_wg32` (`@workgroup_size(32, 8)`, ~8.1 KiB `@workgroup` SRAM,
    0 barriers during contact compaction) for `body_count <= 32` (`MAX_WG32_CONTACTS = 128`).
  - `physics_step_world_wg` (`@workgroup_size(64, 4)`, ~14.9 KiB `@workgroup` SRAM,
    double-buffered subgroup counts) for `33 <= body_count <= 64` (`MAX_WG_CONTACTS = 224`).
  - Each workgroup owns one world and executes `ticks` fixed substeps entirely
    in `@workgroup` shared memory without global atomics.
- **Contact-parallel solver & register adjacency gather:** Active contacts are
  compacted with `subgroup.prefix_count` / `subgroup.count`. Each solver
  iteration evaluates `k_contact_total_impulse` in parallel across active
  contacts, then each body gathers impulses over its register-resident
  `ContactAdj` list ($O(\text{degree})$) and applies `k_inv_inertia` once.
- **Device-resident resets & zero-sync composition:** `save_checkpoint()` and
  `restore_worlds(first, count)` copy world ranges on-device via
  `physics_copy_worlds`. Callers can compose `encode_step`,
  `encode_save_checkpoint`, `encode_restore_worlds`, and `body_binding()` with
  external policy or observation `kernel fn`s in a single `compute/session.Batch`
  via `run_batch(...)`, checking `check_overflow()` at episode boundaries.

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
  `RigidBody` with `Sphere`, `BoxShape` (OBB), and `Plane` colliders, diagonal
  inertia tensors, restitution, friction, linear/angular damping, and world AABBs.
- **Collision detection (`collide.bhop`):** AABB broadphase + analytical
  narrowphase for `Sphere`–`Sphere`, `Sphere`–`Plane`, `Box`–`Plane` (all 8
  rotated corners for tumbling torque), `Sphere`–`Box` (rotated OBB), and `Box`–`Box`.
- **Simulation & queries (`world.bhop`):** `PhysicsWorld` with semi-implicit
  Euler integration, iterative Sequential Impulse normal + Coulomb friction
  solver, positional correction, fixed-timestep accumulator (`step_fixed`), and
  `raycast(ray, max_dist)`.
