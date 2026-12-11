/* Project manifests (`bhop.manifest`), local dependency resolution, library
 * module discovery, and `bhopc init` project scaffolding. */
#ifndef BHOPC_MANIFEST_H
#define BHOPC_MANIFEST_H

#include "base.h"
#include "compiler.h"
#include "kernel_target.h"

typedef enum ManifestTargetKind {
    MT_LIB,
    MT_BIN,
} ManifestTargetKind;

typedef struct ManifestTarget {
    ManifestTargetKind kind;
    const char *name;           /* "lib" (or explicit name) for MT_LIB; binary name for MT_BIN */
    const char *root;           /* path as written in bhop.manifest */
    const char *abs_root;       /* resolved path on disk */
    int opt;                    /* -1 = default, 1..3 or OPT_DEBUG */
    KernelTargetSet kernel_targets; /* mask == 0 -> default, else configured targets/versions */
    const char *target_cpu;     /* optional `target-cpu=<cpu>` override (NULL = inherit) */
    int dead_strip;             /* -1 = inherit, 0 = off, 1 = on */
} ManifestTarget;

typedef struct ManifestDep {
    const char *alias;          /* import prefix (e.g. "math") */
    const char *path;           /* raw path from manifest */
    const char *abs_dir;        /* resolved dependency package directory */
    const char *lib_root;       /* resolved library root directory of dependency */
} ManifestDep;

typedef struct ProjectManifest {
    const char *manifest_path;  /* absolute/resolved path to bhop.manifest */
    const char *project_dir;    /* directory containing bhop.manifest */
    const char *pkg_name;       /* `package <name> [version]` (may be NULL) */
    const char *pkg_version;    /* optional version string (may be NULL) */
    Vec(ManifestTarget) targets;
    Vec(ManifestDep) deps;      /* direct + transitive resolved dependencies */
    Vec(const char *) manifest_dirs; /* package dirs whose bhop.manifest may carry native/kernel rules */
    bool no_dead_strip;         /* `dead-strip off` */
    const char *target_cpu;     /* `target-cpu <cpu>` (optional host CPU baseline) */
    Vec(const char *) keep_symbols;  /* `keep-symbol <sym>` */
    Vec(const char *) whole_libs;    /* `lib-whole <path.a>` (resolved paths) */
} ProjectManifest;

/* Trim whitespace and select manifest directives for the host OS. */
char *manifest_host_line(char *line);

/* Returns true if `path` ends in `bhop.manifest` (basename match). */
bool manifest_is_file_path(const char *path);

/* Walks upward from `start_dir` (up to 16 levels) looking for a `bhop.manifest`
 * that contains at least one project directive (`package`, `target`, or `dep`).
 * Writes the discovered path to `out_path` and returns true if found. */
bool manifest_find_project(const char *start_dir, char *out_path, size_t out_sz);

/* Loads `manifest_path`, parses project directives (`package`, `target lib`,
 * `target bin`, `dep <alias> path <dir>`), and transitively resolves path
 * dependencies with cycle detection. Returns false and writes a human-readable
 * error into `err` on failure. */
bool manifest_load(Arena *a, const char *manifest_path, ProjectManifest *out,
                   char *err, size_t err_sz);

/* Builds the `DepRoot` array for `Compiler` from a loaded `ProjectManifest`:
 * includes all resolved `deps` plus (if the project declares `pkg_name` and a
 * `target lib`) the project's own package name mapped to its library root. */
void manifest_build_dep_roots(Arena *a, const ProjectManifest *pm,
                              const DepRoot **out_roots, uint32_t *out_count,
                              const char **out_lib_root);

/* Recursively finds all subdirectory module import paths (relative to
 * `lib_root`) containing at least one host-selected non-test `.bhop` file, sorted
 * lexicographically. Used by `target lib` to check every module in a library.
 * When `pm` is non-NULL, subdirectories declared as `target bin` roots are skipped. */
void manifest_collect_lib_submodules(Arena *a, const char *lib_root, const ProjectManifest *pm,
                                     const char *const **out_paths, uint32_t *out_count);

/* Returns true if `dir` directly contains at least one host-selected non-test `.bhop` file. */
bool manifest_dir_has_kee(const char *dir);

/* Discovered test module (a directory containing `*_test.bhop` files). */
typedef struct TestModule {
    const char *abs_dir;
    const char *rel_name;       /* display name relative to search root */
    const char *const *tests;   /* sorted `test_*` function names */
    uint32_t ntests;
} TestModule;

/* Walks `root_dir` finding all directories with `*_test.bhop` files and
 * collecting top-level `pub fn test_*()` functions (filtered by `filter`
 * substring if non-NULL). */
void manifest_collect_test_modules(Arena *a, const char *root_dir, const char *filter,
                                   TestModule **out_mods, uint32_t *out_count);

/* Generates a synthetic BunnyHopper test harness source for `tm` that dispatches
 * `args[1]` to the matching `test_*()` function. */
const char *manifest_generate_test_harness(Arena *a, const TestModule *tm);

/* Resolves and pins all project dependencies (`bhopc fetch`). */
int bhopc_fetch(int argc, char **argv);

/* Implements `bhopc init [dir] [--lib] [--dry-run] [--force]`. */
int bhopc_init(int argc, char **argv);

/* Remove a driver-owned temporary tree, including sidecars. Do not follow links. */
bool remove_temp_tree(const char *path);

#endif
