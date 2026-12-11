#define _POSIX_C_SOURCE 200809L
#include "base.h"
#include "bundle.h"
#include "manifest.h"
#include "platform.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <sys/stat.h>
#else
#include <errno.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

static void print_editor_usage(void)
{
    printf("usage: bhopc editor-config <editor> [--autosave] [--dry-run] [--remove]\n\n"
           "Supported editors:\n"
           "  nvim    Install the BunnyHopper Neovim package (syntax, indentation, :BhopFmt)\n"
           "          into Neovim's native site/pack/bhop/start/bhop directory.\n"
           "          Does not modify your init.lua or init.vim.\n"
           "  vscode  Install the BunnyHopper VS Code extension (syntax, bhopc fmt formatter)\n"
           "          into ~/.vscode/extensions/bhop.bhop-0.1.0.\n"
           "          Does not modify your settings.json.\n"
           "  cursor  Install the same extension into ~/.cursor/extensions/bhop.bhop-0.1.0.\n"
           "  xcode   Install bhop_lldb.py into ~/.config/bhop/ and add a managed\n"
           "          'command script import' block to ~/.lldbinit so Xcode's\n"
           "          debugger formats BunnyHopper str, List[T], and Map[K, V] values.\n\n"
           "Options:\n"
           "  --autosave  Enable format-on-save automatically (nvim)\n"
           "  --dry-run   Show target paths without modifying disk\n"
           "  --remove    Uninstall the managed BunnyHopper editor package\n");
}

static const BhopBundleEntry *find_bundle_entry(const char *path)
{
    for (size_t i = 0; i < bhop_bundle_entry_count; i++) {
        if (strcmp(bhop_bundle_entries[i].path, path) == 0)
            return &bhop_bundle_entries[i];
    }
    return NULL;
}

static bool valid_appname(const char *s)
{
    if (!s || !*s || strcmp(s, ".") == 0 || strcmp(s, "..") == 0)
        return false;
    for (const char *p = s; *p; p++) {
        if (*p == '/' || *p == '\\')
            return false;
    }
    return true;
}

static bool resolve_nvim_pack_dir(char *out, size_t cap)
{
    const char *app = getenv("NVIM_APPNAME");
    if (!app || !*app)
        app = "nvim";
    if (!valid_appname(app)) {
        fprintf(stderr, "bhopc editor-config: invalid NVIM_APPNAME: %s\n", app);
        return false;
    }

#ifdef _WIN32
    char base[2048];
    if (!platform_windows_env_path(L"LOCALAPPDATA", base, sizeof base) || !base[0]) {
        fprintf(stderr, "bhopc editor-config: LOCALAPPDATA is not set\n");
        return false;
    }
    int n = snprintf(out, cap, "%s/%s-data/site/pack/bhop/start/bhop", base, app);
#else
    const char *xdg = getenv("XDG_DATA_HOME");
    int n;
    if (xdg && *xdg) {
        n = snprintf(out, cap, "%s/%s/site/pack/bhop/start/bhop", xdg, app);
    } else {
        const char *home = getenv("HOME");
        if (!home || !*home) {
            fprintf(stderr, "bhopc editor-config: neither XDG_DATA_HOME nor HOME is set\n");
            return false;
        }
        n = snprintf(out, cap, "%s/.local/share/%s/site/pack/bhop/start/bhop", home, app);
    }
#endif
    if (n <= 0 || (size_t)n >= cap) {
        fprintf(stderr, "bhopc editor-config: resolved Neovim package path is too long\n");
        return false;
    }
    return true;
}

static const char autosave_vim[] =
    "\" Installed by `bhopc editor-config nvim --autosave`.\n"
    "if !exists('g:bhop_fmt_autosave')\n"
    "  let g:bhop_fmt_autosave = 1\n"
    "endif\n";

static int editor_config_nvim(bool autosave, bool dry_run, bool remove_pkg)
{
    static const struct { const char *rel_dir; const char *rel_file; const char *bundle_path; } files[] = {
        { "ftdetect", "ftdetect/bhop.vim", "editor/nvim/ftdetect/bhop.vim" },
        { "ftplugin", "ftplugin/bhop.vim", "editor/nvim/ftplugin/bhop.vim" },
        { "syntax",   "syntax/bhop.vim",   "editor/nvim/syntax/bhop.vim" },
    };

    char root[4096];
    if (!resolve_nvim_pack_dir(root, sizeof root))
        return 1;

    if (remove_pkg) {
        if (platform_file_kind(root) == PLATFORM_MISSING) {
            printf("BunnyHopper Neovim package is not installed at %s\n", root);
            return 0;
        }
        if (dry_run) {
            printf("Would remove BunnyHopper Neovim package at %s\n", root);
            return 0;
        }
        char path[4352];
        for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
            snprintf(path, sizeof path, "%s/%s", root, files[i].rel_file);
            platform_unlink_file(path);
            snprintf(path, sizeof path, "%s/%s", root, files[i].rel_dir);
            platform_remove_entry(path);
        }
        snprintf(path, sizeof path, "%s/plugin/bhop_autosave.vim", root);
        platform_unlink_file(path);
        snprintf(path, sizeof path, "%s/plugin", root);
        platform_remove_entry(path);

        /* Remove empty managed directories up to `pack/bhop`. */
        platform_remove_entry(root);
        char *slash = strrchr(root, '/');
        if (slash) {
            *slash = '\0';
            platform_remove_entry(root); /* start */
            slash = strrchr(root, '/');
            if (slash) {
                *slash = '\0';
                platform_remove_entry(root); /* pack/bhop */
            }
        }
        printf("Removed BunnyHopper Neovim package.\n");
        return 0;
    }

    if (dry_run) {
        printf("Would install BunnyHopper Neovim package into %s:\n", root);
        for (size_t i = 0; i < sizeof files / sizeof files[0]; i++)
            printf("  %s/%s\n", root, files[i].rel_file);
        if (autosave)
            printf("  %s/plugin/bhop_autosave.vim\n", root);
        printf("Your init.lua / init.vim will not be modified.\n");
        return 0;
    }

    char path[4352];
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        const BhopBundleEntry *e = find_bundle_entry(files[i].bundle_path);
        if (!e) {
            fprintf(stderr, "bhopc editor-config: missing bundled asset %s\n", files[i].bundle_path);
            return 2;
        }
        snprintf(path, sizeof path, "%s/%s", root, files[i].rel_dir);
        if (!platform_make_dirs(path)) {
            fprintf(stderr, "bhopc editor-config: cannot create directory %s\n", path);
            return 1;
        }
        snprintf(path, sizeof path, "%s/%s", root, files[i].rel_file);
        if (!platform_write_atomic(path, e->data, e->len, NULL, 0, PLATFORM_WRITE_DATA)) {
            fprintf(stderr, "bhopc editor-config: cannot write %s\n", path);
            return 1;
        }
    }

    if (autosave) {
        snprintf(path, sizeof path, "%s/plugin", root);
        if (!platform_make_dirs(path)) {
            fprintf(stderr, "bhopc editor-config: cannot create directory %s\n", path);
            return 1;
        }
        snprintf(path, sizeof path, "%s/plugin/bhop_autosave.vim", root);
        if (!platform_write_atomic(path, autosave_vim, sizeof autosave_vim - 1,
                                   NULL, 0, PLATFORM_WRITE_DATA)) {
            fprintf(stderr, "bhopc editor-config: cannot write %s\n", path);
            return 1;
        }
    } else {
        snprintf(path, sizeof path, "%s/plugin/bhop_autosave.vim", root);
        platform_unlink_file(path);
        snprintf(path, sizeof path, "%s/plugin", root);
        platform_remove_entry(path);
    }

    printf("Installed BunnyHopper Neovim package to:\n  %s\n\n", root);
    printf("Neovim loads this package automatically (no init.lua edits needed).\n");
    printf("In any .bhop buffer: :BhopFmt or gggqG formats with 'bhopc fmt --stdin'.\n");
    if (autosave)
        printf("Format-on-save is enabled (re-run without --autosave to disable).\n");
    else
        printf("Tip: pass --autosave (or set vim.g.bhop_fmt_autosave = 1) for format-on-save.\n");
    printf("To uninstall: bhopc editor-config nvim --remove\n");
    return 0;
}

