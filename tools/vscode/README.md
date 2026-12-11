# BunnyHopper editing support for VS Code (and Cursor)

Zero-dependency VS Code extension providing `.bhop` syntax highlighting,
language configuration (comments, brackets, indentation), and live LSP support
via `bhopc lsp` (diagnostics, hover docs, and `bhopc fmt` formatting).

## Install via `bhopc`

`bhopc` bundles this extension and installs it directly into your local
extensions directory without modifying `settings.json`:

```sh
bhopc editor-config vscode             # install into ~/.vscode/extensions/bhop.bhop-0.1.0
bhopc editor-config cursor             # install into ~/.cursor/extensions/bhop.bhop-0.1.0
bhopc editor-config vscode --dry-run   # preview paths without writing
bhopc editor-config vscode --remove    # uninstall cleanly
```

Then reload VS Code (`Cmd+Shift+P` / `Ctrl+Shift+P` → **Developer: Reload Window**).

## Formatting

- Run **Format Document** (`Shift+Alt+F` / `Shift+Option+F`) in any `.bhop` file.
- Standard VS Code **Format on Save** (`"editor.formatOnSave": true`) works automatically.
- If `bhopc` is not on your `PATH`, set `"bhop.compiler": "/path/to/bhopc"` in VS Code settings.
