# `pkg/llmserve`

Local LLM inference engine package backed by `pkg/gguf`, `pkg/quant`,
`pkg/metal`, and `pkg/ptx`.

## Directory layout

- `pkg/llmserve/` — top-level facade (`arch.bhop`, `device_api.bhop` with
  architecture-agnostic `ServedModel`/`ServedState` and public type re-exports)
- `pkg/llmserve/common/` — shared GGUF/error utilities, device options, sampling,
  and shared GPU GEMV/tile/batch kernels
- `pkg/llmserve/models/inkling2/` — Inkling-2 looped-MoE (`inkling2_loop`)
  config, CPU reference, PTX engine, KV4/SWA/relative-bias attention, and snapshots
- `pkg/llmserve/models/qwen4/` — Qwen4 hybrid GDN/MoE (`qwen4exp`) config,
  CPU reference, multi-GPU PTX engine, and QSA/Flash attention

- `pkg/llmserve/cmd/llmserve/` — OpenAI-compatible HTTP/SSE local server binary
  (build with `bhopc build pkg/llmserve --bin llmserve` or `bhopc build pkg/llmserve`)

Adding a new model family means adding `pkg/llmserve/models/<family>/` with its
own `bhop.manifest` and wiring a branch into `arch.bhop` and `device_api.bhop`.

## Runnable samples

- `samples/inkling2_chat.bhop` — streaming local chat CLI
- `samples/inkling2_ptx.bhop` — PTX GPU inference CLI