static bool resolve_vscode_ext_dir(const char *dotdir, char *out, size_t cap)
{
#ifdef _WIN32
    char home[2048];
    if (!platform_windows_env_path(L"USERPROFILE", home, sizeof home) || !home[0]) {
        fprintf(stderr, "bhopc editor-config: USERPROFILE is not set\n");
        return false;
    }
    int n = snprintf(out, cap, "%s/%s/extensions/bhop.bhop-0.1.0", home, dotdir);
#else
    const char *home = getenv("HOME");
    if (!home || !*home) {
        fprintf(stderr, "bhopc editor-config: HOME is not set\n");
        return false;
    }
    int n = snprintf(out, cap, "%s/%s/extensions/bhop.bhop-0.1.0", home, dotdir);
#endif
    if (n <= 0 || (size_t)n >= cap) {
        fprintf(stderr, "bhopc editor-config: resolved extension path is too long\n");
        return false;
    }
    return true;
}

static int editor_config_vscode(const char *label, const char *dotdir, bool dry_run, bool remove_pkg)
{
    static const struct { const char *rel_dir; const char *rel_file; const char *bundle_path; } files[] = {
        { NULL,       "package.json",                  "editor/vscode/package.json" },
        { NULL,       "language-configuration.json",   "editor/vscode/language-configuration.json" },
        { NULL,       "extension.js",                  "editor/vscode/extension.js" },
        { "syntaxes", "syntaxes/bhop.tmLanguage.json", "editor/vscode/syntaxes/bhop.tmLanguage.json" },
    };

    char root[4096];
    if (!resolve_vscode_ext_dir(dotdir, root, sizeof root))
        return 1;

    if (remove_pkg) {
        if (platform_file_kind(root) == PLATFORM_MISSING) {
            printf("BunnyHopper %s extension is not installed at %s\n", label, root);
            return 0;
        }
        if (dry_run) {
            printf("Would remove BunnyHopper %s extension at %s\n", label, root);
            return 0;
        }
        char path[4352];
        for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
            snprintf(path, sizeof path, "%s/%s", root, files[i].rel_file);
            platform_unlink_file(path);
        }
        snprintf(path, sizeof path, "%s/syntaxes", root);
        platform_remove_entry(path);
        platform_remove_entry(root);
        printf("Removed BunnyHopper %s extension.\n", label);
        return 0;
    }

    if (dry_run) {
        printf("Would install BunnyHopper %s extension into %s:\n", label, root);
        for (size_t i = 0; i < sizeof files / sizeof files[0]; i++)
            printf("  %s/%s\n", root, files[i].rel_file);
        printf("Your settings.json will not be modified.\n");
        return 0;
    }

    if (!platform_make_dirs(root)) {
        fprintf(stderr, "bhopc editor-config: cannot create directory %s\n", root);
        return 1;
    }

    char path[4352];
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        const BhopBundleEntry *e = find_bundle_entry(files[i].bundle_path);
        if (!e) {
            fprintf(stderr, "bhopc editor-config: missing bundled asset %s\n", files[i].bundle_path);
            return 2;
        }
        if (files[i].rel_dir) {
            snprintf(path, sizeof path, "%s/%s", root, files[i].rel_dir);
            if (!platform_make_dirs(path)) {
                fprintf(stderr, "bhopc editor-config: cannot create directory %s\n", path);
                return 1;
            }
        }
        snprintf(path, sizeof path, "%s/%s", root, files[i].rel_file);
        if (!platform_write_atomic(path, e->data, e->len, NULL, 0, PLATFORM_WRITE_DATA)) {
            fprintf(stderr, "bhopc editor-config: cannot write %s\n", path);
            return 1;
        }
    }

    printf("Installed BunnyHopper %s extension to:\n  %s\n\n", label, root);
    printf("Reload %s ('Developer: Reload Window') to activate.\n", label);
    printf("Format Document and Format on Save use 'bhopc fmt --stdin' (set 'bhop.compiler' if not on PATH).\n");
    printf("To uninstall: bhopc editor-config %s --remove\n",
           strcmp(dotdir, ".cursor") == 0 ? "cursor" : "vscode");
    return 0;
}

