# `pkg/tui`

Full-screen terminal user interface library built on top of [`pkg/term`](../term/README.md).

## Capabilities

- **Constraint layout (`layout.bhop`):** `Rect`, `center`, `split_vertical`, and
  `split_horizontal` with `Length`, `Min`, `Percentage`, and `Fill` constraints.
- **Double-buffered diffed rendering (`buffer.bhop`):** `Cell`, `Buffer` (with
  wide-character `skip` cell handling), and `diff_ansi` emitting only changed
  cells inside synchronized terminal updates (`\x1b[?2026h` / `l`).
- **Core widgets (`widgets.bhop`, `widgets_extra.bhop`, `rich.bhop`):**
  `Block` (`Plain`/`Rounded`/`Double` borders + titles), `Paragraph`,
  `RichText` (`Span` / `Line` mixed-style text), `ListView`, `Table`
  (column constraints, header, selectable scrolling rows), `Tabs` (with mouse
  `hit_test`), `Modal` (centered overlay), `Gauge`, `TextInput` (backed by
  `term.LineBuffer`), `Spinner`, `ScrollBar`, and `StatusBar`.
- **Design tokens & themes (`theme.bhop`):** Semantic `ColorTokens`,
  `BorderTokens`, and `SpacingTokens` bundled in `Theme` with built-in presets
  (`Theme.ansi()`, `Theme.dark()`, `Theme.light()`, `Theme.nord()`,
  `Theme.catppuccin_mocha()`, `Theme.tokyo_night()`, `Theme.monochrome()`),
  `Theme.by_name(...)`, `Theme.auto()` (respects `NO_COLOR` and `$BHOP_THEME`),
  and one-line widget theming helpers (`theme.block(...)`, `theme.gauge(...)`,
  `theme.apply_list(...)`, `theme.apply_input(...)`).
- **RAII `Screen` runner (`app.bhop`):** `Screen.enter(mouse)` manages raw mode,
  alt-screen, hidden cursor, bracketed paste, optional SGR mouse tracking,
  resize/resume buffer reallocation, and `screen.draw() do (buf, area) { ... }`.

## Example

```c
import "pkg/term";
import "pkg/tui";

pub fn main() {
    var screen = match (tui.Screen.enter(true)) {
        ok(s) => s,
        err(_) => return,
    };
    while (true) {
        _ = screen.draw() do (mut buf, area) {
            let inner = tui.Block.new().with_title("Hello").with_borders(.Rounded).render(area, mut buf);
            tui.Paragraph.new("Press q to quit.").render(inner, mut buf);
        };
        if let (ok(ev) = screen.read_event(100)) {
            if let (Key(k) = ev) {
                if (k.is_ctrl('c') || k.eq(term.KeyEvent.plain(.Char('q')))) {
                    break;
                }
            }
        }
    }
}
```
