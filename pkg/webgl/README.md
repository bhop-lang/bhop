# Drawing on a web page

`pkg/webgl` draws on a canvas with WebGL 2. The shaders are `kernel fn`s, which
the compiler turns into GLSL. They remain functions that the program can also
call. The package works with `--target=wasm64-web` only.

```c
import "pkg/webgl";

struct Corner { at: f32x4; tint: f32x3; }

@device(gles)
kernel fn corner(id: u32, turn: f32) Corner {
    let x: f32 = if (id == 1) 0.8 else if (id == 2) -0.8 else 0.0;
    let y: f32 = if (id == 0) 0.8 else -0.8;
    return Corner{ at = f32x4{ x + turn, y, 0.0, 1.0 }, tint = f32x3{ x + 0.5, y + 0.5, 0.6 } };
}

@device(gles)
kernel fn paint(at: f32x4, given: Corner) f32x4 { return f32x4{ given.tint.x, given.tint.y, given.tint.z, 1.0 }; }

pub fn main() void ! str {
    let program = try webgl.Program.new("corner", "paint");
    while (true) {
        let frame = webgl.next_frame() ?? return;
        webgl.clear(0.1, 0.1, 0.1);
        program.set_f32("turn", frame.x / frame.wide as f32 - 0.5);
        program.draw(.Triangles, 3);
    }
}
```

On the page:

```js
import { load } from './bhop.mjs';
import { webgl } from './webgl.mjs';

const screen = webgl(document.querySelector('canvas'));
const program = await load(fetch('app.wasm'), screen);
await program.run();
```

[`web/examples/meadow.bhop`](../../web/examples/meadow.bhop) is a longer
example, and the playground runs it.

## Shaders

[`pkg/gles`](../gles/README.md) says what a kernel needs to be a vertex or a
fragment shader and which operations it may use. On a web page the shaders are
in GLSL ES 3.00, so a few things differ:

- A kernel becomes a shader when it is marked `@device(gles)`, or named in the
  manifest as `kernel gles NAME`.
- WebGL has no compute shaders. `gles.Device.open` fails with `Unavailable`, and
  a compute kernel runs on the CPU when it is called.
- Textures with several samples a pixel are refused.

The parameters that are the same for a whole drawing are set by name:
`program.set_f32("turn", 0.5)`. A name that the shaders do not use is ignored.

## Speed

- Draw many small shapes in one call. `program.draw(.Triangles, n)` with the
  shape worked out from the vertex number is much faster than one instance per
  shape when a shape has only a few corners, above all without a GPU.
- Without a GPU the browser draws on the CPU, and the vertex shader costs the
  most. A program can watch the time between frames and draw less.

## Frames

`next_frame` waits until the browser wants a picture. Other tasks run meanwhile,
which needs JavaScript Promise Integration. It returns null once the page has
called `screen.stop()`. The frame has the time, the size in pixels and the
pointer. `key("ArrowLeft")` tells whether a key is down.

## Calling WebGL directly

`gl.bhop` declares the functions of OpenGL ES 3.0 that the package uses.
`webgl.mjs` provides more, under their C names. Declare those that you need as
`extern fn`.

## In a worker

`webgl` also takes an `OffscreenCanvas`. A worker sees no events, so pass them
on: `listen(canvas, { pointer, key })` on the page calls the two functions with
what `screen.pointer` and `screen.key` take. Call `screen.resize` when the size
changes. [`web/playground`](../../web/playground/app.mjs) does all of this.