static int editor_config_xcode(bool dry_run, bool remove_pkg)
{
    const char *home = getenv("HOME");
    if (!home || !*home) {
        fprintf(stderr, "bhopc editor-config xcode: HOME environment variable is not set\n");
        return 1;
    }

    char cfg_dir[4096], script_path[4200], lldbinit[4200];
    snprintf(cfg_dir, sizeof cfg_dir, "%s/.config/bhop", home);
    snprintf(script_path, sizeof script_path, "%s/bhop_lldb.py", cfg_dir);
    snprintf(lldbinit, sizeof lldbinit, "%s/.lldbinit", home);

    const char *begin_mark = "# >>> bhop-lldb >>>";
    const char *end_mark = "# <<< bhop-lldb <<<";

    if (dry_run) {
        if (remove_pkg) {
            printf("Would remove managed BunnyHopper LLDB block from:\n  %s\n", lldbinit);
            printf("Would remove:\n  %s\n", script_path);
        } else {
            printf("Would install BunnyHopper LLDB pretty-printers to:\n  %s\n", script_path);
            printf("Would add managed 'command script import' block to:\n  %s\n", lldbinit);
        }
        return 0;
    }

    /* Read existing ~/.lldbinit (if present) and strip any existing managed block. */
    char *old_text = NULL;
    size_t old_len = 0;
    FILE *rf = fopen(lldbinit, "rb");
    if (rf) {
        fseek(rf, 0, SEEK_END);
        long sz = ftell(rf);
        if (sz > 0) {
            fseek(rf, 0, SEEK_SET);
            old_text = malloc((size_t)sz + 1);
            if (old_text) {
                old_len = fread(old_text, 1, (size_t)sz, rf);
                old_text[old_len] = '\0';
            }
        }
        fclose(rf);
    }

    size_t out_cap = old_len + strlen(script_path) + 256;
    char *out = malloc(out_cap);
    if (!out)
        fatal("out of memory");
    size_t out_len = 0;

    if (old_text && old_len > 0) {
        const char *p = old_text;
        bool in_block = false;
        while (*p) {
            const char *nl = strchr(p, '\n');
            size_t llen = nl ? (size_t)(nl - p) : strlen(p);
            size_t trim = (llen > 0 && p[llen - 1] == '\r') ? llen - 1 : llen;
            if (!in_block && trim == strlen(begin_mark) && memcmp(p, begin_mark, trim) == 0) {
                in_block = true;
            } else if (in_block && trim == strlen(end_mark) && memcmp(p, end_mark, trim) == 0) {
                in_block = false;
            } else if (!in_block) {
                memcpy(out + out_len, p, llen);
                out_len += llen;
                if (nl)
                    out[out_len++] = '\n';
            }
            if (!nl)
                break;
            p = nl + 1;
        }
    }
    free(old_text);

    if (remove_pkg) {
        if (platform_file_kind(lldbinit) == PLATFORM_FILE) {
            if (!platform_write_atomic(lldbinit, out, out_len, NULL, 0, PLATFORM_WRITE_DATA)) {
                free(out);
                fprintf(stderr, "bhopc editor-config xcode: cannot update %s\n", lldbinit);
                return 1;
            }
        }
        free(out);
        if (platform_file_kind(script_path) == PLATFORM_FILE)
            remove(script_path);
        printf("Removed BunnyHopper LLDB configuration from:\n  %s\n  %s\n", lldbinit, script_path);
        return 0;
    }

    const BhopBundleEntry *e = find_bundle_entry("debug/bhop_lldb.py");
    if (!e) {
        free(out);
        fprintf(stderr, "bhopc editor-config xcode: missing bundled debug/bhop_lldb.py\n");
        return 2;
    }
    if (!platform_make_dirs(cfg_dir)) {
        free(out);
        fprintf(stderr, "bhopc editor-config xcode: cannot create directory %s\n", cfg_dir);
        return 1;
    }
    if (!platform_write_atomic(script_path, e->data, e->len, NULL, 0, PLATFORM_WRITE_DATA)) {
        free(out);
        fprintf(stderr, "bhopc editor-config xcode: cannot write %s\n", script_path);
        return 1;
    }

    if (out_len > 0 && out[out_len - 1] != '\n')
        out[out_len++] = '\n';
    int added = snprintf(out + out_len, out_cap - out_len,
                         "%s\ncommand script import %s\n%s\n",
                         begin_mark, script_path, end_mark);
    if (added > 0)
        out_len += (size_t)added;

    if (!platform_write_atomic(lldbinit, out, out_len, NULL, 0, PLATFORM_WRITE_DATA)) {
        free(out);
        fprintf(stderr, "bhopc editor-config xcode: cannot write %s\n", lldbinit);
        return 1;
    }
    free(out);

    printf("Installed BunnyHopper LLDB pretty-printers for Xcode:\n");
    printf("  %s\n  %s\n\n", script_path, lldbinit);
    printf("Xcode's debugger (and standalone lldb) will now format BunnyHopper str, List[T], and Map[K, V].\n");
    printf("To generate an Xcode project for a BunnyHopper package: bhopc xcode\n");
    printf("To uninstall: bhopc editor-config xcode --remove\n");
    return 0;
}

int bhopc_editor_config(int argc, char **argv)
{
    const char *editor = NULL;
    bool autosave = false;
    bool dry_run = false;
    bool remove_pkg = false;

    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            print_editor_usage();
            return 0;
        } else if (strcmp(a, "--autosave") == 0) {
            autosave = true;
        } else if (strcmp(a, "--dry-run") == 0) {
            dry_run = true;
        } else if (strcmp(a, "--remove") == 0) {
            remove_pkg = true;
        } else if (a[0] == '-') {
            fprintf(stderr, "bhopc editor-config: unknown option: %s\n", a);
            return 2;
        } else if (!editor) {
            editor = a;
        } else {
            fprintf(stderr, "bhopc editor-config: unexpected argument: %s\n", a);
            return 2;
        }
    }

    if (!editor) {
        print_editor_usage();
        return 0;
    }

    if (strcmp(editor, "nvim") == 0 || strcmp(editor, "neovim") == 0)
        return editor_config_nvim(autosave, dry_run, remove_pkg);
    if (strcmp(editor, "vscode") == 0 || strcmp(editor, "code") == 0)
        return editor_config_vscode("VS Code", ".vscode", dry_run, remove_pkg);
    if (strcmp(editor, "cursor") == 0)
        return editor_config_vscode("Cursor", ".cursor", dry_run, remove_pkg);
    if (strcmp(editor, "xcode") == 0)
        return editor_config_xcode(dry_run, remove_pkg);

    fprintf(stderr, "bhopc editor-config: unsupported editor '%s' (supported: nvim, vscode, cursor, xcode)\n", editor);
    return 2;
}

/* ---- `bhopc lldb|gdb` (or `/path/to/lldb|gdb`) debugger wrapper --------- */

static int detect_debugger_kind(const char *cmd)
{
    if (!cmd || !*cmd)
        return 0;
    const char *base = cmd;
    for (const char *p = cmd; *p; p++) {
        if (*p == '/' || *p == '\\')
            base = p + 1;
    }
    if (strncmp(base, "lldb", 4) == 0 &&
        (base[4] == '\0' || base[4] == '-' || base[4] == '.'))
        return 1; /* LLDB */
    if (strncmp(base, "gdb", 3) == 0 &&
        (base[3] == '\0' || base[3] == '-' || base[3] == '.'))
        return 2; /* GDB */
    return 0;
}

bool bhopc_is_debugger_cmd(const char *arg)
{
    return detect_debugger_kind(arg) != 0;
}

