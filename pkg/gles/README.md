# OpenGL ES kernels

`pkg/gles` runs a `kernel fn` as a compute shader of OpenGL ES 3.1. That reaches
the integrated GPUs that neither CUDA, Metal nor D3D12 does, on Linux with Mesa
or a vendor's driver. A direct call still runs the function on the CPU.

Name the kernels in their module's `bhop.manifest`:

```text
kernel gles scale
```

`--kernel-target=gles` embeds every eligible kernel instead. A kernel that is
named and cannot be compiled is a build error that says why. Building needs no
OpenGL headers or libraries: EGL and GLES are loaded when a device is opened,
which fails with `Unavailable` where there are none. On a web page there are no
compute shaders, but shaders that draw work through [`pkg/webgl`](../webgl/README.md).

```c
import "pkg/compute";
import "pkg/gles";

kernel fn scale(src: []f32, dst: []mut f32, by: f32, i: usize) { dst[i] = src[i] * by; }

fn run(src: []f32, dst: []mut f32) void ! gles.DeviceError {
    let dev = try gles.Device.open();
    let k = try dev.prepare("scale", compute.KernelConfig{ workgroup = [3]u32{ 64, 1, 1 } });
    var a = try dev.upload_f32(src);
    var b = try dev.zeros_f32(src.len());
    try unsafe { k.dispatch([_]gles.Slice{ a.slice(), b.slice() }[..], [_]gles.Scalar{ .F32(2.0) }[..], src.len() as u32) };
    try b.download(mut dst);
}
```

## Kernels

- An indexed kernel takes one to eight slices of `f32`, `u32` or `i32`, then up
  to twelve scalars of type `f32`, `u32`, `i32`, `usize` or `u64`, and last its
  `usize` index. A map is `fn(u32) u32` or `fn(f32) f32` and works in place.
- Bodies may use structs, tuples, one-dimensional arrays, loops, and calls of
  other kernel functions, which may take the kernel's slices. Subgroup and
  workgroup operations, `f64`, `i64`, integers of 8 or 16 bits, vectors of
  more than four lanes, references and parts of slices are not supported.
- Constants of the module may be read, arrays and structs too.
- `usize` and `u64` have all their 64 bits. OpenGL ES has no such type, so they
  are pairs of words, and 64-bit multiplication and division are slow.

## Results

Integer arithmetic has the same results as on the CPU. So have `+`, `-` and `*`
on `f32` where the driver honours `precise` and does not flush subnormals, as
Mesa does; the language of the shaders does not require either. Its division,
square root and functions such as `sin` and `exp` may be off by a few units in
the last place or more.

What traps on the CPU ends the invocation, and `dispatch` or `Device.finish`
reports it: an index out of bounds, a conversion out of range, a division by
zero, a shift by the width or more, a failed assertion. The other invocations
run on, and the buffers keep what was written.

## Shaders that draw

A `kernel fn` can also be a vertex or a fragment shader. Its signature says
which; it is named in the manifest as other kernels are.

```c
struct Corner { at: f32x4; along: f32x2; }

// Vertex: takes the vertex's number, returns a struct that begins with the place.
kernel fn corner(id: u32) Corner {
    let x: f32 = if (id == 1) 3.0 else -1.0;
    let y: f32 = if (id == 2) 3.0 else -1.0;
    return Corner{ at = f32x4{ x, y, 0.0, 1.0 }, along = f32x2{ x, y } };
}

// Fragment: takes the pixel's place, returns its colour.
kernel fn sky(at: f32x4, given: Corner, zenith: f32x3, clouds: [rank 2]f32x4) f32x4 {
    let c = zenith * (given.along.y * 0.5 + 0.5) + gles.sample(clouds, given.along).xyz;
    return f32x4{ c.x, c.y, c.z, 1.0 };
}
```

`gles.shader("sky")` is its GLSL ES 3.10, or null if it was not embedded. The
program that draws compiles and links it; no device is needed. Both are still
functions that can be called, and so tested, on the CPU.

- The first parameter is `gl_VertexID` or `gl_FragCoord`. A vertex shader may
  take a `u32x2` instead of a `u32`: the vertex's number and its instance's. Points
  are one pixel wide.
- One parameter may be a struct. A vertex shader reads its fields as attributes,
  the first at location 0; a fragment shader gets what the vertex shader
  returned, by the fields' names, interpolated if they are of `f32`. The place,
  its first field, is `gl_FragCoord` there.
- The other parameters are uniforms: `zenith` is `u_zenith`.
- `min`, `max` and `pow` are the GPU's own here, so what they make of a NaN is up to it,
  and a number that does not fit the type it is converted to gives any other instead
  of trapping. Kernels that compute give the CPU's bits, and trap.
- All of these are `f32`, `u32`, `i32`, or two to four of them, as a `vec` or an
  array. Both are GLSL's vectors.
- The colour goes to location 0. What traps on the CPU gives zeros. A fragment
  shader may return `?f32x4`; null is GLSL's `discard`.
- A parameter that is a view of `f32x4` is a texture, `u_clouds` here, and is
  read by `gles.sample`, `sample_level`, `sample_grad` and `texel` if it has rank
  2. With rank 3 it is an array of layers for `sample_layer`,
  `sample_layer_grad` and `texel_layer`, a volume for `sample_volume`, or a
  texture of several samples a pixel for `texel_sample`, samples first. A
  `[rank 2]f32` is a depth texture that compares, for `sample_compare`. On the CPU
  a view has one level, is filtered linearly, and repeats.
- `gles.change_x(v)` and `change_y(v)` are `dFdx` and `dFdy`; 0 on the CPU.
  `gles.front_facing()` is `gl_FrontFacing`; true on the CPU.
- A uniform may also be a `mat` of `f32`, or an array of numbers, vectors or
  matrices.
- For more than one output a fragment shader returns a struct that begins with
  the colour, or an optional of one: field `far` is `o_far`, at the location of
  its number among the fields.

## Within a program that draws

`Device.from_current_context` uses the context that is current, so that a kernel
can fill a vertex buffer without a copy. Every call puts back the program and
the buffer bindings it found. `Buffer.native_name` is the buffer's OpenGL name;
after `Kernel.submit`, which does not wait, call `glMemoryBarrier` with the bit
for the use that follows. The context must be current whenever the device, its
kernels or its buffers are used or dropped.

`bhopc run tests/packages/gpu/gles` compares the GPU with the CPU, and
`bhopc run tests/packages/gpu/gles-draw` does so for shaders that draw.
