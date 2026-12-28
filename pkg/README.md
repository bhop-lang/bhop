# First-party packages

First-party packages provide maintained functionality above the small standard
library foundation. They ship and are validated with compiler releases initially;
independent package releases can be introduced later. Their package status does
not grant std-only builtins or access to runtime internals.

## Included packages

| Import | Purpose |
|---|---|
| `pkg/collections` | ordered maps/sets, priority queues, reusable slot pools and generation-checked slabs |
| `pkg/state` | [prototype for scope-owned instances and typed IDs](state/README.md) |
| `pkg/cli` | typed command-line decoding, help and usage presentation |
| `pkg/json` | JSON codecs and token processing; `pkg/json/text` provides text helpers |
| `pkg/log` | structured logging, routing, text and JSON-lines backends |
| `pkg/par` | bounded private-result map and deterministic reduction |
| `pkg/datetime` | civil/fixed-offset date-time values and strict text codecs |
| `pkg/fft` | parallel Stockham mixed-radix Fast Fourier Transform (`f32`, `f64`) |
| `pkg/linalg` | SIMD-accelerated dense linear algebra (`f32`, `f64`, `bf16`, `f16`, FP8/FP4) |
| `pkg/metal` | Apple Silicon Metal GPU compute shaders, unified-memory buffers, and MPS GEMM |
| `pkg/webgl` | [drawing on a web page](webgl/README.md) with WebGL 2, with `kernel fn`s as the shaders |
| `pkg/ane` | Apple Neural Engine (ANE / NPU) tensor-graph execution via CoreML MIL |
| `pkg/tensor` | N-D tensors and tape-based reverse-mode autograd for Transformer workloads |
| `pkg/nn` | Llama-style Transformer layers, AdamW optimizer, LR schedules, and mmap checkpoints |
| `pkg/gguf` | zero-copy `fs.Mmap`-backed GGUF v2/v3 reader and byte-level GPT-2 BPE tokenizer |
| `pkg/quant` | GGML block dequantizers and fused GEMV (`Q8_0`, `Q4_K`–`Q6_K`, `IQ2`/`IQ3`/`IQ4_NL`, `NVFP4`, `BF16`) |
| `pkg/llm` | portable LLM types, tool calling, and OpenAI / Anthropic HTTP+SSE clients |
| `pkg/digest` | message digests: SHA-2, SHA-3, SHAKE, Keccak, and MD5 and SHA-1 for existing formats |
| `pkg/oauth` | OAuth 2.0 / OIDC PKCE (SHA-256), Base64URL, RS256/ES256 JWT/JWKS verification, loopback callbacks, and token lifecycle helpers |
| `pkg/llmserve` | local multi-architecture LLM inference engine (`inkling2_loop`, extensible via `ModelArch`) backed by `pkg/gguf` + `pkg/quant` |
| `pkg/term` | ANSI colors/styles, raw mode, key/resize/resume event decoding, and readline/reedline-style line editing |
| `pkg/tui` | full-screen terminal UI framework (constraint layout, double-buffered diffed ANSI rendering, and core widgets) built on `pkg/term` |
| `pkg/termgfx` | terminal graphics: RGB image rendering (half-block, ASCII, Braille, Kitty protocol), 2×4 Braille canvas, gradient banners, and sparklines |
| `pkg/posix` | Unix systems programming wrappers (`pty`/`forkpty`, `flock`, `rlimit`, `pipe`, `kill`/signals, `uname`, `uid`/`gid`, `umask`) |
| `pkg/math3d` | 3D vectors, quaternions, column-major `Mat4`, `Transform`, `Ray`/`Aabb`/`Sphere`/`Plane`, and ray intersections |
| `pkg/gfx3d` | Three.js-style 3D scene graph, meshes/OBJ loader, PBR/Phong materials, lights, `OrbitCamera`, and Z-buffered software rasterizer |
| `pkg/physics` | 3D rigid-body physics engine (Sphere/Box/Plane colliders, Sequential Impulse + friction solver, fixed-timestep accumulator, raycasts) |

The relocation preserves existing behavioral contracts. It does not complete
encoding/time interface redesign; see the [plan](../docs/small-stdlib-plan.md).

## Import discovery

`pkg/name` first searches for an application-root module at that path. If it has
no included source files, lookup falls back to the compiler distribution's
`pkg/name`. A module is selected as a whole: local and bundled files are not
merged. Other non-std import paths remain application-root-relative.

The distribution layout is `lib/std` and `pkg` under one root. Both frontends
locate bundled packages relative to the selected std directory:
`<std-dir>/../../pkg`. The existing `BHOPC_STD` override selects the companion
distribution too. Lookup is independent of the compiler's working directory.
Local and selected bundled source changes participate in cache invalidation.

Datetime remains an early validated foundation, not a complete calendar/timezone
library. Its README describes the supported values, codecs, and remaining work.
