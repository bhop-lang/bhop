#ifndef BHOP_BUNDLE_H
#define BHOP_BUNDLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct Compiler Compiler;

typedef struct BhopBundleEntry {
    const char *path;
    const uint8_t *data;
    size_t len;
} BhopBundleEntry;

typedef struct BhopDocEntry {
    const char *module;     /* e.g. "cheatsheet", "std/io", "pkg/http" */
    const char *name;       /* e.g. "Match", "Router", "Router.get" */
    const char *kind;       /* "guide", "struct", "enum", "interface", "type", "const", "fn" */
    const char *signature;  /* declaration line (empty for guide) */
    const char *doc;        /* extracted /// doc comment or cheatsheet section */
} BhopDocEntry;

extern const char bhop_bundle_id[];
extern const BhopBundleEntry bhop_bundle_entries[];
extern const size_t bhop_bundle_entry_count;

extern const char bhop_cheatsheet_text[];
extern const char bhop_runtime_notices_text[];
extern const BhopDocEntry bhop_doc_entries[];
extern const size_t bhop_doc_entry_count;

/* Returns the materialized directory for embedded std/, runtime/, or pkg/,
 * or NULL if extraction fails. Materializes once per bundle hash. */
const char *bundle_std_dir(Compiler *c);
const char *bundle_runtime_dir(Compiler *c);
const char *bundle_pkg_dir(Compiler *c);
const char *bundle_rt_archive(Compiler *c);

/* Default persistent user cache directory (`$XDG_CACHE_HOME/bhopc/build`,
 * `$HOME/.cache/bhopc/build`, or `/tmp/bhopc-cache-<uid>/build`), created
 * if needed. Windows uses XDG_CACHE_HOME or LOCALAPPDATA. Used by `--cache=auto` and `BHOPC_CACHE=auto`. */
const char *bundle_default_cache_dir(Compiler *c);

/* Implements `bhopc info [topic...]`. */
int bhopc_info(int argc, char **argv);

/* Implements `bhopc editor-config <editor> [--autosave] [--dry-run] [--remove]`. */
int bhopc_editor_config(int argc, char **argv);

/* Implements `bhopc lsp` (stdio Language Server Protocol server). */
int bhopc_lsp(int argc, char **argv);

/* Implements `bhopc lldb|gdb [args...]` (or `/path/to/lldb|gdb [args...]`). */
bool bhopc_is_debugger_cmd(const char *arg);
int bhopc_debugger(int argc, char **argv);

/* Implements `bhopc completions zsh|bash|fish`. */
int bhopc_completions(int argc, char **argv);

/* Implements `bhopc check|test --watch ...`. */
int bhopc_watch(int argc, char **argv);

/* Implements `bhopc derive <file.bhop>... [--check] [--stdout]`. */
int bhopc_derive(int argc, char **argv);

/* Implements `bhopc xcode [<dir>]`. */
int bhopc_xcode(int argc, char **argv);

/* Returns a confident `bhopc info ...` command suggestion for a compile error
 * (or NULL if no confident mapping applies). Writes into `buf` when needed. */
const char *bhop_info_hint(const char *slug, const char *message, char *buf, size_t cap);
/* For an undeclared name that an import of a std module or bundled package
 * would bind: the import declaration, `import "std/fmt";`. Else NULL. */
const char *bhop_import_hint(const char *slug, const char *message, char *buf, size_t cap);

#endif
