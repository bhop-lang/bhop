# 1. Overview

## 1.1 Goals

BunnyHopper is a systems programming language with these goals, in priority order
where they conflict:

1. **Safety.** Safe code has no undefined behavior. Memory errors, unguarded
   null dereferences, data races, integer overflow and out-of-bounds access are
   either impossible or trap.
2. **Scalable compile speed.** The cost of an incremental build is proportional
   to the size of the change. A language feature that requires whole-program
   analysis, or makes a module's interface depend on function bodies, is not
   admitted.
3. **Smallness.** Every feature must pay for its place. One way to do a thing is
   preferred over several.
4. **C familiarity and interoperability.** The syntax and execution model are
   recognizably C. The full C ABI is supported in both directions.
5. **Performance.** Code over plain data compiles to what equivalent C would.
   Passing a value does not copy it, and reference counting is kept out of
   hot loops by construction.

## 1.2 Non-goals

- Compiling C source. C functions are declared with `extern`; C code is
  compiled by a C compiler.
- Source compatibility with C. BunnyHopper looks like C but is a different language.
- Throwing or unwinding exceptions (errors are values with local,
  function-scoped control flow via `fail`, `try`, and `catch`), inheritance,
  macros, general compile-time execution, function overloading, implicit
  conversions, `async`/`await`, and `goto`.
- Graphics shaders. GPU support is for compute only.

## 1.3 The language in one page

```c
import "std/io";
import "pkg/par";

struct Vec2: Format { x: f32; y: f32; }          // plain value type

fn Vec2.format(self, f: mut Formatter) {          // method, read receiver
    f.print("({}, {})", self.x, self.y);
}

enum Shape {                                     // tagged union
    Circle { center: Vec2; r: f32; }
    Rect   { min: Vec2; max: Vec2; }
}

fn Shape.area(self) f32 {
    match (self) {
        Circle(c) => return 3.14159 * c.r * c.r,
        Rect(r)   => return (r.max.x - r.min.x) * (r.max.y - r.min.y),
    }
}

struct Scene { shapes: List[Shape]; title: str; }   // owned: moved, not copied

interface HasArea { fn area(self) f32; }          // Shape conforms structurally

fn total[T: HasArea](xs: []T) f32 {               // constraint-checked generics
    var sum: f32 = 0;
    for (x in xs) { sum += x.area(); }
    return sum;
}

kernel fn scale(p: Vec2, k: f32) Vec2 {           // allocation-free kernel (CPU / GPU)
    return Vec2{ x = p.x * k, y = p.y * k };
}

pub fn main() {
    var pts = List[Vec2].new();
    pts.push(Vec2{ x = 1, y = 2 });
    let scaled = par.map[List[Vec2], Vec2](0..pts.len(), pts,
                                         fn(xs, i) => scale(xs[i], 2));
    pts = scaled;
    var scene = Scene{ shapes = .new(), title = "demo" };
    scene.shapes.push(.Circle{ center = pts[0], r = 1 });
    var counts = Map[str, u64].new();
    counts.upsert(scene.title, 0) do (mut n) { n += 1; };   // a block: n is the entry, in place
    io.print("{} {}\n", pts[0], total(scene.shapes[..]));   // T inferred as Shape
}
```

## 1.4 Kinds of types and passing values

Every type falls into one of five kinds (see
[Types](03-types.md#31-type-kinds)):

| Kind | Examples | Copying | Across tasks | In kernels |
|---|---|---|---|---|
| **Plain** | integers, floats, `Vec2`, fixed arrays of plain types | implicit, bitwise | copied | yes |
| **Owned** | `List[T]`, `Map[K, V]`, `Box[T]`, `File` | only by explicit `.clone()` | moved | only via slices |
| **Counted** | `str`, `shared T`, `shared fn`, structs holding them | implicit, by retaining a handle | copied | no |
| **Scoped** | `&T`, `&mut T`, structs holding references | never: initialized at declaration, lexical to its block | no | no |
| **Parameter-only** | slices, N-dimensional views, `dyn I`, `fn`, blocks, `Scope` | never: they are the types of parameters only | no | slices, views, `fn` |

Plain and owned values live inline, like C values; what an owned value
holds on the heap, such as a `List`'s elements, belongs to it alone. A
counted value is a handle to an immutable object, shared by atomic
reference counting: `share(v)` makes one, and nothing reached through it
can change. Mutable application state belongs to one controlling task. Memory
is never freed by hand.

Storable values do not hold references into other values, so there are no
lifetime annotations and no whole-program borrow checker. Parameters are passed
with value semantics: a parameter is read (`x: T`), `mut` (`x: mut T`, written
`f(mut v)` at the call: the callee's changes become the argument's new value)
or `move`. The language guarantees that a variable, field or element given to a
read or `mut` parameter is passed by reference and not copied; arguments of one
call that overlap are copied if plain and otherwise rejected (see
[7.3](07-memory.md#73-parameters-and-arguments)). For temporary local access
into a value or collection without copying, BunnyHopper provides both *blocks* passed
down to a call (as `upsert` does above; `for` over a declared type is the same
mechanism) and *scoped lexical references* (`&T`, `&mut T`, and structs holding
them — see [7.10](07-memory.md#710-scoped-references-and-reference-bearing-structs)),
which stay bound to their block and cannot escape into heap storage, globals,
or tasks. Graphs are written with integer handles into a collection that owns
the nodes.

## 1.5 Structure of this specification

Chapters 2–6 describe the core language as a C programmer would read it.
Chapter 7 is the memory model: copies, moves, how parameters are passed,
blocks, sharing, destruction and scoped references. It is the main departure
from C. Chapters 8–9 cover generics, interfaces and errors. Chapter 10 defines
modules and the rules that make incremental compilation scale. Chapters 11–12
cover concurrency and kernels. Chapter 13 covers `unsafe` and C
interoperability. Chapter 14 covers `pure` and `hermetic` functions and
`assert`.
