# BunnyHopper Self-Hosted Runtime (`lib/runtime`)

This package contains the BunnyHopper-written runtime implementation that
progressively replaces the C11 seed runtime frozen in `bootstrap/runtime/`.

## Architecture

- Compiled in `--freestanding` mode so runtime functions cannot implicitly
  depend on runtime helpers they are implementing.
- Exports the exact ABI symbols (`@export("bhop_...")`) expected by `bhopc`'s
  native code generator.
- Ported symbols are marked `BHOP_RT_WEAK` in `bootstrap/runtime/` so Stage-0
  and Stage-1 continue using the C seed runtime unchanged, while Stage-2,
  Stage-3, and compiled programs automatically link the strong BunnyHopper
  implementations from `lib/runtime/` ahead of the C fallback archive.
