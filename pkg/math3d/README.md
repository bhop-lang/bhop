# `pkg/math3d`

Pure-BunnyHopper, zero-dependency 3D math and geometry foundation for `pkg/gfx3d`,
`pkg/physics`, and game/simulation engines.

## Contents
- **`vec.bhop`:** `Vec2`, `Vec3`, `Vec4` (`Plain`, `Eq`), `deg_to_rad`, `rad_to_deg`, `clamp_f32`, `lerp_f32`.
- **`quat.bhop`:** `Quat` (`from_axis_angle`, `from_euler`, `mul`, `rotate_vec`, `slerp`, `conjugate`, `normalize`).
- **`mat.bhop`:** Column-major `Mat4` (`from_trs`, `from_quat`, `perspective`, `orthographic`, `look_at`, `mul`, `transpose`, `transform_point`, `transform_dir`) and `Transform`.
- **`geom.bhop`:** `Ray`, `RayHit`, `Aabb`, `Sphere`, `Plane`, and ray intersections (`Aabb.intersect_ray`, `Sphere.intersect_ray`, `Plane.intersect_ray`, `intersect_ray_triangle`).