int bhopc_debugger(int argc, char **argv)
{
    int kind = (argc >= 2) ? detect_debugger_kind(argv[1]) : 0;
    if (!kind) {
        fprintf(stderr, "bhopc: expected lldb or gdb\n");
        return 2;
    }

    const char *script_name = (kind == 1) ? "bhop_lldb.py" : "bhop_gdb.py";
    const char *bundle_path = (kind == 1) ? "debug/bhop_lldb.py" : "debug/bhop_gdb.py";
    const BhopBundleEntry *e = find_bundle_entry(bundle_path);
    if (!e) {
        fprintf(stderr, "bhopc: missing bundled debugger script %s\n", bundle_path);
        return 2;
    }

    char tdir[4096];
    if (!platform_temp_dir(tdir, sizeof tdir)) {
        fprintf(stderr, "bhopc: cannot locate temporary directory\n");
        return 2;
    }
    char dir[4200];
    snprintf(dir, sizeof dir, "%s/bhopc-debug-%s", tdir, bhop_bundle_id);
    if (!platform_make_dirs(dir)) {
        fprintf(stderr, "bhopc: cannot create directory %s\n", dir);
        return 2;
    }
    char script_path[4352];
    snprintf(script_path, sizeof script_path, "%s/%s", dir, script_name);
    if (platform_file_kind(script_path) != PLATFORM_FILE) {
        if (!platform_write_atomic(script_path, e->data, e->len, NULL, 0, PLATFORM_WRITE_DATA)) {
            fprintf(stderr, "bhopc: cannot write %s\n", script_path);
            return 2;
        }
    }

    char init_cmd[4500];
    if (kind == 1)
        snprintf(init_cmd, sizeof init_cmd, "command script import %s", script_path);
    else
        snprintf(init_cmd, sizeof init_cmd, "source %s", script_path);

    /* child_argv = [argv[1], "-o"/"-ex", init_cmd, argv[2..argc-1], NULL] */
    size_t extra = (argc > 2) ? (size_t)(argc - 2) : 0;
    char **child = malloc((extra + 4) * sizeof *child);
    if (!child)
        fatal("out of memory");
    size_t n = 0;
    child[n++] = argv[1];
    child[n++] = (kind == 1) ? "-o" : "-ex";
    child[n++] = init_cmd;
    for (int i = 2; i < argc; i++)
        child[n++] = argv[i];
    child[n] = NULL;

#ifdef _WIN32
    int rc = platform_run_wait(child, NULL, 0);
    free(child);
    if (rc < 0) {
        fprintf(stderr, "bhopc: cannot launch '%s'\n", argv[1]);
        return 2;
    }
    return rc;
#else
    execvp(child[0], child);
    fprintf(stderr, "bhopc: cannot exec '%s': %s\n", child[0], strerror(errno));
    free(child);
    return 127;
#endif
}

/* ---- `bhopc completions zsh|bash|fish` ---------------------------------- */

static void print_info_topics_words(void)
{
    printf("cheatsheet tutorial spec str bytes Error cstr");
    const char *last_mod = NULL;
    for (size_t i = 0; i < bhop_doc_entry_count; i++) {
        const BhopDocEntry *e = &bhop_doc_entries[i];
        if (strcmp(e->kind, "topic") == 0)
            printf(" %s", e->name);
        else if (strncmp(e->module, "std/", 4) == 0 || strncmp(e->module, "pkg/", 4) == 0) {
            if (!last_mod || strcmp(last_mod, e->module) != 0) {
                bool seen = false;
                for (size_t j = 0; j < i; j++) {
                    if (strcmp(bhop_doc_entries[j].module, e->module) == 0) { seen = true; break; }
                }
                if (!seen)
                    printf(" %s", e->module);
                last_mod = e->module;
            }
        }
    }
}

int bhopc_completions(int argc, char **argv)
{
    if (argc < 3 || strcmp(argv[2], "-h") == 0 || strcmp(argv[2], "--help") == 0) {
        printf("usage: bhopc completions <zsh|bash|fish>\n\n"
               "Examples:\n"
               "  eval \"$(bhopc completions zsh)\"          # zsh\n"
               "  eval \"$(bhopc completions bash)\"         # bash\n"
               "  bhopc completions fish | source          # fish\n");
        return 0;
    }
    const char *sh = argv[2];
    if (strcmp(sh, "zsh") == 0) {
        printf("#compdef bhopc\n"
               "_bhopc() {\n"
               "  local -a cmds=(\n"
               "    'check:Type-check BunnyHopper source or project'\n"
               "    'build:Compile BunnyHopper executable or library'\n"
               "    'run:Build and run a BunnyHopper program'\n"
               "    'test:Discover and run BunnyHopper tests'\n"
               "    'fmt:Format BunnyHopper source files'\n"
               "    'init:Initialize a new BunnyHopper project'\n"
               "    'fetch:Fetch manifest dependencies'\n"
               "    'info:Query BunnyHopper docs, spec, tutorial, and APIs'\n"
               "    'lsp:Run the BunnyHopper Language Server over stdio'\n"
               "    'lldb:Launch lldb with BunnyHopper pretty-printers'\n"
               "    'gdb:Launch gdb with BunnyHopper pretty-printers'\n"
               "    'editor-config:Install Neovim/VS Code/Cursor BunnyHopper support'\n"
               "    'derive:Generate Eq/Ord/Hash/Clone/Format/Encode/Decode methods'\n"
               "    'xcode:Generate an Xcode project (.xcodeproj) for a BunnyHopper package'\n"
               "    'completions:Print shell completion script'\n"
               "    'runtime-notices:Print bundled license notices'\n"
               "  )\n"
               "  if (( CURRENT == 2 )); then\n"
               "    _describe 'command' cmds\n"
               "    return\n"
               "  fi\n"
               "  case $words[2] in\n"
               "    info)\n"
               "      local -a topics=(");
        print_info_topics_words();
        printf(")\n"
               "      _describe 'topic' topics\n"
               "      ;;\n"
               "    editor-config)\n"
               "      _values 'editor' nvim vscode cursor xcode --autosave --dry-run --remove\n"
               "      ;;\n"
               "    completions)\n"
               "      _values 'shell' zsh bash fish\n"
               "      ;;\n"
               "    *)\n"
               "      _files\n"
               "      ;;\n"
               "  esac\n"
               "}\n"
               "compdef _bhopc bhopc\n");
        return 0;
    }
    if (strcmp(sh, "bash") == 0) {
        printf("_bhopc_completions() {\n"
               "  local cur prev cmd\n"
               "  cur=\"${COMP_WORDS[COMP_CWORD]}\"\n"
               "  cmd=\"${COMP_WORDS[1]}\"\n"
               "  if [[ $COMP_CWORD -eq 1 ]]; then\n"
               "    COMPREPLY=( $(compgen -W \"check build run test fmt init fetch info lsp lldb gdb editor-config derive xcode completions runtime-notices\" -- \"$cur\") )\n"
               "    return\n"
               "  fi\n"
               "  case \"$cmd\" in\n"
               "    info)\n"
               "      COMPREPLY=( $(compgen -W \"");
        print_info_topics_words();
        printf("\" -- \"$cur\") )\n"
               "      ;;\n"
               "    editor-config)\n"
               "      COMPREPLY=( $(compgen -W \"nvim vscode cursor xcode --autosave --dry-run --remove\" -- \"$cur\") )\n"
               "      ;;\n"
               "    completions)\n"
               "      COMPREPLY=( $(compgen -W \"zsh bash fish\" -- \"$cur\") )\n"
               "      ;;\n"
               "    *)\n"
               "      COMPREPLY=( $(compgen -f -- \"$cur\") )\n"
               "      ;;\n"
               "  esac\n"
               "}\n"
               "complete -F _bhopc_completions bhopc\n");
        return 0;
    }
    if (strcmp(sh, "fish") == 0) {
        printf("complete -c bhopc -n '__fish_use_subcommand' -a 'check build run test fmt init fetch info lsp lldb gdb editor-config derive xcode completions runtime-notices'\n"
               "complete -c bhopc -n '__fish_seen_subcommand_from editor-config' -a 'nvim vscode cursor xcode'\n"
               "complete -c bhopc -n '__fish_seen_subcommand_from completions' -a 'zsh bash fish'\n"
               "complete -c bhopc -n '__fish_seen_subcommand_from info' -a '");
        print_info_topics_words();
        printf("'\n");
        return 0;
    }
    fprintf(stderr, "bhopc completions: unsupported shell '%s' (supported: zsh, bash, fish)\n", sh);
    return 2;
}

