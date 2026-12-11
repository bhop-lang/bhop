# `pkg/termgfx`

Terminal graphics, ASCII/block banner art, Braille sub-pixel drawing, and
image rendering built on [`pkg/term`](../term/README.md) and [`pkg/tui`](../tui/README.md).

## Capabilities

- **Pixel `Image` (`image.bhop`):** Packed RGB24 buffer with bilinear `resize`,
  Netpbm loader (`P6`, `P5`, `P3`, `P2` via `Image.load_ppm` / `from_ppm_bytes`),
  and procedural generators (`gradient`, `mandelbrot`, `plasma`).
- **Terminal image renderers (`render.bhop`):**
  - `ImageView` widget rendering directly into `tui.Buffer` (with aspect-ratio
    fitting and diffed updates) in `HalfBlock` (24-bit `▀`), `Ascii`,
    `AsciiColor`, or `Braille` modes.
  - Standalone `render_image_str(img, cols, rows, mode)` for CLI output.
  - Native **Kitty Graphics Protocol** (`render_kitty`) for Ghostty, Kitty, and WezTerm.
- **Braille canvas (`braille.bhop`):** 2×4 sub-pixel `BrailleCanvas` with
  `set`, `draw_line`, `draw_rect`, `draw_circle`, `.render(area, mut buf)`, and `.render_str()`.
- **Banners & sparklines (`banner.bhop`):** 5-row block `Banner` widget with
  optional horizontal RGB gradients (`banner_str`, `banner_gradient_str`) and
  Unicode `sparkline(values)` (`▁▂▃▄▅▆▇█`).
