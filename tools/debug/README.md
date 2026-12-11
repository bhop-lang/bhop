# Debugging BunnyHopper binaries with LLDB and GDB

Build with `--opt=debug` to preserve exact line numbers, stepping order, and
local variable locations on both the native and C backends:

```sh
bhopc build app.bhop -o app --opt=debug
```

## Quickest: launch via `bhopc lldb` or `bhopc gdb`

`bhopc` bundles the BunnyHopper pretty-printers (`bhop_lldb.py` and `bhop_gdb.py`) and
preloads them automatically before passing all remaining arguments straight to
the debugger:

```sh
bhopc lldb ./app
bhopc gdb ./app
bhopc /opt/homebrew/opt/llvm/bin/lldb ./app   # explicit debugger path also works
```

## Manual setup (`~/.lldbinit` / `~/.gdbinit`)

If you prefer invoking `lldb` or `gdb` directly:

- **LLDB:** add `command script import /path/to/bhop/tools/debug/bhop_lldb.py` to `~/.lldbinit`.
- **GDB:** add `source /path/to/bhop/tools/debug/bhop_gdb.py` to `~/.gdbinit`.