/* ---- `bhopc check|test --watch` ----------------------------------------- */

static uint64_t fnv_mix(uint64_t h, const void *data, size_t n)
{
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static bool watch_skip_dir(const char *name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
           strcmp(name, ".git") == 0 || strcmp(name, ".worktrees") == 0 ||
           strcmp(name, "build") == 0 || strcmp(name, ".bhop-cache") == 0;
}

static bool watch_is_source(const char *name)
{
    size_t n = strlen(name);
    return (n > 5 && strcmp(name + n - 5, ".bhop") == 0) ||
           strcmp(name, "bhop.manifest") == 0;
}

static void watch_hash_path(const char *path, uint64_t *h, int depth)
{
    if (depth > 8)
        return;
    PlatformFileKind k = platform_file_kind(path);
    if (k == PLATFORM_FILE) {
        struct stat st;
        if (stat(path, &st) == 0) {
            uint64_t sz = (uint64_t)st.st_size;
            uint64_t mt = (uint64_t)st.st_mtime;
            *h = fnv_mix(*h, path, strlen(path));
            *h = fnv_mix(*h, &sz, sizeof sz);
            *h = fnv_mix(*h, &mt, sizeof mt);
        }
        return;
    }
    if (k != PLATFORM_DIRECTORY)
        return;
    PlatformDir *d = platform_dir_open(path);
    if (!d)
        return;
    const char *entry;
    while ((entry = platform_dir_read(d)) != NULL) {
        if (watch_skip_dir(entry))
            continue;
        char full[4200];
        int n = snprintf(full, sizeof full, "%s/%s", path, entry);
        if (n <= 0 || (size_t)n >= sizeof full)
            continue;
        PlatformFileKind ek = platform_file_kind(full);
        if (ek == PLATFORM_DIRECTORY)
            watch_hash_path(full, h, depth + 1);
        else if (ek == PLATFORM_FILE && watch_is_source(entry))
            watch_hash_path(full, h, depth + 1);
    }
    platform_dir_close(d);
}

static void watch_sleep_ms(unsigned ms)
{
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts;
    ts.tv_sec = ms / 1000u;
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    nanosleep(&ts, NULL);
#endif
}

int bhopc_watch(int argc, char **argv)
{
    char self_exe[4096];
    if (!platform_executable_path(self_exe, sizeof self_exe))
        snprintf(self_exe, sizeof self_exe, "%s", argv[0] ? argv[0] : "bhopc");

    char **child = malloc(((size_t)argc + 2) * sizeof *child);
    if (!child)
        fatal("out of memory");
    size_t n = 0;
    child[n++] = self_exe;
    const char *watch_root = ".";
    bool got_root = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--watch") == 0 || strcmp(argv[i], "-w") == 0)
            continue;
        if (i >= 2 && argv[i][0] != '-' && !got_root &&
            (i == 2 || (strcmp(argv[i - 1], "--filter") != 0 && strcmp(argv[i - 1], "--manifest") != 0 &&
                        strcmp(argv[i - 1], "--bin") != 0))) {
            watch_root = argv[i];
            got_root = true;
        }
        child[n++] = argv[i];
    }
    child[n] = NULL;

    bool once = getenv("BHOPC_WATCH_ONCE") != NULL;
    uint64_t prev_hash = 0;
    bool first = true;
    int last_rc = 0;
    for (;;) {
        uint64_t cur = 14695981039346656037ULL;
        watch_hash_path(watch_root, &cur, 0);
        if (first || cur != prev_hash) {
            if (!first)
                fprintf(stderr, "\n--- bhopc %s --watch: change detected ---\n", argv[1]);
            first = false;
            prev_hash = cur;
            last_rc = platform_run_wait(child, NULL, 0);
            if (last_rc == 0)
                fprintf(stderr, "[bhopc %s --watch: ok]\n", argv[1]);
            else
                fprintf(stderr, "[bhopc %s --watch: failed (exit %d)]\n", argv[1], last_rc < 0 ? 1 : last_rc);
            if (once)
                break;
            fprintf(stderr, "[watching %s — press Ctrl-C to stop]\n", watch_root);
        }
        watch_sleep_ms(250);
    }
    free(child);
    return last_rc < 0 ? 1 : last_rc;
}

/* ---- `bhopc derive <file.bhop>... [--check] [--stdout]` ----------------- */

