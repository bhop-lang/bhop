# BunnyHopper editing support for Neovim

This plugin recognizes BunnyHopper source files (`.bhop`), colors their syntax, sets
four-space indentation and comment defaults, and integrates `bhopc fmt` for
canonical formatting. It needs only Neovim and this checkout: there is no build
step or plugin dependency.

It does **not** check types or provide language-server features such as
completion and go-to-definition. It does not add key mappings. Both the Neovim
filetype and syntax names are `bhop`.

## Install and try it

### Fastest: install via `bhopc`

`bhopc` bundles this Neovim package and can install it directly into Neovim's
native `site/pack/bhop/start/bhop` directory without touching your `init.lua`:

```sh
bhopc editor-config nvim             # install (add --autosave for format-on-save)
bhopc editor-config nvim --dry-run   # preview paths without writing
bhopc editor-config nvim --remove    # uninstall cleanly
```

### Alternative: symlink this checkout

A native package is a directory Neovim loads automatically at startup. From the
**repository root**, on Linux or macOS with the default Neovim app name:

```sh
pack_dir="${XDG_DATA_HOME:-$HOME/.local/share}/nvim/site/pack/local/start"
mkdir -p "$pack_dir"
ln -s "$(pwd)/tools/nvim" "$pack_dir/bhop"
nvim samples/pipeline.bhop
```

The link must point to **`tools/nvim`**, not the repository root: this directory
contains the runtime files Neovim expects. It follows changes in this checkout;
remove the link to uninstall. If `bhop` already exists at that destination,
inspect the existing installation rather than overwriting it.

In the source buffer, run:

```vim
:set filetype? syntax?
```

Both values should be `bhop`. If your configuration disables filetype
plugins or syntax highlighting, enable them in your configuration:

```vim
filetype plugin on
syntax enable
```

### Alternative: load the checkout in `init.lua`

Instead of making a package link, add this near the beginning of `init.lua`,
before filetype setup and before opening source buffers:

```lua
vim.opt.runtimepath:prepend("/absolute/path/to/bhop/tools/nvim")
vim.cmd("filetype plugin on")
vim.cmd("syntax enable")
```

Replace the path with your checkout location. `runtimepath` is Neovim's search
path for plugins and syntax files. Plugin managers can likewise use `tools/nvim`
as the runtime directory of a local checkout.

## What changes in a BunnyHopper buffer

- **Highlighting:** keywords, contracts, attributes, operators, punctuation,
  common built-in type names, and names that look like function calls.
- **Literals:** integer and floating-point forms, strings and character
  literals (including C and byte forms), escapes, and multiline raw strings
  with matching hash delimiters. Raw contents have no escape highlighting;
  unfinished ordinary literals recover at the next line.
- **Comments:** line, documentation, and non-nesting block comments, with
  `TODO`, `FIXME`, `XXX`, and `NOTE` highlighted inside comments.
- **Comment and file settings:** `commentstring=// %s`, line/block `comments`,
  and `.bhop` in `suffixesadd`, which helps commands find source files.
- **Indentation:** spaces, with `shiftwidth`, `softtabstop`, and `tabstop` set
  to 4. Neovim's `autoindent` and `smartindent` provide basic brace indentation.
- **Formatting (`bhopc fmt --stdin`):**
  - `formatprg` is set to `bhopc fmt --stdin`, so `gggqG` formats the buffer in
    place.
  - `:BhopFmt` formats the current buffer in place while preserving cursor and
    scroll position (leaving the buffer untouched on syntax errors).
  - Format-on-save is opt-in: set `vim.g.bhop_fmt_autosave = 1` (or
    `let g:bhop_fmt_autosave = 1`) to run `:BhopFmt` on `BufWritePre`.
  - If `bhopc` is not on `PATH`, point to it with
    `vim.g.bhop_compiler = "/path/to/bhopc"`.
  - For [`conform.nvim`](https://github.com/stevearc/conform.nvim) users:

    ```lua
    formatters_by_ft = { bhop = { "bhopc" } },
    formatters = {
      bhopc = { command = "bhopc", args = { "fmt", "--stdin" }, stdin = true },
    },
    ```

These options are buffer-local and are undone when changing the filetype.
Automatic `.bhop` detection handles new and existing files without replacing an
explicitly assigned filetype.

## Limits and customization

Highlighting is **lexical**: it recognizes text patterns, not the meaning of
names. It cannot tell when a built-in name is shadowed by a local declaration,
resolve user-defined types, or validate malformed numbers and Unicode escape
values. A colored call name is only a visual hint.

Simple contextual forms (`[rank 2]T`, `[scoped W: ...]`, and `scope fail_fast`)
are recognized in their syntactic positions. Ranges (`1..2`) and tuple access
(`t.0.1`) keep their dots; tuple-access context across whitespace and comments
is not fully parsed.

Syntax state is read from the start of the buffer to handle arbitrarily long
raw strings and block comments. This favors correctness over random-access
performance in very large files; it is not incremental parsing.

All `bhop*` highlight groups default to standard groups, leaving your
colorscheme in control. To change colors, put overrides in a `ColorScheme`
autocommand or `after/syntax/bhop.vim` in your Neovim configuration:

```vim
highlight! link bhopContract Statement
highlight! link bhopDocComment Comment
```

To change indentation, put buffer-local settings in
`after/ftplugin/bhop.vim` (or its Lua equivalent):

```vim
setlocal shiftwidth=2 softtabstop=2 tabstop=2
```

## Troubleshooting

- Wrong filetype? `:verbose set filetype?` shows where the value was set.
  Use `:setfiletype bhop` to assign it, or `:setlocal filetype=bhop` to
  replace an already assigned type.
- Plugin not loading? `:scriptnames` lists loaded runtime files. Check that the
  package link points to `tools/nvim` and restart Neovim after installation.
- Unexpected colors? `:syntax list bhopString` shows the string rules;
  check your colorscheme and any `after/syntax` overrides too.

## Tests and maintenance

From the **repository root**, with `nvim` on `PATH`:

```sh
sh tools/nvim/tests/run.sh
```

The tests check syntax groups, detection, indentation while editing, option
isolation and undo, literal boundaries, and real samples. They also test native
package loading in temporary XDG directories, without touching your Neovim
configuration or running BunnyHopper programs. The plugin uses Vimscript and is
intended to work in Vim too, but Vim has not been tested.

For language rules and keyword definitions, consult
[lexical structure](../../spec/02-lexical.md),
[`token.h`](../../bootstrap/src/token.h), and
[`program.c`](../../bootstrap/src/program.c).
