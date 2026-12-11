/* The compiler context. All state of a compilation hangs off one Compiler,
 * so that later several modules can be compiled on separate threads, each
 * with its own context (bootstrap plan 2.2). */
#ifndef BHOPC_COMPILER_H
#define BHOPC_COMPILER_H

#include "base.h"

#include <stdio.h>

typedef struct SourceFile {
    uint32_t id;
    const char *path;           /* as reported in diagnostics */
    const unsigned char *text;  /* NUL-terminated; may contain NUL bytes */
    uint32_t len;
    uint32_t *line_starts;      /* built on first use by source_line_col */
    uint32_t line_count;
    bool generated;             /* written by the compiler (derive.c): its errors
                                   are the compiler's, never the program's */
    /* The stub of a source file (incr_ghost.c): its bytes with function
     * bodies blanked, parsed only for the declarations' signatures. */
    bool stub;
} SourceFile;

/* SEV_HELD: an error the checker finds that a later phase reports when
 * it runs; it is an error if that phase does not run
 * (diag_settle_held). */
typedef enum Severity { SEV_ERROR, SEV_WARNING, SEV_HELD } Severity;

typedef struct Diagnostic {
    Severity severity;
    const char *slug;           /* registered in docs/diagnostics.md */
    uint32_t file, offset, line, col;
    /* The exclusive end of the source range the diagnostic is about, which
     * starts at `offset` (test-contract 1); `offset` or less for none. */
    uint32_t end;
    const char *message;
    uint32_t seq;               /* emission order, to keep sorting stable */
    /* The build cache's unit (incr.c) whose check reported it, plus one;
     * 0 for diagnostics of the module-level phases. */
    uint32_t unit;
} Diagnostic;

struct Ast;
struct TypeStore;
struct Program;
struct CheckState;
struct CImport;
struct TypeDump;
struct Incr;
struct CName;

/* A resolved package dependency root from `bhop.manifest` (`dep <alias> path <dir>`
 * or the project's own package name mapped to its `target lib` root). */
typedef struct DepRoot {
    const char *alias;
    const char *dir;
} DepRoot;

/* The messages of the errors of instances that the use instantiating
 * them reports (8.4): Compiler.lane_errors and count_errors. */
#define LANE_ERROR_TEXT \
    "this instantiation makes a vector of a lane count outside 2 to 64, or a matrix of a size outside 2 to 4"
#define COUNT_ERROR_TEXT "a count computed for this use overflows its type"

typedef struct Compiler {
    Arena arena;
    unsigned empty_record_size;
    bool ms_record_layout;
    /* Where the vectors of the KIR bodies being built grow, or NULL for
     * `arena`: lowering builds each function's bodies in an arena of its
     * own and copies them out at their final sizes (kir_body_compact,
     * DESIGN.md 4.18), so the copies left by growth are freed. */
    Arena *kir_arena;
    Interner names;
    Vec(SourceFile *) files;
    /* The syntax tree of each file, indexed like `files`; NULL for a file
     * that did not lex or parse. Later phases work on these. */
    Vec(struct Ast *) asts;
    Vec(Diagnostic) diags;
    uint32_t error_count;
    bool json_diagnostics;
    bool xcode_diagnostics;
    struct TypeStore *types;    /* types.h */
    struct Program *prog;       /* program.h */
    struct CheckState *check;   /* the checker's state (check.c), created on first use */
    /* Uses of constructs the bootstrap compiler does not implement yet
     * (program.h, not_implemented). Any makes the driver exit 2. */
    uint32_t unimplemented;
    /* Per file plus one, the offsets of the constructs reported not
     * implemented, each once (compiler_unimplemented). */
    Vec(U32Map) unimplemented_at;
    bool too_deep;             /* a pass after the checker reported nesting-too-deep */
    /* While set, not_implemented counts without printing: lower_program's
     * trial lowering of generic bodies, and the build cache's quiet passes
     * over what an earlier run reported. */
    bool quiet_unimplemented;
    /* Set while lower_program lowers a generic body on trial, to check it
     * once (8.2); lowering tests this, never quiet_unimplemented, for what
     * only a trial does, so that a quiet lowering of other bodies (the
     * build cache's, incr_kir_quiet) makes the KIR a normal one does.
     * trial_base is c->unimplemented before the trial, and
     * trial_miss the first construct the trial could not lower (the one
     * that took the count to trial_base + 1), which lower_program reports
     * when that drops the trial (compiler_unimplemented). */
    bool generic_trial;
    uint32_t trial_base;
    struct {
        bool set;
        uint32_t file, offset, end, line, col;
        char what[256];
    } trial_miss;
    /* `bhopc build`: code is generated. A construct whose only gap is in
     * run-time behaviour, not in checking (lower.c, need_mark), is then
     * not implemented. */
    bool building;
    /* Nothing reads the KIR after checking (`bhopc check` with no cache
     * and no --dump-kir): each function's bodies are freed once checked
     * (lower.c, body_arena_end). */
    bool discard_kir;
    /* Instantiations of `vec[T, N]` with N outside 2 to 64, or of
     * `mat[T, R, C]` with R or C outside 2 to 4, not yet reported (types.c
     * type_vector_plen); the checker reports each at the use that
     * instantiates the generic (8.4). */
    uint32_t lane_errors;
    /* Counts computed at an instance that overflow their type, not yet
     * reported (count.c); reported as lane_errors are (8.4). */
    uint32_t count_errors;
    uint32_t deep_types;        /* types deeper than 64 made or looked up (3.10) */
    uint32_t complex_types;     /* types larger than 4,096 made or looked up (3.10) */
    /* The build cache and log of the run (incr.h), or NULL without
     * `--cache` and `--build-log`. */
    struct Incr *incr;
    /* The unit of incr.c being checked, plus one, which diag_report gives
     * each diagnostic; 0 outside the units' checks. */
    uint32_t cur_unit;
    /* Stable names of declarations and types (cname.h), made on first use. */
    struct CName *cname;
    /* `bhopc check --dump-types=json` (check_dump.c): the records of the
     * bodies checked so far.
     * NULL without the flag, and then nothing is recorded. */
    struct TypeDump *dump;
    /* The build's debugging options (test-contract 1, "Debugging and
     * profiling"; DESIGN.md 6.1), which the code records are keyed by
     * (incr_code.c): the root module's name in symbols (cn_module_sym),
     * set by the driver from the target, and `--opt=debug`. */
    const char *root_sym;
    bool opt_debug;
    uint8_t opt_level;
    /* --emit-c: the C's `#col` marks carry the span's end too, for the
     * comments of dm_convert's DM_COMMENTS (dbgmap.h). */
    bool emit_spans;
    /* Project manifest (`bhop.manifest`) integration: dependency import roots,
     * optional project library fallback root, library check mode (no `main`
     * required), and extra sub-module paths to load under a library root. */
    const DepRoot *dep_roots;
    uint32_t ndep_roots;
    const char *lib_root;
    bool lib_mode;
    const char *const *extra_modules;
    uint32_t nextra_modules;
    /* `bhopc test` mode: include `*_test.bhop` in the root module, rename any
     * user `main` so it stays checked without colliding, and attach the
     * generated test runner harness as a synthetic file in the root module. */
    bool test_mode;
    const char *test_harness;
} Compiler;