int bhopc_derive(int argc, char **argv)
{
    if (argc < 3 || strcmp(argv[2], "-h") == 0 || strcmp(argv[2], "--help") == 0) {
        printf("usage: bhopc derive <file.bhop>... [--check] [--stdout]\n"
               "  Generates Eq, Ord, Hash, Clone, Format, Encode, and Decode methods\n"
               "  into `<stem>_derived.bhop` beside each input file.\n");
        return 0;
    }

    const BhopBundleEntry *e = find_bundle_entry("tools/derive.py");
    if (!e) {
        fprintf(stderr, "bhopc derive: missing bundled derive generator\n");
        return 2;
    }

    char tdir[4096];
    if (!platform_temp_dir(tdir, sizeof tdir)) {
        fprintf(stderr, "bhopc derive: cannot locate temporary directory\n");
        return 2;
    }
    char dir[4200];
    snprintf(dir, sizeof dir, "%s/bhopc-derive-%s", tdir, bhop_bundle_id);
    if (!platform_make_dirs(dir)) {
        fprintf(stderr, "bhopc derive: cannot create directory %s\n", dir);
        return 2;
    }
    char script_path[4352];
    snprintf(script_path, sizeof script_path, "%s/derive.py", dir);
    if (platform_file_kind(script_path) != PLATFORM_FILE) {
        if (!platform_write_atomic(script_path, e->data, e->len, NULL, 0, PLATFORM_WRITE_DATA)) {
            fprintf(stderr, "bhopc derive: cannot write %s\n", script_path);
            return 2;
        }
    }

    size_t extra = (size_t)(argc - 2);
    char **child = malloc((extra + 3) * sizeof *child);
    if (!child)
        fatal("out of memory");
    size_t n = 0;
#ifdef _WIN32
    child[n++] = "python";
#else
    child[n++] = "python3";
#endif
    child[n++] = script_path;
    for (int i = 2; i < argc; i++)
        child[n++] = argv[i];
    child[n] = NULL;

    int rc = platform_run_wait(child, NULL, 0);
    free(child);
    if (rc < 0) {
        fprintf(stderr, "bhopc derive: cannot run python3 (ensure Python 3 is on PATH)\n");
        return 2;
    }
    return rc;
}

/* ---- `bhopc xcode [<dir>]` ---------------------------------------------- */

static void pbx_write_escaped(FILE *f, const char *s)
{
    fputc('"', f);
    for (const char *p = s; *p; p++) {
        if (*p == '"' || *p == '\\')
            fputc('\\', f);
        fputc(*p, f);
    }
    fputc('"', f);
}

static void xml_write_escaped(FILE *f, const char *s)
{
    for (const char *p = s; *p; p++) {
        if (*p == '&')      fputs("&amp;", f);
        else if (*p == '<') fputs("&lt;", f);
        else if (*p == '>') fputs("&gt;", f);
        else if (*p == '"') fputs("&quot;", f);
        else                fputc(*p, f);
    }
}

typedef struct XcodeTarget {
    const char *name;
    bool is_bin;
} XcodeTarget;

