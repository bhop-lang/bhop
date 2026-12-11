/* Separate compilation: the build cache and the build log of a run
 * (docs/test-contract.md 7; DESIGN.md 9).
 *
 * A run with `--cache` or `--build-log` has an Incr hanging off its
 * Compiler (c->incr); without either, c->incr is NULL and every hook below
 * returns at once, so that the compiler behaves exactly as before.
 *
 * What a run reuses, from the coarsest to the finest:
 *
 *   - the run memo (DESIGN.md 9.4): the whole result of an earlier run of
 *     the same command on the same files, found before any file is parsed;
 *   - the token memo: the same, for files whose bytes differ but whose
 *     tokens and positions do not (an edited comment), found after
 *     parsing;
 *   - per declaration, the result of checking it (DESIGN.md 9.5), when
 *     its source and the check interfaces of the declarations it uses are
 *     those an earlier run checked it with.
 *
 *   - per module, what other modules read of it (its summary), so that a
 *     module whose files and dependencies are unchanged is not parsed,
 *     or only its stubs are (DESIGN.md 9.7);
 *   - per unit of code generation, its record of C, and per module its
 *     translation unit and object (DESIGN.md 9.8, 9.9). */
#ifndef BHOPC_INCR_H
#define BHOPC_INCR_H

#include "cache.h"
#include "program.h"

struct KirProgram;
struct CheckResult;
struct TokenList;

/* --opt=debug among the levels of --opt=<level> (test-contract 1), which
 * are the C compiler's -O<level>. */
enum { OPT_DEBUG = 0 };

typedef struct IncrOptions {
    const char *cache_dir;      /* --cache, or NULL */
    const char *log_path;       /* --build-log, or NULL */
    const char *command;        /* "check" or "build" */
    const char *path;           /* the program path as given */
    const char *output;         /* build: -o */
    const char *runtime;        /* build: the runtime directory, or NULL */
    bool build, json, native_backend;
    uint8_t sanitize;           /* 0, 1 --sanitize, 2 --sanitize=thread */
    uint8_t opt;                /* --opt=<level>: 1 to 3, or OPT_DEBUG */
    uint8_t lto;                /* LTO build mode */
    /* <c-options> (test-contract 1): the C sources, and -L and -l joined. */
    const char *const *csrcs, *const *libs;
    uint32_t ncsrcs, nlibs;
    /* False for runs with debugging options (--dump-ast, --emit-c, ...),
     * whose output the memos do not hold: they use no memo. */
    bool memo_ok;
} IncrOptions;

/* Sets up c->incr. False after an I/O error with the cache directory or
 * the log, for which the run exits 2 without a diagnostic (7.1). */
bool incr_open(Compiler *c, const IncrOptions *o);

/* The run memo: when an earlier run of this command saw these very files,
 * writes its diagnostics to standard error and its executable to -o, and
 * returns its exit status; -1 when there is none. */
int incr_run_memo(Compiler *c);

/* ---- Modules a run does not check (DESIGN.md 9.7; incr_ghost.c) ------------- */

/* Before program_load: lists and hashes the files of every module of the
 * program it can find through the summaries of earlier runs, and decides
 * which modules may go unchecked. */
void incr_discover(Compiler *c, const char *path, bool as_program);

/* How module `name` (the log's module name) is loaded: from its source,
 * from its stubs, or not at all (only the root is ever left unloaded by
 * program_load). */
enum { INCR_LOAD_NONE, INCR_LOAD_FULL, INCR_LOAD_STUB };
uint8_t incr_load_mode(Compiler *c, const char *name);
/* Whether a module's interface event waits for incr_plan, which knows
 * whether a summary holds it. */
bool incr_iface_deferred(Compiler *c, const char *name);
/* The stubs of a module loaded INCR_LOAD_STUB: their count, and each
 * one's path and bytes (in the arena). False when one cannot be read;
 * incr_load_failed then says that the module is loaded from its source. */
uint32_t incr_stub_files(Compiler *c, const char *name);
bool incr_stub_file(Compiler *c, const char *name, uint32_t i, const char **path, char **text, uint32_t *len);
void incr_load_failed(Compiler *c, const char *name);
/* Whether the root is a program, for a root left unloaded. */
bool incr_is_program(Compiler *c);
/* The modules program_load must load besides those imported, once those
 * are: their names, in the arena; 0 when there are none left. */
uint32_t incr_pending_loads(Compiler *c, const char ***names);
/* Whether the attempt of this run ends early, to run again with more
 * modules loaded (main.c). */
bool incr_restarting(Compiler *c);
/* Starts the next attempt, with a new Compiler: takes the Incr of the
 * last one, from which `old` lets go. */
void incr_next_attempt(Compiler *c, Compiler *old);
/* Whether the run starts again with every module loaded because of
 * diagnostics that only such a run reports right. */
bool incr_errors_restart(Compiler *c);

/* Hooks of program_load: a file read, a directory listed for a module
 * (`kind` 0: not a module directory, 1: one, with `files` its included
 * files), and a file parsed (logged, and its tokens hashed). */
void incr_world_resource(Compiler *c, const char *path, const char *resolved,
                         const char *dir, const char *boundary,
                         const unsigned char *text, uint32_t len);
void incr_resource_failed(Compiler *c);
void incr_world_file(Compiler *c, const char *path, const unsigned char *text, uint32_t len);
void incr_world_dir(Compiler *c, const char *path, uint32_t kind, const char *const *files, uint32_t n);
void incr_note_parse(Compiler *c, const SourceFile *f, const struct TokenList *toks);
/* A generated file of derived methods (derive.c), parsed: logged as
 * `x-derive`, since it is no source file of the program. */