void compiler_init(Compiler *c);

/* The compiler's stack (DESIGN.md 1, "Bounded recursion"): stack_init
 * records the thread's stack, whose top is near `top` and which holds
 * `size` bytes; stack_deep is true once more than half of it is in use.
 * The checker, which takes the most stack per level of every pass, reports
 * `nesting-too-deep` there, so later passes have room for what it accepted. */
void stack_init(const void *top, size_t size);
bool stack_deep(void);

/* Reads a file into the context; returns NULL if it cannot be read. */
SourceFile *compiler_load_file(Compiler *c, const char *path);

/* Adds a file whose text is `text` (copied), reported as `path`. */
SourceFile *compiler_add_text(Compiler *c, const char *path, const char *text);
/* The same for `len` bytes, which may hold NUL bytes. */
SourceFile *compiler_add_bytes(Compiler *c, const char *path, const char *text, uint32_t len);

/* The 1-based line and byte column of `offset` in file `file`. */
void source_line_col(Compiler *c, uint32_t file, uint32_t offset, uint32_t *line, uint32_t *col);

/* Reports a diagnostic at `offset`, whose line and column are line and
 * col, about the source range [offset, end) (no range when end <= offset;
 * one cut at the end of the file and before trailing white space). */
void diag_report(Compiler *c, Severity sev, const char *slug, uint32_t file,
                 uint32_t offset, uint32_t end, uint32_t line, uint32_t col, const char *fmt, ...)
    BHOPC_PRINTF(9, 10);

/* The end of the range of a diagnostic about the span [start, end) of a
 * construct known by its span only: the span, cut at the end of its first
 * line, before a `{` that ends that line (the head of a statement with a
 * block). Linear in the first line. */
uint32_t span_head_end(Compiler *c, uint32_t file, uint32_t start, uint32_t end);

/* The end line and column of the range [offset, end) of file, and true,
 * when it is one a diagnostic can carry: not empty, in the file, and
 * starting at line:col. */
bool source_range(Compiler *c, uint32_t file, uint32_t offset, uint32_t end, uint32_t line, uint32_t col,
                  uint32_t *end_line, uint32_t *end_col);

/* A construct at [offset, end) of file (line:col) the compiler cannot
 * handle: the tool failure `slug` (`not-implemented`, or
 * `libclang-unavailable`), counted in c->unimplemented and written unless
 * c->quiet_unimplemented, once per construct (docs/diagnostics.md "Tool
 * failures"). */
void compiler_unimplemented(Compiler *c, const char *slug, uint32_t file, uint32_t offset, uint32_t end,
                            uint32_t line, uint32_t col, const char *fmt, ...) BHOPC_PRINTF(8, 9);
/* After the checker: the held diagnostics become errors when other errors
 * stop the compiler before lowering, and are dropped otherwise. */
void diag_settle_held(Compiler *c);
/* After lowering: every held diagnostic is an error, unless an error with
 * its slug was reported on its line. */
void diag_settle_held_late(Compiler *c);

/* Writes all diagnostics to standard error, in file order and then source
 * order, in the human or the JSON form of docs/test-contract.md 1. */
void diags_print(Compiler *c);
/* The same, to `out`. */
void diags_write(Compiler *c, FILE *out);

#endif