int bhopc_xcode(int argc, char **argv)
{
    const char *dir_arg = ".";
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            printf("usage: bhopc xcode [<dir>]\n\n"
                   "Generate (or update) an Xcode project (<name>.xcodeproj) for a BunnyHopper package.\n"
                   "Uses an External Build System target calling `bhopc build --diagnostics=xcode`\n"
                   "and a live folder reference so adding `.bhop` files or editing `bhop.manifest`\n"
                   "works without regenerating the Xcode project.\n\n"
                   "Tip: run `bhopc editor-config xcode` once so Xcode's LLDB formats str, List, and Map.\n");
            return 0;
        } else if (a[0] == '-') {
            fprintf(stderr, "bhopc xcode: unknown option: %s\n", a);
            return 2;
        } else {
            dir_arg = a;
        }
    }

    char manifest_path[4096];
    if (!manifest_find_project(dir_arg, manifest_path, sizeof manifest_path)) {
        fprintf(stderr, "bhopc xcode: no bhop.manifest found in '%s' (run `bhopc init` first)\n", dir_arg);
        return 2;
    }

    Arena arena = {0};
    ProjectManifest pm = {0};
    char err[512] = {0};
    if (!manifest_load(&arena, manifest_path, &pm, err, sizeof err)) {
        fprintf(stderr, "bhopc xcode: %s\n", err[0] ? err : "failed to load bhop.manifest");
        arena_release(&arena);
        return 2;
    }

    char *abs_dir = platform_real_path_alloc(pm.project_dir);
    const char *proj_dir = abs_dir ? abs_dir : pm.project_dir;

    const char *proj_name = pm.pkg_name;
    if (!proj_name || !*proj_name) {
        const char *slash = strrchr(proj_dir, '/');
        proj_name = (slash && slash[1]) ? slash + 1 : "bhop_app";
    }

    XcodeTarget targets[32];
    size_t ntargets = 0;
    for (uint32_t i = 0; i < pm.targets.len && ntargets < 32; i++) {
        if (pm.targets.items[i].kind == MT_BIN) {
            targets[ntargets++] = (XcodeTarget){ .name = pm.targets.items[i].name, .is_bin = true };
        }
    }
    if (ntargets == 0) {
        targets[ntargets++] = (XcodeTarget){ .name = proj_name, .is_bin = false };
    }

    char self_exe[4096];
    if (!platform_executable_path(self_exe, sizeof self_exe))
        snprintf(self_exe, sizeof self_exe, "bhopc");

    char xcodeproj[4300], schemes_dir[4400], pbx_path[4400];
    snprintf(xcodeproj, sizeof xcodeproj, "%s/%s.xcodeproj", proj_dir, proj_name);
    snprintf(schemes_dir, sizeof schemes_dir, "%s/xcshareddata/xcschemes", xcodeproj);
    snprintf(pbx_path, sizeof pbx_path, "%s/project.pbxproj", xcodeproj);

    if (!platform_make_dirs(schemes_dir)) {
        fprintf(stderr, "bhopc xcode: cannot create %s\n", schemes_dir);
        free(abs_dir);
        arena_release(&arena);
        return 1;
    }

    char src_dir[4300];
    snprintf(src_dir, sizeof src_dir, "%s/src", proj_dir);
    bool has_src_dir = (platform_file_kind(src_dir) == PLATFORM_DIRECTORY);

    char *pbx_buf = NULL;
    size_t pbx_len = 0;
    FILE *f = platform_capture_open(&pbx_buf, &pbx_len);
    if (!f)
        fatal("out of memory");

    fprintf(f, "// !$*UTF8*$!\n{\n"
               "\tarchiveVersion = 1;\n"
               "\tclasses = {\n\t};\n"
               "\tobjectVersion = 56;\n"
               "\tobjects = {\n\n");

    /* File references: manifest + live folder reference for source tree */
    fprintf(f, "/* Begin PBXFileReference section */\n");
    fprintf(f, "\t\tAA0000000000000000000001 /* bhop.manifest */ = {isa = PBXFileReference; lastKnownFileType = text; path = bhop.manifest; sourceTree = \"<group>\"; };\n");
    if (has_src_dir) {
        fprintf(f, "\t\tAA0000000000000000000002 /* src */ = {isa = PBXFileReference; lastKnownFileType = folder; path = src; sourceTree = \"<group>\"; };\n");
    } else {
        fprintf(f, "\t\tAA0000000000000000000002 /* Sources */ = {isa = PBXFileReference; lastKnownFileType = folder; name = Sources; path = .; sourceTree = \"<group>\"; };\n");
    }
    fprintf(f, "/* End PBXFileReference section */\n\n");

    /* Root group */
    fprintf(f, "/* Begin PBXGroup section */\n");
    fprintf(f, "\t\tAA0000000000000000000010 = {\n"
               "\t\t\tisa = PBXGroup;\n"
               "\t\t\tchildren = (\n"
               "\t\t\t\tAA0000000000000000000001 /* bhop.manifest */,\n"
               "\t\t\t\tAA0000000000000000000002 /* %s */,\n"
               "\t\t\t);\n"
               "\t\t\tsourceTree = \"<group>\";\n"
               "\t\t};\n",
               has_src_dir ? "src" : "Sources");
    fprintf(f, "/* End PBXGroup section */\n\n");

    /* External Build System targets (PBXLegacyTarget) */
    fprintf(f, "/* Begin PBXLegacyTarget section */\n");
    for (size_t i = 0; i < ntargets; i++) {
        char args[8192];
        if (targets[i].is_bin) {
            snprintf(args, sizeof args,
                     "-c 'mkdir -p \"$PROJECT_DIR/.bhop-build/xcode\" && "
                     "if [ \"$ACTION\" = \"clean\" ]; then "
                     "rm -rf \"$PROJECT_DIR/.bhop-build/xcode/%s\" \"$PROJECT_DIR/.bhop-build/xcode/%s.dSYM\"; "
                     "else "
                     "OPT=debug; [ \"$CONFIGURATION\" = \"Release\" ] && OPT=2; "
                     "[ -n \"$BHOPC\" ] || BHOPC=\"$BHOP_GENERATING_COMPILER\"; [ -x \"$BHOPC\" ] || BHOPC=bhopc; "
                     "exec \"$BHOPC\" build --bin %s --diagnostics=xcode --opt=$OPT -o \"$PROJECT_DIR/.bhop-build/xcode/%s\"; "
                     "fi'",
                     targets[i].name, targets[i].name, targets[i].name, targets[i].name);
        } else {
            snprintf(args, sizeof args,
                     "-c 'if [ \"$ACTION\" != \"clean\" ]; then "
                     "[ -n \"$BHOPC\" ] || BHOPC=\"$BHOP_GENERATING_COMPILER\"; [ -x \"$BHOPC\" ] || BHOPC=bhopc; "
                     "exec \"$BHOPC\" check --diagnostics=xcode; fi'");
        }
        fprintf(f, "\t\tAA000000000000000001%04zu /* %s */ = {\n"
                   "\t\t\tisa = PBXLegacyTarget;\n"
                   "\t\t\tbuildArgumentsString = ",
                   i, targets[i].name);
        pbx_write_escaped(f, args);
        fprintf(f, ";\n"
                   "\t\t\tbuildConfigurationList = AA000000000000000002%04zu /* Build configuration list for PBXLegacyTarget \"%s\" */;\n"
                   "\t\t\tbuildPhases = (\n\t\t\t);\n"
                   "\t\t\tbuildToolPath = /bin/sh;\n"
                   "\t\t\tbuildWorkingDirectory = \"$(PROJECT_DIR)\";\n"
                   "\t\t\tdependencies = (\n\t\t\t);\n"
                   "\t\t\tname = ",
                   i, targets[i].name);
        pbx_write_escaped(f, targets[i].name);
        fprintf(f, ";\n\t\t\tpassBuildSettingsInEnvironment = 1;\n\t\t\tproductName = ");
        pbx_write_escaped(f, targets[i].name);
        fprintf(f, ";\n\t\t};\n");
    }
    fprintf(f, "/* End PBXLegacyTarget section */\n\n");

    /* PBXProject */
    fprintf(f, "/* Begin PBXProject section */\n");
    fprintf(f, "\t\tAA0000000000000000000020 /* Project object */ = {\n"
               "\t\t\tisa = PBXProject;\n"
               "\t\t\tattributes = {\n"
               "\t\t\t\tBuildIndependentTargetsInParallel = 1;\n"
               "\t\t\t\tLastUpgradeCheck = 1600;\n"
               "\t\t\t};\n"
               "\t\t\tbuildConfigurationList = AA0000000000000000000021 /* Build configuration list for PBXProject */;\n"
               "\t\t\tcompatibilityVersion = \"Xcode 14.0\";\n"
               "\t\t\tdevelopmentRegion = en;\n"
               "\t\t\thasScannedForEncodings = 0;\n"
               "\t\t\tknownRegions = (\n\t\t\t\ten,\n\t\t\t\tBase,\n\t\t\t);\n"
               "\t\t\tmainGroup = AA0000000000000000000010;\n"
               "\t\t\tprojectDirPath = \"\";\n"
               "\t\t\tprojectRoot = \"\";\n"
               "\t\t\ttargets = (\n");
    for (size_t i = 0; i < ntargets; i++) {
        fprintf(f, "\t\t\t\tAA000000000000000001%04zu /* %s */,\n", i, targets[i].name);
    }
    fprintf(f, "\t\t\t);\n\t\t};\n");
    fprintf(f, "/* End PBXProject section */\n\n");

    /* XCBuildConfiguration */
    fprintf(f, "/* Begin XCBuildConfiguration section */\n");
    /* Xcode expands shell-style braced expressions in buildArgumentsString.
     * Export the compiler path as data for the external build tool instead. */
    const char *configs[] = {"Debug", "Release"};
    for (size_t i = 0; i < 2; i++) {
        fprintf(f, "\t\tAA000000000000000000003%zu /* %s */ = {\n"
                   "\t\t\tisa = XCBuildConfiguration;\n"
                   "\t\t\tbuildSettings = {\n\t\t\t\tBHOP_GENERATING_COMPILER = ",
                   i + 1, configs[i]);
        pbx_write_escaped(f, self_exe);
        fprintf(f, ";\n\t\t\t};\n\t\t\tname = %s;\n\t\t};\n", configs[i]);
    }
    for (size_t i = 0; i < ntargets; i++) {
        fprintf(f, "\t\tAA000000000000000003%04zu /* Debug */ = {\n"
                   "\t\t\tisa = XCBuildConfiguration;\n"
                   "\t\t\tbuildSettings = {\n\t\t\t\tPRODUCT_NAME = ", i);
        pbx_write_escaped(f, targets[i].name);
        fprintf(f, ";\n\t\t\t};\n\t\t\tname = Debug;\n\t\t};\n");
        fprintf(f, "\t\tAA000000000000000004%04zu /* Release */ = {\n"
                   "\t\t\tisa = XCBuildConfiguration;\n"
                   "\t\t\tbuildSettings = {\n\t\t\t\tPRODUCT_NAME = ", i);
        pbx_write_escaped(f, targets[i].name);
        fprintf(f, ";\n\t\t\t};\n\t\t\tname = Release;\n\t\t};\n");
    }
    fprintf(f, "/* End XCBuildConfiguration section */\n\n");

    /* XCConfigurationList */
    fprintf(f, "/* Begin XCConfigurationList section */\n");
    fprintf(f, "\t\tAA0000000000000000000021 /* Build configuration list for PBXProject */ = {\n"
               "\t\t\tisa = XCConfigurationList;\n"
               "\t\t\tbuildConfigurations = (\n"
               "\t\t\t\tAA0000000000000000000031 /* Debug */,\n"
               "\t\t\t\tAA0000000000000000000032 /* Release */,\n"
               "\t\t\t);\n"
               "\t\t\tdefaultConfigurationIsVisible = 0;\n"
               "\t\t\tdefaultConfigurationName = Debug;\n\t\t};\n");
    for (size_t i = 0; i < ntargets; i++) {
        fprintf(f, "\t\tAA000000000000000002%04zu /* Build configuration list for PBXLegacyTarget \"%s\" */ = {\n"
                   "\t\t\tisa = XCConfigurationList;\n"
                   "\t\t\tbuildConfigurations = (\n"
                   "\t\t\t\tAA000000000000000003%04zu /* Debug */,\n"
                   "\t\t\t\tAA000000000000000004%04zu /* Release */,\n"
                   "\t\t\t);\n"
                   "\t\t\tdefaultConfigurationIsVisible = 0;\n"
                   "\t\t\tdefaultConfigurationName = Debug;\n\t\t};\n",
                   i, targets[i].name, i, i);
    }
    fprintf(f, "/* End XCConfigurationList section */\n");
    fprintf(f, "\t};\n\trootObject = AA0000000000000000000020 /* Project object */;\n}\n");

    if (!platform_capture_finish(f, &pbx_buf, &pbx_len)) {
        free(abs_dir);
        arena_release(&arena);
        fatal("cannot capture project.pbxproj");
    }
    bool ok = platform_write_atomic(pbx_path, pbx_buf, pbx_len, NULL, 0, PLATFORM_WRITE_DATA);
    free(pbx_buf);
    if (!ok) {
        fprintf(stderr, "bhopc xcode: cannot write %s\n", pbx_path);
        free(abs_dir);
        arena_release(&arena);
        return 1;
    }

    /* Write a shared .xcscheme for each target */
    for (size_t i = 0; i < ntargets; i++) {
        char scheme_path[4600], exe_path[4600];
        snprintf(scheme_path, sizeof scheme_path, "%s/%s.xcscheme", schemes_dir, targets[i].name);
        snprintf(exe_path, sizeof exe_path, "%s/.bhop-build/xcode/%s", proj_dir, targets[i].name);

        char *sbuf = NULL;
        size_t slen = 0;
        FILE *sf = platform_capture_open(&sbuf, &slen);
        if (!sf)
            fatal("out of memory");

        fprintf(sf, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    "<Scheme LastUpgradeVersion = \"1600\" version = \"1.7\">\n"
                    "   <BuildAction parallelizeBuildables = \"YES\" buildImplicitDependencies = \"YES\">\n"
                    "      <BuildActionEntries>\n"
                    "         <BuildActionEntry buildForTesting = \"YES\" buildForRunning = \"YES\" buildForProfiling = \"YES\" buildForArchiving = \"YES\" buildForAnalyzing = \"YES\">\n"
                    "            <BuildableReference BuildableIdentifier = \"primary\" BlueprintIdentifier = \"AA000000000000000001%04zu\" BuildableName = \"",
                    i);
        xml_write_escaped(sf, targets[i].name);
        fprintf(sf, "\" BlueprintName = \"");
        xml_write_escaped(sf, targets[i].name);
        fprintf(sf, "\" ReferencedContainer = \"container:");
        xml_write_escaped(sf, proj_name);
        fprintf(sf, ".xcodeproj\">\n"
                    "            </BuildableReference>\n"
                    "         </BuildActionEntry>\n"
                    "      </BuildActionEntries>\n"
                    "   </BuildAction>\n"
                    "   <TestAction buildConfiguration = \"Debug\" selectedDebuggerIdentifier = \"Xcode.DebuggerFoundation.Debugger.LLDB\" selectedLauncherIdentifier = \"Xcode.DebuggerFoundation.Launcher.LLDB\" shouldUseLaunchSchemeArgsEnv = \"YES\">\n"
                    "   </TestAction>\n"
                    "   <LaunchAction buildConfiguration = \"Debug\" selectedDebuggerIdentifier = \"Xcode.DebuggerFoundation.Debugger.LLDB\" selectedLauncherIdentifier = \"Xcode.DebuggerFoundation.Launcher.LLDB\" launchStyle = \"0\" useCustomWorkingDirectory = \"YES\" customWorkingDirectory = \"");
        xml_write_escaped(sf, proj_dir);
        fprintf(sf, "\" ignoresPersistentStateOnLaunch = \"NO\" debugDocumentVersioning = \"YES\" debugServiceExtension = \"internal\" allowLocationSimulation = \"YES\">\n");
        if (targets[i].is_bin) {
            fprintf(sf, "      <PathRunnable runnableDebuggingMode = \"0\" FilePath = \"");
            xml_write_escaped(sf, exe_path);
            fprintf(sf, "\">\n      </PathRunnable>\n");
        }
        fprintf(sf, "   </LaunchAction>\n"
                    "   <ProfileAction buildConfiguration = \"Release\" shouldUseLaunchSchemeArgsEnv = \"YES\" savedToolIdentifier = \"\" useCustomWorkingDirectory = \"YES\" customWorkingDirectory = \"");
        xml_write_escaped(sf, proj_dir);
        fprintf(sf, "\" debugDocumentVersioning = \"YES\">\n");
        if (targets[i].is_bin) {
            fprintf(sf, "      <PathRunnable runnableDebuggingMode = \"0\" FilePath = \"");
            xml_write_escaped(sf, exe_path);
            fprintf(sf, "\">\n      </PathRunnable>\n");
        }
        fprintf(sf, "   </ProfileAction>\n"
                    "   <AnalyzeAction buildConfiguration = \"Debug\"/>\n"
                    "   <ArchiveAction buildConfiguration = \"Release\" revealArchiveInOrganizer = \"YES\"/>\n"
                    "</Scheme>\n");

        if (!platform_capture_finish(sf, &sbuf, &slen)) {
            free(abs_dir);
            arena_release(&arena);
            fatal("cannot capture xcscheme");
        }
        ok = platform_write_atomic(scheme_path, sbuf, slen, NULL, 0, PLATFORM_WRITE_DATA);
        free(sbuf);
        if (!ok) {
            fprintf(stderr, "bhopc xcode: cannot write %s\n", scheme_path);
            free(abs_dir);
            arena_release(&arena);
            return 1;
        }
    }

    printf("Generated Xcode project:\n  %s\n", xcodeproj);
    printf("Open with: open %s.xcodeproj\n", proj_name);
    printf("Cmd+B builds via bhop.manifest, Cmd+R runs/debugs under LLDB, Cmd+I profiles in Instruments.\n");
    free(abs_dir);
    arena_release(&arena);
    return 0;
}
