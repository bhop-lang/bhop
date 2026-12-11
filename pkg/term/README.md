# `pkg/term`

Portable terminal styling, raw-mode input/event handling, and GNU readline /
reedline-style interactive line editing for BunnyHopper console applications. Designed
as the foundation for a future full-screen `pkg/tui` package.

## Capabilities

- **ANSI styling (`style.bhop`):** 16-color, 256-color, and 24-bit RGB `Color`,
  composable `Style` builder, convenience helpers (`red`, `green`, `bold`, `dim`,
  etc.), cursor/screen/synchronized-output sequences, `strip_ansi`, `char_width`,
  and `visible_width`.
- **Key, mouse, and paste decoding (`key.bhop`):** Pure byte-stream decoder
  (`decode_key`, `decode_keys`, `decode_event`) supporting UTF-8 characters,
  `Ctrl`/`Alt`/`Shift` modifiers, CSI/SS3 navigation and function keys, SGR 1006
  mouse events (`Event.Mouse`), bracketed paste (`Event.Paste`), and signal
  events (`Event.Resize`, `Event.Resume`).
- **TTY & raw mode (`tty.bhop`, `shim.c`):** `is_tty_*`, `color_enabled` (honoring
  `NO_COLOR`, `CLICOLOR_FORCE`, `TERM=dumb`), `size()`, RAII `RawMode` guard,
  `Terminal` with alt-screen/cursor/mouse/bracketed-paste/sync-update/suspend
  controls. Windows uses console virtual-terminal input and output, reports console
  resize events, and restores console modes and the output code page on leaving
  raw mode. Shell job-control suspend returns a `TermError` on Windows. Unix
  uses `SIGWINCH`/`SIGCONT` for resize and resume, and restores the terminal
  on `SIGTERM`/`SIGHUP`.
- **Interactive line editing (`editor.bhop`):** `LineEditor` with Emacs/readline
  navigation (`Ctrl-A/E/B/F/K/U/W/Y/T/P/N/L/Z`, `Alt-B/F/D/Backspace`,
  `Ctrl-Left/Right`), reverse incremental history search (`Ctrl-R` / `Ctrl-G`),
  Unicode `LineBuffer`, deduplicated persistent `History` (`load`/`save`),
  pluggable `Completer` and `Highlighter` callbacks, bracketed paste, and
  reedline-style dim inline history hints.

## Example

```c
import "std/io";
import "pkg/term";

pub fn main() {
    var ed = term.LineEditor.new();
    let prompt = term.Style.new().with_fg(.Cyan).with_bold().paint("kee> ");
    while (true) {
        let res = ed.read_line(prompt);
        match (res) {
            ok(r) => {
                match (r) {
                    Line(line) => {
                        ed.add_history(line);
                        io.print("you typed: {}\n", term.green(line));
                    },
                    Interrupted => {
                        io.print("{}\n", term.dim("(interrupted)"));
                    },
                    Eof => { break; },
                }
            },
            err(e) => {
                io.eprint("term error: {}\n", e.message);
                break;
            },
        }
    }
}
```