void incr_note_generated(Compiler *c, const SourceFile *f, const struct TokenList *toks);

/* The token memo, once every file is parsed: as incr_run_memo. */
int incr_token_memo(Compiler *c);

/* After check_program's module-level phase: logs the interface of each
 * module. */
void incr_note_interfaces(Compiler *c);

/* A declaration was checked (logged once per run). */
void incr_note_checked(Compiler *c, DeclId d);

/* Diagnostics are rendered through here, so that a memo can hold them. */
void incr_print_diags(Compiler *c);

/* A build: logs the code generated for kp (its bodies, globals and the
 * nominal types cgen defined) and the link. */
void incr_note_codegen(Compiler *c, const struct KirProgram *kp, const TypeId *types, uint32_t ntypes);
void incr_note_link(Compiler *c);
/* `x-compile`: the C file of `module` was compiled (DESIGN.md 9.9). */
void incr_note_compile(Compiler *c, const char *module);

/* Ends the run: stores what the memos and the declaration cache learned
 * and writes the log. Returns `status`, or 2 after an I/O error with the
 * cache or the log. */
int incr_finish(Compiler *c, int status);

/* ---- Declarations (DESIGN.md 9.5; incr_unit.c) ---------------------------------- */

/* check_program, once the module-level phase is done and before any body
 * is checked: groups the declarations into units, computes their check
 * interfaces and keys, finds which units' records hold, and logs the
 * `check` of every unit this run checks. */
void incr_plan(Compiler *c);

/* Before the body of declaration d is checked: 0 to check it outside any
 * unit, UINT32_MAX when its unit's record is replayed instead (its
 * diagnostics and instantiations, at the unit's first body), or else the
 * unit, which c->cur_unit then names until incr_body_end. */
uint32_t incr_body_begin(Compiler *c, DeclId d);
void incr_body_end(Compiler *c);

/* Hooks while c->cur_unit is set: a declaration read (decl_get), an
 * instantiation of a generic function to check, and an instantiation of
 * a generic type made. */
void incr_touch(Compiler *c, DeclId d);
void incr_note_seed(Compiler *c, DeclId fn, const TypeId *args, uint32_t n, uint32_t file, NodeId at);
void incr_note_tinst(Compiler *c, DeclId g, const TypeId *args, uint32_t n);
/* A name resolved to a predeclared name of the universe (program.c). */
void incr_note_universe(Compiler *c, Sym name);
/* An instantiation of a generic function was checked: `x-instance`. */
void incr_note_instance(Compiler *c, DeclId fn, const TypeId *args, uint32_t n);

/* lower_program: lowering starts; the unit to lower body d in (0: none);
 * a generic body whose trial lowering failed; and, after the trials, the
 * lowering results of the units replayed. */
void incr_lower_begin(Compiler *c);
uint32_t incr_lower_unit(Compiler *c, DeclId d);
void incr_note_trial_failed(Compiler *c, DeclId fn);
void incr_replay_lowering(Compiler *c, bool *failed);

/* A build with --cache: the C of the program as translation units, one
 * per module, from the records of its units' code, kept in the cache or
 * made from kp (incr_code.c; DESIGN.md 9.9). Returns 0 when the run has
 * no declaration cache, -1 after a failure (a message or c->unimplemented
 * says which), else 1 with *tus and the presence of C exports set. */
typedef struct IncrTu {
    const char *module;
    /* From malloc, or NULL when the translation unit is known by the hash
     * of its text alone: its object is then expected in the cache, and
     * when it is not, the run starts again (incr_restart_full). */
    char *text;
    size_t len;
    Hash text_hash;
    bool long_fn;               /* compile without optimization */
} IncrTu;
/* Ends the attempt: the run starts again with every module loaded from
 * its source. */
void incr_restart_full(Compiler *c);
/* Ends the attempt: the next writes out every translation unit again,
 * since an object known by its text's hash is gone. */
void incr_restart_text(Compiler *c);
/* The attempts this run has made so far. */
uint32_t incr_attempts(Compiler *c);
int incr_code(Compiler *c, struct KirProgram *kp, struct CheckResult *r, IncrTu **tus,
              uint32_t *ntus, bool *c_exports);
/* KIR kept (incr_kir.c): after lowering in a run that makes no code,
 * the KIR of the units it checked; in a run whose program has errors,
 * which does not lower, the clean units lowered for it first. */
void incr_kir_store(Compiler *c, struct KirProgram *kp);
void incr_kir_quiet(Compiler *c, struct CheckResult *r);

/* Files of a build in the cache: copies entry (kind, key) to path, false
 * when there is none; stores the file at path as (kind, key). */
bool incr_file_get(Compiler *c, const char *kind, Hash key, const char *path);
void incr_file_put(Compiler *c, const char *kind, Hash key, const char *path);
/* The executable linked with link key `key`: put at -o (false when the
 * cache has none), or stored after a link. */
bool incr_link_get(Compiler *c, Hash key);
void incr_link_put(Compiler *c, Hash key);

/* The module name of the log: "." for the root, the import path, or
 * "std/builtin" for the predeclared declarations written in BunnyHopper. */
const char *incr_module_name(Compiler *c, ModuleId m);
/* A type as the log's `args` writes it (7.2). */
const char *incr_canon_type(Compiler *c, TypeId t);

#endif
