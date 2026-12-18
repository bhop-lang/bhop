/* The driver: the command line of docs/test-contract.md section 1, and the
 * pipeline of bootstrap/DESIGN.md section 1. */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE /* mkdtemp on Darwin */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <io.h>
#define DRIVER_PATH_CAP 4096
#define EXE_SUFFIX ".exe"
#define NULL_DEVICE "NUL"
#else
#define DRIVER_PATH_CAP PATH_MAX
#define EXE_SUFFIX ""
#define NULL_DEVICE "/dev/null"
#include <pthread.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "bundle.h"
#include "cgen.h"
#include "lir.h"
#include "dwarf_emit.h"
#include "native.h"
#include "kernel_target.h"
#include "check.h"
#include "compiler.h"
#include "dbgmap.h"
#include "fmt.h"
#include "incr.h"
#include "kir.h"
#include "lower.h"
#include "manifest.h"
#include "program.h"
#include "version.h"
#include "platform.h"
#include "../../runtime/bhop_stack.h"

#ifdef __APPLE__
/* Reserve the language main stack on the native process thread. */
#define BHOP_STACK_FLAG_VALUE(n) "-Wl,-stack_size," #n
#define BHOP_STACK_FLAG(n) BHOP_STACK_FLAG_VALUE(n)
#define BHOP_DARWIN_MAIN_STACK_FLAG BHOP_STACK_FLAG(BHOP_STACK_MAIN)
#endif

static const char usage[] =
    "usage: bhopc check [<path>] [--lib] [--bin <name>] [--manifest <file>] [--watch]\n"
    "                   [--diagnostics=json|xcode] [--stop-after=parse]\n"
    "                   [--cache=<dir>] [--build-log=<file>] [--dump-types=json]\n"
    "                   [<c-options>]\n"
    "       bhopc build [<path>] [-o <executable>] [--lib] [--bin <name>]\n"
    "                   [--manifest <file>] [--diagnostics=json|xcode]\n"
    "                   [--sanitize | --sanitize=thread] [--opt=<level>]\n"
    "                   [--target=<arch>-<os>] [--target-cpu=<cpu>]\n"
    "                   [--lto | --lto-incremental] [--kernel-target=<target[:ver,...]>]\n"
    "                   [--cache=<dir|auto>] [--build-log=<file>] [<c-options>]\n"
    "       bhopc run [<path>] [--bin <name>] [--manifest <file>] [--opt=<level>]\n"
    "                 [--backend=c|native] [-- <args>...]\n"
    "       bhopc test [<dir>] [--filter <substr>] [--manifest <file>] [--opt=<level>] [--watch]\n"
    "                  [--backend=c|native]\n"
    "       bhopc fetch [<manifest>]\n"
    "       bhopc fmt [<path>...] [--check] [--diff]\n"
    "       bhopc init [<dir>] [--lib] [--dry-run] [--force]\n"
    "       bhopc info [<topic>]\n"
    "       bhopc lsp\n"
    "       bhopc lldb|gdb [<args>...]\n"
    "       bhopc editor-config <editor> [--autosave] [--dry-run] [--remove]\n"
    "       bhopc completions <zsh|bash|fish>\n"
    "       bhopc derive <file.bhop>... [--check] [--stdout]\n"
    "       bhopc xcode [<dir>]\n"
    "       bhopc runtime-notices [--diagnostics=json]\n"
    "       bhopc help [<command>]\n"
    "       bhopc --version\n"
    "c-options: -L <dir>, -l <library>, each also with its value joined\n"
    "           (-Ldir), and <file>.c, a C source compiled and linked with\n"
    "           the program\n"
    "level: 1 (the default), 2, 3, or debug\n";

enum { LTO_OFF, LTO_ON, LTO_INCREMENTAL };
enum { EMIT_EXE, EMIT_STATIC_LIB, EMIT_SHARED_LIB };

typedef struct Options {
    const char *command;
    const char *path;
    const char *output;
    bool build;
    bool json;
    bool xcode_diags;
    bool stop_after_parse;
    bool dump_types;        /* check: --dump-types=json (DESIGN.md 4.19) */
    bool native_stack;      /* platform guards for a standalone executable */
    bool gcc_lto_symbols;  /* keep C identifiers in GCC ELF LTO objects */
    bool stack_probes;      /* Linux C toolchain probes large frames */
    uint8_t lto;            /* LTO_OFF, LTO_ON or LTO_INCREMENTAL */
    const char *lto_flag, *lto_linker;
    const char *lto_cache, *lto_cache_switch, *lto_cache_prefix;
    uint8_t sanitize;       /* 0, 1 --sanitize, 2 --sanitize=thread */
    uint8_t opt;            /* build: --opt=<level> (test-contract 1), 1 to 3,
                             * or OPT_DEBUG for --opt=debug */
    const char *cache_dir;  /* --cache=<dir> (test-contract 7.1) */
    const char *log_path;   /* --build-log=<file> (7.2) */
    /* <c-options> (test-contract 1), in order: the C sources compiled and
     * linked with the program, and -L and -l, each joined (`-Ldir`), for
     * the final link. */
    const char **csrcs, **libs;
    uint32_t ncsrcs, nlibs;
    /* Undocumented, for debugging the compiler; not part of any contract. */
    bool dump_ast;          /* check: print the syntax trees */
    bool dump_kir;          /* check, build: print the KIR of every body */
    bool dump_lir;          /* check, build: print the LIR of every function */
    bool dump_lir_opt;      /* build: print the LIR after lir_opt_program */
    bool lir_stats;         /* build: print LIR optimization statistics to stderr */
    bool native_backend;    /* build: native emitter (default on supported targets) */
    bool backend_explicit;  /* build: --backend=c|native or --emit-obj was passed */
    const TargetSpec *target; /* build: --target=<arch>-<os> (default host) */
    TargetSpec resolved_target; /* storage for target with --target-cpu applied */
    const char *target_cpu; /* build: --target-cpu=<cpu> (default target baseline) */
    bool target_cpu_explicit; /* true if --target-cpu was given on CLI */
    const char *emit_obj;   /* build: --emit-obj <path> (emit native .o only, skip linking) */
    KernelTargetSet kernel_targets; /* build: --kernel-target=ptx:sm_80,sm_89 (repeatable) */
    const char *emit_c;     /* build: also write the generated C here */
    /* Project manifest (`bhop.manifest`) options. */
    bool select_lib;        /* --lib: select library target or check dir as library */
    const char *select_bin; /* --bin <name>: select a single binary target */
    const char *manifest_path; /* --manifest <path>: explicit bhop.manifest */
    bool opt_explicit;      /* true if --opt=... was given on the command line */
    bool kernel_targets_explicit; /* true if --kernel-target was given on CLI */
    const char *const *manifest_dirs; /* project + dep dirs for native/kernel manifest rules */
    uint32_t nmanifest_dirs;
    /* `bhopc run` / `bhopc test` options. */
    bool run_cmd;
    bool test_cmd;
    const char *test_filter;
    char **run_argv;
    int run_argc;
    bool test_mode;
    const char *test_harness;
    bool warn_fmt;          /* emit warning[unformatted] on non-canonical files */
    bool no_warn_fmt;       /* --no-warn-fmt: suppress default manifest formatting warnings */
    uint8_t emit_lib;       /* EMIT_EXE, EMIT_STATIC_LIB, EMIT_SHARED_LIB */
    const char *emit_header;/* --emit-header <path.h>: generate C header for @export fns */
    bool no_dead_strip;     /* --no-dead-strip / `dead-strip off` */
    bool dead_strip_explicit;
    const char **keep_syms; /* --keep-symbol <sym> / `keep-symbol <sym>` */
    uint32_t nkeep_syms;
    const char *const *whole_libs; /* `lib-whole <path.a>` */
    uint32_t nwhole_libs;
} Options;

/* The tool failure `usage`; the usage text only in the plain form. */
BHOPC_NORETURN static void usage_error(const char *msg, const char *arg)
{
    if (tool_json) {
        tool_fail("usage", "%s%s", msg ? msg : "no command given", arg ? arg : "");
        exit(2);
    }
    if (msg)
        fprintf(stderr, "bhopc: %s%s\n", msg, arg ? arg : "");
    fputs(usage, stderr);
    exit(2);
}

static Options parse_args(int argc, char **argv)
{
    Options o = { .opt = 1, .target = target_host(), .kernel_targets = { .mask = KTARGET_CPU } };
    if (argc < 2)
        usage_error(NULL, NULL);
    o.command = argv[1];
    o.run_cmd = strcmp(o.command, "run") == 0;
    o.test_cmd = strcmp(o.command, "test") == 0;
    o.build = strcmp(o.command, "build") == 0 || o.run_cmd || o.test_cmd;
    if (!o.build && strcmp(o.command, "check") != 0)
        usage_error("unknown command: ", o.command);
    o.csrcs = malloc((size_t)argc * sizeof *o.csrcs);
    o.libs = malloc((size_t)argc * sizeof *o.libs);
    o.keep_syms = malloc((size_t)argc * sizeof *o.keep_syms);
    if (!o.csrcs || !o.libs || !o.keep_syms)
        fatal("out of memory");
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (o.run_cmd && strcmp(a, "--") == 0) {
            o.run_argv = argv + i + 1;
            o.run_argc = argc - (i + 1);
            break;
        }
        size_t alen = strlen(a);
        if (a[0] == '-' && (a[1] == 'L' || a[1] == 'l')) {
            /* A C option, with its value joined or as the next argument,
             * as pkg-config prints them; kept joined. */
            const char *v = a + 2;
            if (!*v) {
                if (i + 1 >= argc || !argv[i + 1][0])
                    usage_error("a value must follow ", a);
                v = argv[++i];
            }
            size_t n = strlen(v) + 3;
            char *joined = malloc(n);
            if (!joined)
                fatal("out of memory");
            snprintf(joined, n, "-%c%s", a[1], v);
            o.libs[o.nlibs++] = joined;
        } else if (a[0] != '-' && alen > 2 && strcmp(a + alen - 2, ".c") == 0)
            /* A C source of the program (13.4). */
            o.csrcs[o.ncsrcs++] = a;
        else if (strcmp(a, "--diagnostics=json") == 0)
            o.json = true;
        else if (strcmp(a, "--diagnostics=xcode") == 0)
            o.xcode_diags = true;
        else if (strcmp(a, "--stop-after=parse") == 0 && !o.build)
            o.stop_after_parse = true;
        else if (strcmp(a, "--dump-types=json") == 0 && !o.build)
            o.dump_types = true;
        else if (strcmp(a, "--dump-ast") == 0 && !o.build)
            o.dump_ast = true;
        else if (strcmp(a, "--dump-kir") == 0)
            o.dump_kir = true;
        else if (strcmp(a, "--dump-lir") == 0)
            o.dump_lir = true;
        else if (strcmp(a, "--dump-lir-opt") == 0)
            o.dump_lir_opt = true;
        else if (strcmp(a, "--lir-stats") == 0)
            o.lir_stats = true;
        else if (strcmp(a, "--backend=native") == 0 && o.build) {
            o.native_backend = true;
            o.backend_explicit = true;
        } else if (strcmp(a, "--backend=c") == 0 && o.build) {
            o.native_backend = false;
            o.backend_explicit = true;
        }
        else if (strncmp(a, "--target=", 9) == 0 && o.build) {
            const TargetSpec *t = target_find(a + 9);
            if (!t)
                usage_error("unknown target (expected aarch64-linux, aarch64-macos, x86_64-linux, x86_64-macos, or host): ", a + 9);
            o.target = t;
        }
        else if ((strncmp(a, "--target-cpu=", 13) == 0 || (strcmp(a, "--target-cpu") == 0 && i + 1 < argc)) && o.build) {
            const char *cpu = (a[12] == '=') ? (a + 13) : argv[++i];
            if (!*cpu)
                usage_error("empty --target-cpu: ", a);
            o.target_cpu = cpu;
            o.target_cpu_explicit = true;
        }
        else if (strcmp(a, "--emit-obj") == 0 && o.build && i + 1 < argc && !o.emit_obj) {
            o.emit_obj = argv[++i];
            o.native_backend = true;
            o.backend_explicit = true;
        }
        else if (strcmp(a, "--emit-lib=static") == 0 && o.build)
            o.emit_lib = EMIT_STATIC_LIB;
        else if (strcmp(a, "--emit-lib=shared") == 0 && o.build)
            o.emit_lib = EMIT_SHARED_LIB;
        else if (strcmp(a, "--emit-header") == 0 && o.build && i + 1 < argc && !o.emit_header)
            o.emit_header = argv[++i];
        else if (strncmp(a, "--emit-header=", 14) == 0 && o.build && a[14] && !o.emit_header)
            o.emit_header = a + 14;
        else if (strcmp(a, "--no-dead-strip") == 0 && o.build) {
            o.no_dead_strip = true;
            o.dead_strip_explicit = true;
        } else if (strcmp(a, "--keep-symbol") == 0 && o.build && i + 1 < argc)
            o.keep_syms[o.nkeep_syms++] = argv[++i];
        else if (strncmp(a, "--keep-symbol=", 14) == 0 && o.build && a[14])
            o.keep_syms[o.nkeep_syms++] = a + 14;
        else if ((strncmp(a, "--kernel-target=", 16) == 0 || (strcmp(a, "--kernel-target") == 0 && i + 1 < argc)) && o.build) {
            const char *spec = (a[15] == '=') ? (a + 16) : argv[++i];
            if (!*spec)
                usage_error("empty --kernel-target: ", a);
            if (!o.kernel_targets_explicit) {
                memset(&o.kernel_targets, 0, sizeof o.kernel_targets);
                o.kernel_targets_explicit = true;
            }
            char kerr[256] = { 0 };
            if (!kernel_target_parse_spec(spec, strlen(spec), &o.kernel_targets, kerr, sizeof kerr))
                usage_error(kerr, NULL);
        }
        else if (strncmp(a, "--cache=", 8) == 0 && a[8] && !o.cache_dir)
            o.cache_dir = a + 8;
        else if (strncmp(a, "--build-log=", 12) == 0 && a[12] && !o.log_path)
            o.log_path = a + 12;
        else if (strcmp(a, "--sanitize") == 0 && o.build)
            o.sanitize = 1;
        else if (strcmp(a, "--sanitize=thread") == 0 && o.build)
            o.sanitize = 2;
        else if (strcmp(a, "--lto") == 0 && o.build) {
            if (o.lto == LTO_OFF)
                o.lto = LTO_ON;
        } else if (strcmp(a, "--lto-incremental") == 0 && o.build)
            o.lto = LTO_INCREMENTAL;
        else if (strncmp(a, "--opt=", 6) == 0 && o.build) {
            /* The last one given counts, as with the C compiler's -O. */
            o.opt_explicit = true;
            if (strcmp(a + 6, "debug") == 0)
                o.opt = OPT_DEBUG;
            else if (a[6] >= '1' && a[6] <= '3' && !a[7])
                o.opt = (uint8_t)(a[6] - '0');
            else
                usage_error("the optimization level must be 1, 2, 3 or debug: ", a);
        }
        else if (strcmp(a, "--lib") == 0)
            o.select_lib = true;
        else if (strcmp(a, "--warn-fmt") == 0)
            o.warn_fmt = true;
        else if (strcmp(a, "--no-warn-fmt") == 0)
            o.no_warn_fmt = true;
        else if (strcmp(a, "--bin") == 0 && i + 1 < argc && !o.select_bin)
            o.select_bin = argv[++i];
        else if (strncmp(a, "--bin=", 6) == 0 && a[6] && !o.select_bin)
            o.select_bin = a + 6;
        else if (strcmp(a, "--manifest") == 0 && i + 1 < argc && !o.manifest_path)
            o.manifest_path = argv[++i];
        else if (strncmp(a, "--manifest=", 11) == 0 && a[11] && !o.manifest_path)
            o.manifest_path = a + 11;
        else if (strcmp(a, "--filter") == 0 && o.test_cmd && i + 1 < argc && !o.test_filter)
            o.test_filter = argv[++i];
        else if (strncmp(a, "--filter=", 9) == 0 && o.test_cmd && a[9] && !o.test_filter)
            o.test_filter = a + 9;
        else if (strcmp(a, "-o") == 0 && o.build && i + 1 < argc && !o.output)
            o.output = argv[++i];
        else if (strcmp(a, "--emit-c") == 0 && o.build && i + 1 < argc && !o.emit_c)
            o.emit_c = argv[++i];
        else if (a[0] == '-')
            usage_error("unknown option: ", a);
        else if (o.path)
            usage_error("more than one path: ", a);
        else
            o.path = a;
    }
    if (o.path && manifest_is_file_path(o.path)) {
        if (o.manifest_path)
            usage_error("manifest specified twice: ", o.path);
        o.manifest_path = o.path;
        o.path = NULL;
    }
    if (o.lto == LTO_INCREMENTAL && !o.cache_dir)
        o.cache_dir = ".bhop-cache";
    /* The cache checks only some bodies, and the dump is of every one. */
    if (o.dump_types && (o.cache_dir || o.log_path || o.stop_after_parse))
        usage_error("--dump-types=json cannot be combined with --cache, --build-log or --stop-after", NULL);
    return o;
}

/* ---- Running the C compiler (DESIGN.md 8) ------------------------------------ */

typedef Vec(char *) CStrs;

/* Walk up from the executable to locate the repository's runtime/ directory. */
static char *find_default_runtime(Compiler *c)
{
    char exe[4096];
    if (platform_executable_path(exe, sizeof exe)) {
        for (int up = 0; up < 5; up++) {
            char *slash = strrchr(exe, '/');
            if (!slash || slash == exe)
                break;
            *slash = 0;
            char cand[4200];
            snprintf(cand, sizeof cand, "%s/runtime/bhop_rt.h", exe);
            if (platform_file_kind(cand) == PLATFORM_FILE) {
                snprintf(cand, sizeof cand, "%s/runtime", exe);
                return arena_strndup(&c->arena, cand, strlen(cand));
            }
        }
    }
    return NULL;
}

/* Walk up from the executable to locate the repository's lib/std directory. */
static char *find_default_std(Compiler *c)
{
    char exe[4096];
    if (platform_executable_path(exe, sizeof exe)) {
        for (int up = 0; up < 6; up++) {
            char *slash = strrchr(exe, '/');
            if (!slash || slash == exe)
                break;
            *slash = 0;
            char cand[4200];
            snprintf(cand, sizeof cand, "%s/lib/std", exe);
            if (platform_file_kind(cand) == PLATFORM_DIRECTORY)
                return arena_strndup(&c->arena, cand, strlen(cand));
        }
    }
    return NULL;
}

static bool paths_same_dir(const char *a, const char *b)
{
    if (!a || !b)
        return false;
    char ra[4096], rb[4096];
    return platform_real_path(a, ra, sizeof ra)
        && platform_real_path(b, rb, sizeof rb)
        && strcmp(ra, rb) == 0;
}

/* The runtime/ directory of the repository: $BHOPC_RUNTIME, else found by
 * walking up from the executable (bootstrap/build/bhopc and
 * bootstrap/build/asan/bhopc), else the compiler's embedded bundle. */
static char *find_runtime(Compiler *c)
{
    const char *env = getenv("BHOPC_RUNTIME");
    if (env && *env)
        return arena_strndup(&c->arena, env, strlen(env));
    char *def = find_default_runtime(c);
    if (def)
        return def;
    const char *brt = bundle_runtime_dir(c);
    return brt ? (char *)brt : NULL;
}

/* Precompiled libbhop_rt.a next to bhopc or in the embedded bundle, used on
 * ordinary uncached builds to skip recompiling runtime/bhop_rt.c and std shims. */
static const char *find_prebuilt_runtime_archive(Compiler *c, const Options *o)
{
    if (o->sanitize || o->lto || o->emit_lib != EMIT_EXE || getenv("CC"))
        return NULL;
    const char *env_rt = getenv("BHOPC_RUNTIME");
    if (env_rt && *env_rt) {
        if (!paths_same_dir(env_rt, find_default_runtime(c)))
            return NULL;
    }
#ifdef BHOP_LINUX_STACK_TARGET
    if (o->native_stack && o->stack_probes)
        return NULL;
#endif
    char exe[4096];
    if (platform_executable_path(exe, sizeof exe)) {
        char *slash = strrchr(exe, '/');
        if (slash && slash > exe) {
            *slash = 0;
            char cand[4200];
            snprintf(cand, sizeof cand, "%s/runtime/libbhop_rt.a", exe);
            if (platform_file_kind(cand) == PLATFORM_FILE)
                return arena_strndup(&c->arena, cand, strlen(cand));
        }
    }
    return bundle_rt_archive(c);
}

/* True when the prebuilt libbhop_rt.a already contains the loaded std/ shims. */
static bool std_uses_prebuilt_shims(Compiler *c, const char *rt_input)
{
    if (!rt_input)
        return false;
    const char *env_std = getenv("BHOPC_STD");
    if (!env_std || !*env_std)
        return true;
    return paths_same_dir(env_std, find_default_std(c));
}

/* Runs argv with standard output and error going to `log_path`. Returns
 * the exit status, or -1 if it could not run. */
static int run_command(char **argv, const char *log_path)
{
    fflush(NULL);
#ifdef _WIN32
    return platform_windows_run_logged(argv, log_path, NULL);
#else
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        int fd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
            close(fd);
        }
        execvp(argv[0], argv);
        if (errno == ENOENT)
            dprintf(2, "cannot find '%s'; check its path or add its directory to PATH\n", argv[0]);
        else
            perror(argv[0]);
        _exit(127);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

/* The tool failure `c-compiler-failed`: "the C compiler failed (status
 * <status>) <how> <path>:", then the C compiler's output, which `log` holds. */
static void cc_failed(int status, const char *how, const char *path, const char *log)
{
    Vec(char) text = { 0 };
    Arena a = { 0 };
    FILE *f = platform_open_read(log);
    if (f) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
            vec_reserve(&a, &text, text.len + (uint32_t)n + 1);
            memcpy(text.items + text.len, buf, n);
            text.len += (uint32_t)n;
        }
        fclose(f);
    }
    if (!tool_json) {
        fprintf(stderr, "bhopc: the C compiler failed (status %d) %s %s:\n", status, how, path);
        if (text.len)
            fwrite(text.items, 1, text.len, stderr);
    } else {
        while (text.len && text.items[text.len - 1] == '\n')
            text.len--;
        vec_push(&a, &text, 0);
        tool_fail("c-compiler-failed", "the C compiler failed (status %d) %s %s:\n%s", status, how, path,
                  text.items);
    }
    arena_release(&a);
}

/* Which C compiler $CC is (cc_kind): 1 gcc, 2 clang, 3 another; known
 * once cc_kind has run, which compile_c and build_cached ask first. */
enum { CC_UNKNOWN, CC_GCC, CC_CLANG, CC_OTHER };
static int cc_known = CC_UNKNOWN;

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
#define BHOP_LINUX_STACK_TARGET 1
static void linux_stack_flags(Compiler *c, CStrs *args)
{
    vec_push(&c->arena, args, "-fstack-clash-protection");
#ifdef __aarch64__
    if (cc_known == CC_GCC) {
        /* glibc can provide a 4 KiB guard; AArch64 GCC defaults to 64 KiB. */
        vec_push(&c->arena, args, "--param=stack-clash-protection-guard-size=12");
        vec_push(&c->arena, args, "--param=stack-clash-protection-probe-interval=12");
    }
#endif
}
#endif

/* $CC can contain a wrapper and arguments, separated by whitespace. */
static void cc_words(Compiler *c, CStrs *args)
{
    const char *words = getenv("CC");
#ifdef _WIN32
    const char *fallback = "clang";
#else
    const char *fallback = "cc";
#endif
    if (!words || !*words)
        words = fallback;
    while (*words) {
        words += strspn(words, " \t");
        size_t n = strcspn(words, " \t");
        if (n)
            vec_push(&c->arena, args, arena_strndup(&c->arena, words, n));
        words += n;
    }
}

/* The C compiler's command: $CC (which may name a command with arguments,
 * such as "ccache gcc"), the language mode, and the flags every file
 * gets. */
static void cc_command(Compiler *c, const Options *o, const char *const *maps,
                       CStrs *args)
{
    cc_words(c, args);
    if (o->emit_lib == EMIT_SHARED_LIB && target_host()->os != BHOP_OS_WINDOWS)
        vec_push(&c->arena, args, "-fPIC");
#ifndef __APPLE__
    vec_push(&c->arena, args, "-ffunction-sections");
    vec_push(&c->arena, args, "-fdata-sections");
#endif
    if (o->lto_flag) {
        vec_push(&c->arena, args, (char *)o->lto_flag);
        /* GCC's LTO backend can partition a function into a .cold symbol
         * even with partitioning disabled on its quoted declaration. */
        if (cc_known == CC_GCC && !o->gcc_lto_symbols)
            vec_push(&c->arena, args, "-fno-reorder-blocks-and-partition");
    }
    /* -fno-stack-protector and the -Wno- options turn off work whose cost
     * grows faster than linearly in the size of one function (DESIGN.md 6):
     * stack-protector layout and gcc's access-analysis warnings. Neither
     * changes what the program does. */
    /* -fexceptions gives every frame the landing pads of its cleanup
     * variables, which the unwind of a stopped task runs (DESIGN.md 7.6). */
    /* --opt=<level> is the C compiler's -O<level>, for the generated C
     * and the runtime alike, and so in every object's key through this
     * command (DESIGN.md 8). --opt=debug builds without optimization, so
     * that every variable lives in memory for the debugger
     * (test-contract 1). Frame pointers
     * are kept in every build, leaf functions too, so that a sampling
     * profiler walks the stack without unwind tables (DESIGN.md 6.1). */
    static char *const levels[] = { "-O0", "-O1", "-O2", "-O3" };
    char *fixed[] = { "-std=c11", levels[o->opt], "-g", "-w", "-fno-strict-aliasing", "-fexceptions",
                      "-fno-omit-frame-pointer", "-mno-omit-leaf-frame-pointer",
                      "-ffp-contract=off", "-fno-delete-null-pointer-checks",
                      "-fno-stack-protector", "-Wno-free-nonheap-object",
                      "-Wno-mismatched-dealloc", "-Wno-dangling-pointer",
                      "-Wno-use-after-free", "-Wno-stringop-overflow",
                      "-Wno-stringop-overread", "-Wno-array-bounds" };
    for (size_t i = 0; i < sizeof fixed / sizeof fixed[0]; i++)
        vec_push(&c->arena, args, fixed[i]);
    if (o->target && o->target->cc_cpu_flag && target_is_host(o->target))
        vec_push(&c->arena, args, (char *)o->target->cc_cpu_flag);
#ifdef BHOP_LINUX_STACK_TARGET
    if (o->stack_probes) {
        linux_stack_flags(c, args);
        if (o->native_stack)
            vec_push(&c->arena, args, "-DBHOP_NATIVE_STACK=1");
    }
#endif
#ifdef __APPLE__
    /* The string table relocation in dbgmap.c follows DWARF5's offsets
     * section. Accelerator tables hash the original generated names, so
     * let dsymutil build its indexes after those names are rewritten. */
    if (cc_known == CC_CLANG) {
        vec_push(&c->arena, args, "-gdwarf-5");
        vec_push(&c->arena, args, "-mllvm");
        vec_push(&c->arena, args, "-accel-tables=Disable");
#if defined(__aarch64__)
        /* A compiler prologue can allocate a large frame before the
         * software check in its C body runs. Probe those frames too. */
        vec_push(&c->arena, args, "-fstack-check");
        if (o->native_stack)
            vec_push(&c->arena, args, "-DBHOP_NATIVE_STACK=1");
#endif
    }
#endif
    /* The executable holds no path of the temporary directory or of the
     * working directory, and no command line, so that it is the same
     * wherever it is built (test-contract 7.4). */
#ifdef _WIN32
    vec_push(&c->arena, args, "-gno-codeview-command-line");
    vec_push(&c->arena, args, "-fdebug-compilation-dir=.");
#endif
    vec_push(&c->arena, args, "-gno-record-gcc-switches");
    /* gcc collects its garbage only when its heap has grown by this
     * percent since the last collection (100 on a machine with 1 GB or
     * more), so its peak memory is up to twice the live data, by where
     * the last collection fell: a generated file of 4000 kernel functions
     * peaked at 1.9 GB with 0.7 GB live, and a few percent more
     * allocation moved that point and made the peak grow 2.2 times per
     * doubling. At 30 the peak is a third lower and grows with the live
     * data, for about 5% more time. clang ignores the parameter. */
    vec_push(&c->arena, args, "--param=ggc-min-expand=30");
    /* gcc's identical code folding of read-only variables (-fipa-icf, from
     * -O2) costs the square of the equal variables one function refers
     * to: 8000 equal module-level `str` constants read by one function
     * took twice as long to compile at -O2 as at -O1, ipa icf 61% of it,
     * and each doubling 2.4 times as long. Merging them saves only data,
     * never time. Folding of functions stays: it grows linearly. Not to
     * clang, which rejects the option; not settable per function, so not
     * a pragma. */
    if (cc_known == CC_GCC && o->opt >= 2)
        vec_push(&c->arena, args, "-fno-ipa-icf-variables");
    /* gcc aligns functions and loops from -O2 on. At -O1 a hot loop
     * starts wherever the code before it ends, so an unrelated change in
     * the same C file moved json_bench's string encoding by 21%; aligned,
     * runs differ by noise. The cost is a few bytes of padding. clang
     * aligns functions at -O1 already. CSE across jumps, also from -O2 on,
     * drops the stack check of a function inlined into a caller whose own
     * check implies it (BHOP_STACK_CHECK). */
    if (cc_known == CC_GCC && o->opt == 1) {
        vec_push(&c->arena, args, "-falign-functions=16");
        vec_push(&c->arena, args, "-falign-loops=16");
        vec_push(&c->arena, args, "-fcse-follow-jumps");
    }
    for (uint32_t i = 0; maps && maps[i]; i++)
        vec_push(&c->arena, args, (char *)maps[i]);
    if (o->sanitize) {
        /* ThreadSanitizer cannot be combined with AddressSanitizer
         * (test-contract 1). */
        vec_push(&c->arena, args, o->sanitize == 2 ? "-fsanitize=undefined,thread" : "-fsanitize=undefined,address");
        vec_push(&c->arena, args, "-fno-sanitize-recover=all");
        /* gcc's use-after-scope instrumentation costs memory that grows
         * faster than linearly in the addressable variables of one
         * function (a long function keeps every variable in memory, see
         * cgen.c): a 3000-term `&&` chain took 6.5 GB. Generated code
         * declares its variables at function scope, so the check finds
         * nothing there (DESIGN.md 6). */
        if (o->sanitize != 2)
            vec_push(&c->arena, args, "-fno-sanitize-address-use-after-scope");
        /* ThreadSanitizer keeps each thread's call stack, for its reports,
         * in a shadow stack of 65536 entries that it does not check, so a
         * recursion deeper than that, which a task's stack holds (11.1),
         * writes past it and crashes. Without the entry and exit hooks
         * races are still found; a report locates only the access. gcc's
         * parameter (clang ignores it). */
        else if (cc_known == CC_GCC)
            vec_push(&c->arena, args, "--param=tsan-instrument-func-entry-exit=0");
    }
}

/* Appends the n options opts to args. */
static void push_all(Compiler *c, CStrs *args, const char *const *opts, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        vec_push(&c->arena, args, (char *)opts[i]);
}

static char *path_in(Compiler *c, const char *dir, const char *fmt, uint32_t n)
{
    char name[64], buf[4200];
    snprintf(name, sizeof name, fmt, n);
    snprintf(buf, sizeof buf, "%s/%s", dir, name);
    return arena_strndup(&c->arena, buf, strlen(buf));
}

/* Whether the C compiler is gcc, which compiles a function marked
 * BHOP_UNOPT without optimization while optimizing the rest of its file
 * (DESIGN.md 6). Any other compiler gets a file holding such a function
 * at -O0. Asked only of a build with a function that long: the probe is
 * one run of the preprocessor. */
static bool cc_unopt_one(Compiler *c, const Options *o, const char *dir, const char *log, CStrs *temps)
{
    char *probe = path_in(c, dir, "ccprobe.c", 0);
    FILE *f = platform_open_write(probe);
    if (!f)
        return false;
    fputs("#if !defined(__GNUC__) || defined(__clang__)\n#error not gcc\n#endif\n", f);
    if (fclose(f) != 0)
        return false;
    vec_push(&c->arena, temps, probe);
    CStrs args = { 0 };
    cc_command(c, o, NULL, &args);
    vec_push(&c->arena, &args, "-E");
    vec_push(&c->arena, &args, probe);
    vec_push(&c->arena, &args, "-o");
    vec_push(&c->arena, &args, NULL_DEVICE);
    vec_push(&c->arena, &args, NULL);
    return run_command(args.items, log) == 0;
}

/* Which C compiler $CC is (cc_known): another one the build compiles
 * without .bhop columns (DESIGN.md 6.1). Asked once a run: one run of the
 * preprocessor. */
static int cc_kind(Compiler *c, const Options *o, const char *dir, const char *log, CStrs *temps)
{
    int kind = cc_known;
    if (kind != CC_UNKNOWN)
        return kind;
    cc_known = kind = CC_OTHER;
    char *probe = path_in(c, dir, "cckind.c", 0), *pout = path_in(c, dir, "cckind.i", 0);
    FILE *f = platform_open_write(probe);
    if (!f)
        return kind;
    fputs("#if defined(__clang__)\nbhop_cc_clang\n#elif defined(__GNUC__) && !defined(__INTEL_COMPILER)"
          " && !defined(__TINYC__)\nbhop_cc_gcc\n#endif\n", f);
    bool ok = fclose(f) == 0;
    vec_push(&c->arena, temps, probe);
    vec_push(&c->arena, temps, pout);
    CStrs args = { 0 };
    cc_command(c, o, NULL, &args);
    vec_push(&c->arena, &args, "-E");
    vec_push(&c->arena, &args, probe);
    vec_push(&c->arena, &args, "-o");
    vec_push(&c->arena, &args, pout);
    vec_push(&c->arena, &args, NULL);
    if (!ok || run_command(args.items, log) != 0 || !(f = platform_open_read(pout)))
        return kind;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        if (strstr(line, "bhop_cc_clang"))
            kind = CC_CLANG;
        else if (strstr(line, "bhop_cc_gcc"))
            kind = CC_GCC;
    }
    fclose(f);
    cc_known = kind;
    return kind;
}

/* Check the actual C backend, including flags supplied through CC. Use a
 * real fixed-size frame so a backend that does not implement probing
 * cannot enable native guards merely by accepting a flag. */
static void configure_stack_probes(Compiler *c, Options *o, const char *dir, const char *log, CStrs *temps)
{
#ifdef BHOP_LINUX_STACK_TARGET
    if (o->sanitize || (cc_known != CC_CLANG && cc_known != CC_GCC))
        return;
    char *src = path_in(c, dir, "stack-probe.c", 0), *out = path_in(c, dir, "stack-probe.s", 0);
    vec_push(&c->arena, temps, src);
    vec_push(&c->arena, temps, out);
    FILE *f = platform_open_write(src);
    if (!f)
        return;
    fputs("extern void use(char *);\nvoid probe(void) { char frame[131072]; use(frame); }\n", f);
    if (fclose(f) != 0)
        return;
    CStrs args = { 0 };
    cc_words(c, &args);
    linux_stack_flags(c, &args);
    vec_push(&c->arena, &args, "-fno-lto");
    vec_push(&c->arena, &args, "-Werror");
    vec_push(&c->arena, &args, "-O2");
    vec_push(&c->arena, &args, "-S");
    vec_push(&c->arena, &args, src);
    vec_push(&c->arena, &args, "-o");
    vec_push(&c->arena, &args, out);
    vec_push(&c->arena, &args, NULL);
    if (run_command(args.items, log) != 0 || !(f = platform_open_read(out)))
        return;
    char line[256];
    bool page_step = false, page_touch = false;
    while (fgets(line, sizeof line, f)) {
#ifdef __aarch64__
        page_step |= (strstr(line, "sub\tsp, sp, ") || strstr(line, "sub sp, sp, ")) &&
                     (strstr(line, "sp, sp, 4096") || strstr(line, "#4096") ||
                      strstr(line, "#1, lsl #12"));
        page_touch |= strstr(line, "xzr, [sp") != NULL;
#else
        page_step |= strstr(line, "$4096, %rsp") || strstr(line, "$4096,%rsp");
        page_touch |= (strstr(line, "orq") || strstr(line, "movq")) &&
                      strstr(line, "$0,") && strstr(line, "(%rsp)");
#endif
    }
    fclose(f);
    o->stack_probes = page_step && page_touch;
#else
    (void)c;
    (void)o;
    (void)dir;
    (void)log;
    (void)temps;
#endif
}

static void remove_lto_objects(Compiler *c, const char *path)
{
    if (!path)
        return;
    PlatformDir *d = platform_dir_open(path);
    if (!d)
        return;
    for (const char *entry; (entry = platform_dir_read(d)) != NULL;)
        if (strcmp(entry, ".") && strcmp(entry, "..")) {
            size_t n = strlen(path) + strlen(entry) + 2;
            char *file = arena_alloc(&c->arena, n);
            snprintf(file, n, "%s/%s", path, entry);
            platform_unlink_file(file);
        }
    platform_dir_close(d);
    platform_remove_entry(path);
}

static const char *concat_arg(Compiler *c, const char *flag, const char *path)
{
    size_t n = strlen(flag) + strlen(path) + 1;
    char *arg = arena_alloc(&c->arena, n);
    snprintf(arg, n, "%s%s", flag, path);
    return arg;
}

/* Give BunnyHopper-generated sources, the runtime and project sources the same
 * logical names for every path through the driver. */
static void source_prefix_maps(Compiler *c, const char *dir, const char *runtime, const char **maps)
{
    char cwd[4096];
    /* Both compilers try later prefix maps first. The workspace may
     * contain the runtime and TMPDIR, so install its broader map first. */
    unsigned n = 0;
    if (platform_real_path(".", cwd, sizeof cwd))
        maps[n++] = concat_arg(c, concat_arg(c, "-ffile-prefix-map=", cwd), "=.");
    maps[n++] = concat_arg(c, concat_arg(c, "-ffile-prefix-map=", runtime), "=bhopc-runtime");
    maps[n++] = concat_arg(c, concat_arg(c, "-ffile-prefix-map=", dir), "=bhopc");
    maps[n] = NULL;
}

/* BunnyHopper's LTO options select a driver and linker capability, not an
 * assumed default linker. Keep linker-only options out of object keys. */
static void lto_cache_args(Compiler *c, const Options *o, const char *cache, CStrs *args)
{
    if (!cache)
        return;
    if (o->lto_cache_switch) {
        vec_push(&c->arena, args, "-Xlinker");
        vec_push(&c->arena, args, (char *)o->lto_cache_switch);
    }
    if (cc_known == CC_CLANG)
        vec_push(&c->arena, args, "-Xlinker");
    const char *arg = o->lto_cache_prefix ? concat_arg(c, o->lto_cache_prefix, cache) : cache;
    vec_push(&c->arena, args, (char *)arg);
}

static bool lto_probe(Compiler *c, const Options *o, const char *cache, char *src, char *exe, const char *log)
{
    CStrs args = { 0 };
    cc_words(c, &args);
    vec_push(&c->arena, &args, (char *)o->lto_flag);
    if (o->lto_linker)
        vec_push(&c->arena, &args, (char *)o->lto_linker);
    lto_cache_args(c, o, cache, &args);
    vec_push(&c->arena, &args, src);
    vec_push(&c->arena, &args, "-o");
    vec_push(&c->arena, &args, exe);
    vec_push(&c->arena, &args, NULL);
    return run_command(args.items, log) == 0;
}

static bool configure_lto(Compiler *c, Options *o, const char *dir, const char *log, CStrs *temps)
{
    if (o->lto == LTO_OFF)
        return true;
    bool incremental = o->lto == LTO_INCREMENTAL;
    if (cc_known != CC_CLANG && cc_known != CC_GCC) {
        tool_fail("usage", "LTO requires Clang or GCC as the C compiler");
        return false;
    }

    o->lto_flag = cc_known == CC_CLANG ? "-flto=thin" : "-flto=auto";
#if defined(__ELF__)
    o->gcc_lto_symbols = cc_known == CC_GCC;
#endif
    if (incremental) {
        const char *cache = path_in(c, o->cache_dir, cc_known == CC_CLANG ? "lto-clang" : "lto-gcc", 0);
        o->lto_cache = cache;
        if (!platform_make_dirs(cache)) {
            tool_fail("cannot-write", "cannot use the LTO cache directory %s", cache);
            return false;
        }
        if (cc_known == CC_GCC)
            o->lto_cache_prefix = "-flto-incremental=";
        else {
#ifdef __APPLE__
            o->lto_cache_switch = "-cache_path_lto";
#else
            o->lto_cache_prefix = "--thinlto-cache-dir=";
#endif
        }
    }
    char *src = path_in(c, dir, "lto-probe.c", 0), *exe = path_in(c, dir, "lto-probe", 0);
    vec_push(&c->arena, temps, src);
    vec_push(&c->arena, temps, exe);
    FILE *f = platform_open_write(src);
    if (!f) {
        tool_fail("cannot-write", "cannot write %s", src);
        return false;
    }
    fputs("int main(void) { return 0; }\n", f);
    if (fclose(f) != 0) {
        tool_fail("cannot-write", "cannot write %s", src);
        return false;
    }
    /* Test the linker's cache option without populating the user's
     * cache with objects from the temporary probe's source file. */
    const char *probe_cache = incremental ? path_in(c, dir, "lto-probe-cache", 0) : NULL;
    if (probe_cache && !platform_make_dir(probe_cache)) {
        tool_fail("cannot-write", "cannot create the LTO probe cache: %s", strerror(errno));
        return false;
    }
    bool supported = lto_probe(c, o, probe_cache, src, exe, log);
#ifndef __APPLE__
    if (!supported && cc_known == CC_CLANG) {
        if (incremental) {
            o->lto_cache_switch = "-plugin-opt";
            o->lto_cache_prefix = "cache-dir=";
            supported = lto_probe(c, o, probe_cache, src, exe, log);
            if (!supported) {
                o->lto_cache_switch = NULL;
                o->lto_cache_prefix = "--thinlto-cache-dir=";
            }
        }
        CStrs words = { 0 };
        cc_words(c, &words);
        /* Respect a linker explicitly selected in CC. */
        bool explicit_linker = false;
        for (uint32_t i = 1; i < words.len; i++)
            if (!strncmp(words.items[i], "-fuse-ld=", 9) ||
                !strncmp(words.items[i], "--ld-path=", 10) ||
                !strcmp(words.items[i], "--ld-path"))
                explicit_linker = true;
        if (!supported && !explicit_linker) {
            o->lto_linker = "-fuse-ld=lld";
            supported = lto_probe(c, o, probe_cache, src, exe, log);
        }
    }
#endif
    remove_lto_objects(c, probe_cache);
    if (supported)
        return true;
    if (incremental && cc_known == CC_GCC)
        tool_fail("usage", "--lto-incremental requires GCC 15 or later with LTO support, or Clang with a compatible linker");
    else
        tool_fail("usage", "the selected C compiler and linker do not support %s",
                  incremental ? "--lto-incremental" : "--lto");
    return false;
}

/* Opens the generated C: the text in memory, or the file `marked`. */
static FILE *open_marked(const char *marked, const char *text, size_t len)
{
    if (!marked) {
#ifdef _WIN32
        FILE *f = platform_windows_temp_file();
        if (f && ((len && fwrite(text, 1, len, f) != len) || fseek(f, 0, SEEK_SET) != 0)) {
            fclose(f);
            return NULL;
        }
        return f;
#else
        return len ? fmemopen((void *)text, len, "r") : platform_open_read(NULL_DEVICE);
#endif
    }
    return platform_open_read(marked);
}

/* Writes the generated C (open_marked) to cpath as dm_convert's mode
 * says; m is filled for DM_IDS. */
static bool write_c(const char *marked, const char *text, size_t len, const char *cpath, DmMode mode, DbgMap *m)
{
    FILE *in = open_marked(marked, text, len);
    if (!in)
        return false;
    FILE *out = platform_open_write(cpath);
    bool ok = out && dm_convert(in, out, mode, m);
    if (out && fclose(out) != 0 && ok) {
        ok = false;
        if (mode == DM_IDS)
            dm_free(m);
    }
    fclose(in);
    return ok;
}

/* Compiles C file cpath, written with map m, through its assembly into
 * obj: `-S` to `<stem>.s`, rewrite to `<stem>.k.s`, then assemble.
 * For GCC LTO, only early DWARF strings are rewritten. Otherwise rewrite
 * symbols and, if `lines` is set, columns and line IDs. -1 when the
 * C compiler fails, 1 when the rewrite or the assembler does, 0 when done. */
static int compile_asm(Compiler *c, const char *log, char *const *base, uint32_t nbase, const char *stem,
                       const char *cpath, const DbgMap *m, bool lines, int kind, bool lto_debug,
                       const char *obj, CStrs *temps)
{
    char name[4200];
    snprintf(name, sizeof name, "%s.s", stem);
    char *spath = arena_strndup(&c->arena, name, strlen(name));
    snprintf(name, sizeof name, "%s.k.s", stem);
    char *rpath = arena_strndup(&c->arena, name, strlen(name));
    vec_push(&c->arena, temps, spath);
    vec_push(&c->arena, temps, rpath);
    CStrs args = { 0 };
    push_all(c, &args, (const char *const *)base, nbase);
    vec_push(&c->arena, &args, "-S");
    /* gcc names the attributes of its debugging information in comments
     * only with -dA; clang always. */
    if (lines && kind == CC_GCC)
        vec_push(&c->arena, &args, "-dA");
    /* Without the map, the C's columns are not .bhop ones (test-contract
     * 1): none. */
    if (!lines)
        vec_push(&c->arena, &args, "-gno-column-info");
    vec_push(&c->arena, &args, (char *)cpath);
    vec_push(&c->arena, &args, "-o");
    vec_push(&c->arena, &args, spath);
    vec_push(&c->arena, &args, NULL);
    if (run_command(args.items, log) != 0)
        return -1;
    FILE *si = platform_open_read(spath), *so = platform_open_write(rpath);
#ifdef __APPLE__
    const bool macho = true;
#else
    const bool macho = false;
#endif
    bool ok = si && so && (lto_debug ? dm_rewrite_lto_debug(m, si, so)
                                     : dm_rewrite_asm(m, si, so, kind == CC_GCC, lines, macho));
    if (si)
        fclose(si);
    if (so && fclose(so) != 0)
        ok = false;
    platform_unlink_file(spath);
    bool done = false;
    if (ok) {
        CStrs as = { 0 };
        cc_words(c, &as);
        vec_push(&c->arena, &as, "-c");
        vec_push(&c->arena, &as, rpath);
        vec_push(&c->arena, &as, "-o");
        vec_push(&c->arena, &as, (char *)obj);
        vec_push(&c->arena, &as, NULL);
        done = run_command(as.items, log) == 0;
    }
    platform_unlink_file(rpath);
    return done ? 0 : 1;
}

/* Stable final-link flags belong in the link key as well as the command.
 * ld64 otherwise uses the requested output's basename as the ad-hoc
 * signing identifier, making the same program differ across output names. */
static void link_identity_flags(Compiler *c, CStrs *args)
{
#ifdef __APPLE__
    vec_push(&c->arena, args, "-Xlinker");
    vec_push(&c->arena, args, "-final_output");
    vec_push(&c->arena, args, "-Xlinker");
    vec_push(&c->arena, args, "bhop");
#else
    (void)c;
    (void)args;
#endif
}

/* Make Darwin's debug map paths independent of mkdtemp. dsymutil gets
 * the removed prefix explicitly while the objects are still alive.
 * These temporary paths must stay out of the link key. */
static void link_debug_flags(Compiler *c, const char *dir, CStrs *args)
{
#ifdef __APPLE__
    size_t n = strlen(dir) + 2;
    char *prefix = arena_alloc(&c->arena, n);
    snprintf(prefix, n, "%s/", dir);
    vec_push(&c->arena, args, "-Xlinker");
    vec_push(&c->arena, args, "-oso_prefix");
    vec_push(&c->arena, args, "-Xlinker");
    vec_push(&c->arena, args, prefix);
#else
    (void)c;
    (void)dir;
    (void)args;
#endif
}

/* ld64 produces native objects from the linked LLVM bitcode. Keep
 * them until dsymutil has read the final debug map. */
static const char *link_lto_debug_flags(Compiler *c, const Options *o, const char *dir, CStrs *args)
{
#ifdef __APPLE__
    if (o->lto) {
        const char *objects = path_in(c, dir, "lto-objects", 0);
        vec_push(&c->arena, args, "-Xlinker");
        vec_push(&c->arena, args, "-object_path_lto");
        vec_push(&c->arena, args, "-Xlinker");
        vec_push(&c->arena, args, (char *)objects);
        return objects;
    }
#else
    (void)c;
    (void)o;
    (void)dir;
    (void)args;
#endif
    return NULL;
}

/* Mach-O keeps DWARF in object files. Materialize the dSYM bundle
 * before our temporary objects are removed; incr.c caches its contents. */
static int finish_debug(const Options *o, const char *dir, const char *log)
{
#ifdef __APPLE__
    size_t n = strlen(o->output) + 6;
    char *path = malloc(n);
    if (!path)
        fatal("out of memory");
    snprintf(path, n, "%s.dSYM", o->output);
    char *args[] = { "xcrun", "dsymutil", "--oso-prepend-path", (char *)dir,
                     "-o", path, (char *)o->output, NULL };
    int r = run_command(args, log);
    free(path);
    if (r != 0) {
        cc_failed(r, "creating debug information for", o->output, log);
        return 2;
    }
#else
    (void)o;
    (void)dir;
    (void)log;
#endif
    return 0;
}

/* Resolve binutils with the same GCC driver that produces the ELF file. */
static char *gcc_binutil(Compiler *c, const char *name, const char *log)
{
    CStrs args = { 0 };
    cc_words(c, &args);
    vec_push(&c->arena, &args, (char *)concat_arg(c, "-print-prog-name=", name));
    vec_push(&c->arena, &args, NULL);
    if (run_command(args.items, log) != 0)
        return NULL;
    FILE *f = platform_open_read(log);
    if (!f)
        return NULL;
    Vec(char) line = {0};
    int ch;
    while ((ch = fgetc(f)) != EOF && ch != '\n' && ch != '\r')
        vec_push(&c->arena, &line, (char)ch);
    bool ok = !ferror(f);
    fclose(f);
    return ok && line.len ? arena_strndup(&c->arena, line.items, line.len) : NULL;
}

static int restore_lto_symbols(Compiler *c, const Options *o, const DbgMap *m,
                               const char *dir, const char *log, CStrs *temps)
{
    if (!m->syms.n)
        return 0;
    char *nm = gcc_binutil(c, "nm", log), *objcopy = gcc_binutil(c, "objcopy", log);
    if (!nm || !objcopy) {
        tool_fail("cannot-read", "cannot find GCC's nm and objcopy");
        return 2;
    }
    char *list[] = { nm, "-j", "--defined-only", "--", (char *)o->output, NULL };
    int r = run_command(list, log);
    if (r) {
        cc_failed(r, "reading linked symbols in", o->output, log);
        return 2;
    }
    char *path = path_in(c, dir, "lto-rename.args", 0);
    vec_push(&c->arena, temps, path);
    FILE *in = platform_open_read(log), *out = platform_open_write(path);
    bool ok = in && out && dm_write_symbol_renames(m, in, out);
    if (in)
        fclose(in);
    long size = out ? ftell(out) : -1;
    if (out && fclose(out) != 0)
        ok = false;
    if (!ok || size < 0) {
        tool_fail("cannot-write", "cannot prepare LTO symbol names for %s", o->output);
        return 2;
    }
    if (!size)
        return 0;
    char *rename[] = { objcopy, (char *)concat_arg(c, "@", path), "--", (char *)o->output, NULL };
    r = run_command(rename, log);
    if (r)
        cc_failed(r, "restoring linked symbols in", o->output, log);
    return r ? 2 : 0;
}

/* Retain maps alongside incremental translation units whose C text may
 * be omitted on a later link. A missing cache entry just asks for text. */
static bool collect_cached_lto_symbols(Compiler *c, DbgMap *m, const IncrTu *tus, uint32_t ntus,
                                       const char *dir, CStrs *temps)
{
    char *path = path_in(c, dir, "lto-symmap", 0);
    vec_push(&c->arena, temps, path);
    for (uint32_t i = 0; i < ntus; i++) {
        const IncrTu *tu = &tus[i];
        if (!tu->text && !incr_file_get(c, "lto-syms", tu->text_hash, path)) {
            incr_restart_text(c);
            return false;
        }
        FILE *in = open_marked(tu->text ? NULL : path, tu->text, tu->len);
        FILE *copy = tu->text ? platform_open_write(path) : NULL;
        bool ok = in && (!tu->text || copy) && dm_collect_symbols(m, in, copy);
        if (in)
            fclose(in);
        if (copy && fclose(copy) != 0)
            ok = false;
        if (!ok) {
            tool_fail("cannot-write", "cannot collect LTO symbols for module %s", tu->module);
            return false;
        }
        if (tu->text)
            incr_file_put(c, "lto-syms", tu->text_hash, path);
    }
    return true;
}

static int compile_object(Compiler *c, char **args, const char *obj, const char *log)
{
#ifdef _WIN32
    /* S_OBJNAME is independent of the source prefix maps. */
    CStrs command = { 0 };
    for (size_t i = 0; args[i]; i++)
        vec_push(&c->arena, &command, args[i]);
    const char *sep = platform_last_separator(obj);
    vec_push(&c->arena, &command, "-Xclang");
    vec_push(&c->arena, &command, (char *)concat_arg(c, "-object-file-name=", sep ? sep + 1 : obj));
    vec_push(&c->arena, &command, NULL);
    args = command.items;
#else
    (void)c;
    (void)obj;
#endif
    return run_command(args, log);
}

/* Compiles the generated C (open_marked) into obj, base[0..nbase) being
 * the C compiler's command. With gcc or clang, through the assembly, whose
 * lines and columns are made .bhop ones and whose functions are named by
 * their symbols (dbgmap.h); when the lines cannot be rewritten, through
 * the assembly with the symbols only; directly, with .bhop lines, no
 * columns and the symbols as asm labels, when the compiler is another or
 * the C compiler fails (DESIGN.md 6.1). The files are named after
 * `stem`. */
static int compile_marked(Compiler *c, const Options *o, const char *dir, const char *log, char *const *base,
                          uint32_t nbase, const char *stem, const char *marked, const char *text, size_t len,
                          const char *obj, CStrs *temps)
{
    char name[4200];
    snprintf(name, sizeof name, "%s.c", stem);
    char *cpath = arena_strndup(&c->arena, name, strlen(name));
    vec_push(&c->arena, temps, cpath);
    int kind = cc_kind(c, o, dir, log, temps);
    if (o->gcc_lto_symbols) {
        DbgMap m = { 0 };
        bool wrote = write_c(marked, text, len, cpath, DM_NAMES, &m);
        int r = wrote ? compile_asm(c, log, base, nbase, stem, cpath, &m, false, kind, true, obj, temps) : 1;
        dm_free(&m);
        if (r)
            cc_failed(r, "preparing GCC LTO object from", cpath, log);
        return r ? 2 : 0;
    }
    /* On COFF, let Clang apply asm labels to both definitions and linker
     * directives. The assembly debug-map pass handles ELF and Mach-O. */
    if (!o->lto && target_host()->obj_fmt != TARGET_OBJ_COFF && (kind == CC_GCC || kind == CC_CLANG)) {
        DbgMap m;
        int r = 1;
        if (write_c(marked, text, len, cpath, DM_IDS, &m)) {
            r = compile_asm(c, log, base, nbase, stem, cpath, &m, true, kind, false, obj, temps);
            dm_free(&m);
        }
        if (r > 0 && write_c(marked, text, len, cpath, DM_NAMES, &m)) {
            r = compile_asm(c, log, base, nbase, stem, cpath, &m, false, kind, false, obj, temps);
            dm_free(&m);
        }
        if (!r)
            return 0;
    }
    if (!write_c(marked, text, len, cpath, DM_PLAIN, NULL)) {
        tool_fail("cannot-write", "cannot write %s", cpath);
        return 2;
    }
    CStrs args = { 0 };
    push_all(c, &args, (const char *const *)base, nbase);
    /* The C's columns are not .bhop ones (test-contract 1): none. */
    if (kind == CC_GCC || kind == CC_CLANG)
        vec_push(&c->arena, &args, "-gno-column-info");
    vec_push(&c->arena, &args, "-c");
    vec_push(&c->arena, &args, cpath);
    vec_push(&c->arena, &args, "-o");
    vec_push(&c->arena, &args, (char *)obj);
    vec_push(&c->arena, &args, NULL);
    int r = compile_object(c, args.items, obj, log);
    if (r != 0) {
        cc_failed(r, "on", cpath, log);
        return 2;
    }
    return 0;
}

static bool hash_file(Hasher *h, const char *path);

/* Compiles the C/ObjC source src into the object obj, which goes to temps and
 * objects; h, if given, takes the source's bytes. */
static int compile_c_source_flags(Compiler *c, const Options *o, const char *log, const char *const *maps,
                                  const char *inc, const char *src, const CStrs *cflags, char *obj, CStrs *temps,
                                  CStrs *objects, Hasher *h)
{
    if (h ? !hash_file(h, src) : platform_file_kind(src) != PLATFORM_FILE) {
        tool_fail_at("cannot-read", src, 0, 0, 0, 0, "cannot read %s", src);
        return 2;
    }
    CStrs args = { 0 };
    cc_command(c, o, maps, &args);
    if (cflags) {
        for (uint32_t i = 0; i < cflags->len; i++)
            vec_push(&c->arena, &args, cflags->items[i]);
    }
    vec_push(&c->arena, &args, (char *)inc);
    vec_push(&c->arena, &args, "-c");
    vec_push(&c->arena, &args, (char *)src);
    vec_push(&c->arena, &args, "-o");
    vec_push(&c->arena, &args, obj);
    vec_push(&c->arena, &args, NULL);
    int r = compile_object(c, args.items, obj, log);
    if (r != 0) {
        cc_failed(r, "on", src, log);
        return 2;
    }
    vec_push(&c->arena, temps, obj);
    vec_push(&c->arena, objects, obj);
    return 0;
}

static int compile_c_source(Compiler *c, const Options *o, const char *log, const char *const *maps,
                            const char *inc, const char *src, char *obj, CStrs *temps, CStrs *objects, Hasher *h)
{
    return compile_c_source_flags(c, o, log, maps, inc, src, NULL, obj, temps, objects, h);
}

/* Returns true if any explicit CLI C source lives inside `mod_dir`. */
static bool has_explicit_csrc_in_dir(const Options *o, const char *mod_dir)
{
    char dir_real[DRIVER_PATH_CAP];
    const char *dp = platform_real_path(mod_dir, dir_real, sizeof dir_real) ? dir_real : mod_dir;
    size_t dlen = strlen(dp);
    for (uint32_t i = 0; i < o->ncsrcs; i++) {
        char src_real[DRIVER_PATH_CAP];
        const char *sp = platform_real_path(o->csrcs[i], src_real, sizeof src_real) ? src_real : o->csrcs[i];
        if (strncmp(sp, dp, dlen) == 0 && sp[dlen] == '/' && strchr(sp + dlen + 1, '/') == NULL)
            return true;
    }
    return false;
}

typedef struct {
    const char *src;
    char *obj;
    CStrs cflags;
    char *log;
    char *err;
#ifndef _WIN32
    pid_t pid;
#endif
    int status;
} ShimJob;

typedef Vec(ShimJob) ShimJobs;

#ifndef _WIN32
static uint32_t cc_jobs(void);
#endif

static int run_shim_jobs(Compiler *c, const Options *o, const char *dir, const char *log, const char *const *maps,
                         const char *inc, ShimJobs *jobs, CStrs *temps, CStrs *objects, Hasher *h)
{
    for (uint32_t i = 0; i < jobs->len; i++) {
        const char *src = jobs->items[i].src;
        if (h ? !hash_file(h, src) : platform_file_kind(src) != PLATFORM_FILE) {
            tool_fail_at("cannot-read", src, 0, 0, 0, 0, "cannot read %s", src);
            return 2;
        }
    }
    if (jobs->len == 0)
        return 0;
#ifndef _WIN32
    if (jobs->len > 1 && cc_jobs() > 1) {
        uint32_t max = cc_jobs(), next = 0, running = 0;
        if (max > jobs->len)
            max = jobs->len;
        uint32_t *slot = arena_alloc(&c->arena, max * sizeof *slot);
        for (uint32_t i = 0; i < jobs->len; i++) {
            jobs->items[i].log = path_in(c, dir, "shim%u.log", i);
            jobs->items[i].err = path_in(c, dir, "shim%u.err", i);
            vec_push(&c->arena, temps, jobs->items[i].log);
            vec_push(&c->arena, temps, jobs->items[i].err);
        }
        while (next < jobs->len || running) {
            if (next < jobs->len && running < max) {
                ShimJob *j = &jobs->items[next];
                fflush(NULL);
                j->pid = fork();
                if (j->pid == 0) {
                    int fd = open(j->err, O_WRONLY | O_CREAT | O_TRUNC, 0600);
                    if (fd >= 0) {
                        dup2(fd, 2);
                        close(fd);
                    }
                    CStrs args = { 0 };
                    cc_command(c, o, maps, &args);
                    for (uint32_t k = 0; k < j->cflags.len; k++)
                        vec_push(&c->arena, &args, j->cflags.items[k]);
                    vec_push(&c->arena, &args, (char *)inc);
                    vec_push(&c->arena, &args, "-c");
                    vec_push(&c->arena, &args, (char *)j->src);
                    vec_push(&c->arena, &args, "-o");
                    vec_push(&c->arena, &args, j->obj);
                    vec_push(&c->arena, &args, NULL);
                    int r = compile_object(c, args.items, j->obj, j->log);
                    if (r != 0)
                        cc_failed(r, "on", j->src, j->log);
                    fflush(NULL);
                    _exit(r != 0 ? 2 : 0);
                }
                if (j->pid > 0) {
                    slot[running++] = next++;
                    continue;
                }
                if (!running)
                    fatal("cannot start the C compiler: %s", strerror(errno));
            }
            int st;
            pid_t pid = waitpid(-1, &st, 0);
            if (pid < 0) {
                if (errno == EINTR)
                    continue;
                fatal("waiting for the C compiler: %s", strerror(errno));
            }
            for (uint32_t k = 0; k < running; k++) {
                ShimJob *j = &jobs->items[slot[k]];
                if (j->pid == pid) {
                    j->status = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
                    slot[k] = slot[--running];
                    break;
                }
            }
        }
        for (uint32_t i = 0; i < jobs->len; i++) {
            ShimJob *j = &jobs->items[i];
            if (j->status != 0) {
                bool said = false;
                FILE *f = platform_open_read(j->err);
                if (f) {
                    char buf[4096];
                    size_t n;
                    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
                        fwrite(buf, 1, n, stderr);
                        said = true;
                    }
                    fclose(f);
                }
                if (said)
                    tool_failures++;
                else
                    cc_failed(j->status, "on", j->src, j->log);
                return 2;
            }
            vec_push(&c->arena, temps, j->obj);
            vec_push(&c->arena, objects, j->obj);
        }
        return 0;
    }
#else
    (void)dir;
#endif
    for (uint32_t i = 0; i < jobs->len; i++) {
        ShimJob *j = &jobs->items[i];
        const CStrs *cf = j->cflags.len ? &j->cflags : NULL;
        if (compile_c_source_flags(c, o, log, maps, inc, j->src, cf, j->obj, temps, objects, NULL))
            return 2;
    }
    return 0;
}

/* Parses `<mod_dir>/bhop.manifest` (or legacy `native.manifest`), queuing
 * listed sources for the host OS and appending linker flags to `extra_libs`.
 * Returns 0 if no manifest exists, 1 if manifest was handled, 2 on error. */
static int handle_pkg_manifest(Compiler *c, const Options *o, const char *mod_dir, const char *dir,
                               uint32_t *shim_idx, ShimJobs *jobs, CStrs *extra_libs, Hasher *h)
{
    char mpath[DRIVER_PATH_CAP];
    snprintf(mpath, sizeof mpath, "%s/bhop.manifest", mod_dir);
    if (platform_file_kind(mpath) != PLATFORM_FILE) {
        snprintf(mpath, sizeof mpath, "%s/native.manifest", mod_dir);
        if (platform_file_kind(mpath) != PLATFORM_FILE)
            return 0;
    }
    if (has_explicit_csrc_in_dir(o, mod_dir))
        return 1;
    if (h)
        hash_file(h, mpath);
    FILE *f = platform_open_read(mpath);
    if (!f)
        return 0;
    CStrs cflags = { 0 };
    CStrs msrcs = { 0 };
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        char *s = manifest_host_line(line);
        if (!s)
            continue;
        if (strncmp(s, "flag ", 5) == 0) {
            const char *v = s + 5;
            while (*v == ' ' || *v == '\t') v++;
            if (*v) {
                char *cp = arena_alloc(&c->arena, strlen(v) + 1);
                strcpy(cp, v);
                vec_push(&c->arena, &cflags, cp);
            }
        } else if (strncmp(s, "src ", 4) == 0) {
            const char *v = s + 4;
            while (*v == ' ' || *v == '\t') v++;
            if (*v) {
                char full[DRIVER_PATH_CAP];
                snprintf(full, sizeof full, "%s/%s", mod_dir, v);
                char *cp = arena_alloc(&c->arena, strlen(full) + 1);
                strcpy(cp, full);
                vec_push(&c->arena, &msrcs, cp);
            }
        } else if (strncmp(s, "lib ", 4) == 0) {
            const char *v = s + 4;
            while (*v == ' ' || *v == '\t') v++;
            if (*v && extra_libs) {
                size_t n = strlen(v) + 3;
                char *cp = arena_alloc(&c->arena, n);
                snprintf(cp, n, "-l%s", v);
                vec_push(&c->arena, extra_libs, cp);
            }
        } else if (strncmp(s, "framework ", 10) == 0) {
            const char *v = s + 10;
            while (*v == ' ' || *v == '\t') v++;
            if (*v && extra_libs) {
                char *cp = arena_alloc(&c->arena, strlen(v) + 1);
                strcpy(cp, v);
                vec_push(&c->arena, extra_libs, "-framework");
                vec_push(&c->arena, extra_libs, cp);
            }
        }
    }
    fclose(f);
    for (uint32_t i = 0; i < msrcs.len; i++) {
        ShimJob job = { 0 };
        job.src = msrcs.items[i];
        job.obj = path_in(c, dir, "mshim%u.o", (*shim_idx)++);
        job.cflags = cflags;
        vec_push(&c->arena, jobs, job);
    }
    return 1;
}

/* Scans `<mod_dir>/bhop.manifest` across all loaded modules (root project and
 * packages) for `kernel-target <targets>` and `kernel <target> <name>...`
 * declarations, populating `plan`. */
static bool collect_manifest_kernels(Compiler *c, const Options *o, KernelPlan *plan)
{
    memset(plan, 0, sizeof *plan);
    plan->global_targets = o->kernel_targets;

    Vec(KernelDirTarget) dir_targets = { 0 };
    Vec(KernelSpec) specs = { 0 };
    Program *p = c->prog;

    for (uint32_t m = 0; m < p->modules.len; m++) {
        const Module *mod = p->modules.items[m];
        const char *mod_dir = (mod && mod->dir) ? mod->dir : ".";
        /* Avoid parsing the same directory twice. */
        bool dup = false;
        for (uint32_t prev = 0; prev < m; prev++) {
            const char *pd = (p->modules.items[prev] && p->modules.items[prev]->dir)
                             ? p->modules.items[prev]->dir : ".";
            if (strcmp(pd, mod_dir) == 0) { dup = true; break; }
        }
        if (dup) continue;

        char mpath[DRIVER_PATH_CAP];
        snprintf(mpath, sizeof mpath, "%s/bhop.manifest", mod_dir);
        FILE *f = platform_open_read(mpath);
        if (!f) continue;

        KernelTargetSet dir_set = { 0 };
        char line[1024];
        while (fgets(line, sizeof line, f)) {
            char *s = manifest_host_line(line);
            if (!s)
                continue;
            if (strncmp(s, "kernel-target ", 14) == 0) {
                const char *v = s + 14;
                while (*v == ' ' || *v == '\t') v++;
                char kerr[256] = { 0 };
                if (!kernel_target_parse_spec(v, strlen(v), &dir_set, kerr, sizeof kerr)) {
                    fprintf(stderr, "bhopc: error[manifest-kernel]: %s in %s\n", kerr, mpath);
                    fclose(f);
                    return false;
                }
            } else if (strncmp(s, "kernel ", 7) == 0) {
                const char *v = s + 7;
                while (*v == ' ' || *v == '\t') v++;
                const char *sp = v;
                while (*sp && *sp != ' ' && *sp != '\t') sp++;
                uint32_t kt = 0;
                KernelTargetVersion min_ver = { 0, 0 };
                char kerr[256] = { 0 };
                if (!kernel_target_parse_manifest_single(v, (size_t)(sp - v), &kt, &min_ver, kerr, sizeof kerr)) {
                    fprintf(stderr, "bhopc: error[manifest-kernel]: %s in %s\n", kerr, mpath);
                    fclose(f);
                    return false;
                }
                v = sp;
                while (*v == ' ' || *v == '\t') v++;
                while (*v) {
                    const char *end = v;
                    while (*end && *end != ' ' && *end != '\t' && *end != ',') end++;
                    size_t nlen = (size_t)(end - v);
                    if (nlen > 0) {
                        char *nm = arena_alloc(&c->arena, nlen + 1);
                        memcpy(nm, v, nlen);
                        nm[nlen] = '\0';
                        vec_push(&c->arena, &specs, ((KernelSpec){ mod_dir, nm, kt, min_ver }));
                    }
                    v = end;
                    while (*v == ' ' || *v == '\t' || *v == ',') v++;
                }
            }
        }
        fclose(f);
        if (dir_set.mask & kernel_target_device_mask())
            vec_push(&c->arena, &dir_targets, ((KernelDirTarget){ mod_dir, dir_set }));
    }

    plan->dir_targets = dir_targets.items;
    plan->n_dir_targets = dir_targets.len;
    plan->specs = specs.items;
    plan->n_specs = specs.len;
    return true;
}

static int compile_kernel_table(Compiler *c, const KirProgram *kp, const Options *o, const KernelPlan *plan,
                                const char *dir, const char *log, const char *const *maps, const char *inc,
                                CStrs *temps, CStrs *objects)
{
    if (!kernel_plan_needs_device(plan))
        return 0;
    char *kc = path_in(c, dir, "kernels_table.c", 0);
    FILE *kf = platform_open_write(kc);
    if (!kf) {
        tool_fail("cannot-write", "cannot write kernel table %s", kc);
        return 2;
    }
    bool ok = kernel_emit_table_c(c, kp, plan, kf);
    fclose(kf);
    if (!ok) {
        platform_unlink_file(kc);
        return 2;
    }
    vec_push(&c->arena, temps, kc);
    return compile_c_source(c, o, log, maps, inc, kc, path_in(c, dir, "kernels_table.o", 0), temps, objects, NULL);
}

/* The C sources of the loaded std modules (spec 13.4) and pkg manifests/shims.
 * Each object goes to objects; extra_libs receives any manifest linker flags.
 * When skip_std_shims is true, std/ shims are omitted because prebuilt
 * libbhop_rt.a already provides them. */
static int compile_shims(Compiler *c, const Options *o, const char *dir, const char *log, const char *const *maps,
                         const char *inc, CStrs *temps, CStrs *objects, CStrs *extra_libs, Hasher *h,
                         bool skip_std_shims)
{
    Program *p = c->prog;
    CStrs srcs = { 0 };
    ShimJobs jobs = { 0 };
    uint32_t mshim_idx = 0;
    for (uint32_t i = 0; i < o->nmanifest_dirs; i++) {
        const char *mdir = o->manifest_dirs[i];
        bool already = false;
        for (uint32_t m = 0; m < p->modules.len; m++) {
            const Module *mod = p->modules.items[m];
            const char *path = mod->path ? sym_text(&c->names, mod->path) : NULL;
            if (path && strncmp(path, "pkg/", 4) == 0 && mod->dir && strcmp(mod->dir, mdir) == 0) {
                already = true;
                break;
            }
        }
        if (!already) {
            int mr = handle_pkg_manifest(c, o, mdir, dir, &mshim_idx, &jobs, extra_libs, h);
            if (mr == 2)
                return 2;
        }
    }
    for (uint32_t m = 0; m < p->modules.len; m++) {
        const Module *mod = p->modules.items[m];
        const char *path = mod->path ? sym_text(&c->names, mod->path) : NULL;
        if (!path || !mod->dir)
            continue;
        bool is_std = strncmp(path, "std/", 4) == 0;
        bool is_pkg = strncmp(path, "pkg/", 4) == 0;
        if (!is_std && !is_pkg)
            continue;
        if (is_std && skip_std_shims)
            continue;
        if (is_pkg) {
            int mr = handle_pkg_manifest(c, o, mod->dir, dir, &mshim_idx, &jobs, extra_libs, h);
            if (mr == 2)
                return 2;
            if (mr == 1)
                continue;
        }
        PlatformDir *d = platform_dir_open(mod->dir);
        if (!d)
            continue;
        for (const char *entry; (entry = platform_dir_read(d));) {
            size_t n = strlen(entry);
            bool match = is_std ? (n > 2 && strcmp(entry + n - 2, ".c") == 0)
                                : strcmp(entry, "shim.c") == 0;
            if (match) {
                /* The module's name first, so that it leads the order. */
                char src[8400];
                int at = snprintf(src, sizeof src, "%s", path) + 1;
                snprintf(src + at, sizeof src - (size_t)at, "%s/%s", mod->dir, entry);
                char *both = arena_alloc(&c->arena, (size_t)at + strlen(src + at) + 1);
                memcpy(both, src, (size_t)at + strlen(src + at) + 1);
                vec_push(&c->arena, &srcs, both);
            }
        }
        platform_dir_close(d);
    }
    for (uint32_t i = 1; i < srcs.len; i++)
        for (uint32_t j = i; j > 0; j--) {
            char *x = srcs.items[j - 1], *y = srcs.items[j];
            int cmp = strcmp(x, y);
            if (!cmp)
                cmp = strcmp(x + strlen(x) + 1, y + strlen(y) + 1);
            if (cmp <= 0)
                break;
            srcs.items[j] = x;
            srcs.items[j - 1] = y;
        }
    for (uint32_t i = 0; i < srcs.len; i++) {
        ShimJob job = { 0 };
        job.src = srcs.items[i] + strlen(srcs.items[i]) + 1;
        job.obj = path_in(c, dir, "shim%u.o", i);
        vec_push(&c->arena, &jobs, job);
    }
    for (uint32_t i = 0; i < o->ncsrcs; i++) {
        /* Skip explicit C sources already compiled as a std/pkg shim. */
        char explicit_real[DRIVER_PATH_CAP];
        const char *ep = platform_real_path(o->csrcs[i], explicit_real, sizeof explicit_real) ? explicit_real : o->csrcs[i];
        bool dup = false;
        for (uint32_t j = 0; j < srcs.len; j++) {
            const char *src = srcs.items[j] + strlen(srcs.items[j]) + 1;
            char shim_real[DRIVER_PATH_CAP];
            const char *sp = platform_real_path(src, shim_real, sizeof shim_real) ? shim_real : src;
            if (strcmp(ep, sp) == 0) {
                dup = true;
                break;
            }
        }
        if (dup)
            continue;
        ShimJob job = { 0 };
        job.src = o->csrcs[i];
        job.obj = path_in(c, dir, "csrc%u.o", i);
        vec_push(&c->arena, &jobs, job);
    }
    return run_shim_jobs(c, o, dir, log, maps, inc, &jobs, temps, objects, h);
}

static void write_c_header_type(Compiler *c, TypeId t, FILE *f)
{
    switch (t) {
    case TY_VOID: fputs("void", f); return;
    case TY_BOOL: fputs("bool", f); return;
    case TY_I8: fputs("int8_t", f); return;
    case TY_I16: fputs("int16_t", f); return;
    case TY_I32: fputs("int32_t", f); return;
    case TY_I64: fputs("int64_t", f); return;
    case TY_U8: fputs("uint8_t", f); return;
    case TY_U16: fputs("uint16_t", f); return;
    case TY_U32: fputs("uint32_t", f); return;
    case TY_U64: fputs("uint64_t", f); return;
    case TY_USIZE: fputs("size_t", f); return;
    case TY_F32: fputs("float", f); return;
    case TY_F64: fputs("double", f); return;
    default: break;
    }
    TypeKind k = type_kind(c, t);
    if (k == TY_PTR) {
        if (!type_grants_mut(c, t))
            fputs("const ", f);
        write_c_header_type(c, type_elem(c, t), f);
        fputs(" *", f);
        return;
    }
    if (k == TY_STRUCT || k == TY_UNION || k == TY_ENUM) {
        Decl *d = decl_get(c, type_decl(c, t));
        fprintf(f, "%s", sym_text(&c->names, d->name));
        return;
    }
    fputs("void *", f);
}

static bool emit_c_header(Compiler *c, const char *path)
{
    FILE *f = platform_open_write(path);
    if (!f) {
        tool_fail("cannot-write", "cannot write header %s: %s", path, strerror(errno));
        return false;
    }
    char guard[256];
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t gi = 0;
    for (size_t i = 0; base[i] && gi + 2 < sizeof guard; i++) {
        unsigned char ch = (unsigned char)base[i];
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'))
            guard[gi++] = (char)(ch >= 'a' && ch <= 'z' ? ch - 32 : ch);
        else
            guard[gi++] = '_';
    }
    guard[gi] = '\0';
    fprintf(f, "/* Generated by `bhopc --emit-header` (spec 13.5). */\n"
               "#ifndef BHOP_HEADER_%s\n"
               "#define BHOP_HEADER_%s\n\n"
               "#include <stdbool.h>\n"
               "#include <stddef.h>\n"
               "#include <stdint.h>\n\n"
               "#ifdef __cplusplus\n"
               "extern \"C\" {\n"
               "#endif\n\n", guard, guard);

    Program *p = c->prog;
    for (uint32_t i = 1; i < p->decls.len; i++) {
        const Decl *d = &p->decls.items[i];
        if (d->kind != DK_FN || !(d->attrs & DA_EXPORT))
            continue;
        uint32_t sym_id = 0;
        if (!u32map_get(&p->export_names, i, &sym_id))
            continue;
        const char *csym = sym_text(&c->names, sym_id);
        write_c_header_type(c, d->base, f);
        fprintf(f, " %s(", csym);
        if (d->count == 0) {
            fputs("void", f);
        } else {
            for (uint32_t pi = 0; pi < d->count; pi++) {
                const Param *pm = &p->params.items[d->first + pi];
                if (pi > 0)
                    fputs(", ", f);
                write_c_header_type(c, pm->type, f);
                if (pm->name)
                    fprintf(f, " %s", sym_text(&c->names, pm->name));
            }
        }
        fputs(");\n", f);
    }

    fprintf(f, "\n#ifdef __cplusplus\n"
               "}\n"
               "#endif\n\n"
               "#endif /* BHOP_HEADER_%s */\n", guard);
    if (fclose(f) != 0) {
        tool_fail("cannot-write", "cannot write header %s: %s", path, strerror(errno));
        return false;
    }
    return true;
}

static int compile_native(Compiler *c, KirProgram *kp, const Options *o);

/* Keeps `@export` and user `--keep-symbol`/`keep-symbol` symbols alive under
 * `-dead_strip` / `--gc-sections`, and emits whole-archive flags for `lib-whole`. */
static void push_linker_controls(Compiler *c, const Options *o, TargetOs os, CStrs *args)
{
    bool is_macos = os == BHOP_OS_MACOS;
    bool is_windows = os == BHOP_OS_WINDOWS;
    if (is_windows)
        vec_push(&c->arena, args, o->no_dead_strip ? "-Wl,/opt:noref" : "-Wl,/opt:ref");
    else if (!o->no_dead_strip)
        vec_push(&c->arena, args, is_macos ? "-Wl,-dead_strip" : "-Wl,--gc-sections");

    Program *p = c->prog;
    if (p) {
        for (uint32_t i = 1; i < p->decls.len; i++) {
            const Decl *d = &p->decls.items[i];
            if (d->kind != DK_FN || !(d->attrs & DA_EXPORT))
                continue;
            uint32_t sym_id = 0;
            if (!u32map_get(&p->export_names, i, &sym_id))
                continue;
            const char *csym = sym_text(&c->names, sym_id);
            size_t n = strlen(csym) + 16;
            char *flag = arena_alloc(&c->arena, n);
            snprintf(flag, n, is_windows && o->emit_lib == EMIT_SHARED_LIB ? "-Wl,/export:%s" : is_windows ? "-Wl,/include:%s" : is_macos ? "-Wl,-u,_%s" : "-Wl,-u,%s", csym);
            vec_push(&c->arena, args, flag);
        }
    }

    for (uint32_t i = 0; i < o->nkeep_syms; i++) {
        const char *csym = o->keep_syms[i];
        size_t n = strlen(csym) + 16;
        char *flag = arena_alloc(&c->arena, n);
        snprintf(flag, n, is_windows ? "-Wl,/include:%s" : is_macos ? "-Wl,-u,_%s" : "-Wl,-u,%s", csym);
        vec_push(&c->arena, args, flag);
    }

    for (uint32_t i = 0; i < o->nwhole_libs; i++) {
        const char *wl = o->whole_libs[i];
        if (is_macos || is_windows) {
            size_t n = strlen(wl) + 20;
            char *flag = arena_alloc(&c->arena, n);
            snprintf(flag, n, is_windows ? "-Wl,/wholearchive:%s" : "-Wl,-force_load,%s", wl);
            vec_push(&c->arena, args, flag);
        } else {
            vec_push(&c->arena, args, "-Wl,--whole-archive");
            vec_push(&c->arena, args, (char *)wl);
            vec_push(&c->arena, args, "-Wl,--no-whole-archive");
        }
    }
}

static const char *runtime_source(TargetOs os)
{
    return os == BHOP_OS_WINDOWS ? "rt_windows.c" : "bhop_rt.c";
}

static void runtime_link_flags(Compiler *c, TargetOs os, CStrs *args)
{
    if (os == BHOP_OS_WINDOWS) {
        vec_push(&c->arena, args, "-Wl,/timestamp:0");
        vec_push(&c->arena, args, "-Wl,/pdbaltpath:%_PDB%");
        vec_push(&c->arena, args, "-fuse-ld=lld");
        vec_push(&c->arena, args, "--rtlib=compiler-rt");
        char stack_flag[48];
        snprintf(stack_flag, sizeof stack_flag, "-Wl,/stack:%u", (unsigned)BHOP_STACK_MAIN);
        vec_push(&c->arena, args, arena_strndup(&c->arena, stack_flag, strlen(stack_flag)));
    } else {
        vec_push(&c->arena, args, "-lm");
        if (os == BHOP_OS_LINUX)
            vec_push(&c->arena, args, "-latomic");
        vec_push(&c->arena, args, "-pthread");
    }
}

#ifdef _WIN32
/* Both paths use the canonical drive or UNC spelling from platform_real_path.
 * Express project-relative linker arguments from the private link directory. */
static char *project_prefix(Compiler *c, const char *dir, const char *cwd)
{
    const char *project = concat_arg(c, cwd, cwd[strlen(cwd) - 1] == '/' ? "" : "/");
    size_t common = 0;
    for (size_t i = 0; dir[i] && dir[i] == project[i]; i++)
        if (dir[i] == '/')
            common = i + 1;
    /* Relative paths cannot cross a drive or UNC share. */
    const char *share = !strncmp(project, "//", 2) ? strchr(project + 2, '/') : NULL;
    const char *share_end = share ? strchr(share + 1, '/') : NULL;
    if (!common || (share_end && common <= (size_t)(share_end - project)))
        return (char *)project;
    size_t up = 1;
    for (const char *p = dir + common; *p; p++)
        up += *p == '/';
    char *prefix = arena_alloc(&c->arena, 3 * up + strlen(project + common) + 1);
    for (size_t i = 0; i < up; i++)
        memcpy(prefix + 3 * i, "../", 3);
    strcpy(prefix + 3 * up, project + common);
    return prefix;
}
#endif

/* LLD records its cwd, object names and output names in the PDB and
 * derives the executable's CodeView GUID from those bytes. */
static int run_linker(Compiler *c, const Options *o, CStrs *args, const char *dir, const char *log)
{
#ifdef _WIN32
    size_t prefix = strlen(dir);
    char cwd[4096];
    if (!platform_real_path(".", cwd, sizeof cwd))
        return -1;
    const char *project = project_prefix(c, dir, cwd);
    const char *base = platform_last_separator(o->output);
    base = base ? base + 1 : o->output;
    if (base[0] && base[1] == ':')
        base += 2;
    const char *relative_output = concat_arg(c, "../", base);
    const char *whole = "-Wl,/wholearchive:";
    for (uint32_t i = 0; i + 1 < args->len; i++) {
        char *arg = args->items[i];
        if (!strcmp(arg, "-o")) {
            args->items[++i] = (char *)relative_output;
        } else if (!strncmp(arg, dir, prefix) && arg[prefix] == '/') {
            args->items[i] = arg + prefix + 1;
        } else if (!strncmp(arg, "-L", 2) && !platform_path_rooted(arg + 2)) {
            args->items[i] = (char *)concat_arg(c, "-L", concat_arg(c, project, arg + 2));
        } else if (!strncmp(arg, whole, strlen(whole))) {
            const char *lib = arg + strlen(whole);
            if (!platform_path_rooted(lib) && (platform_last_separator(lib) || platform_file_kind(lib) == PLATFORM_FILE))
                args->items[i] = (char *)concat_arg(c, whole, concat_arg(c, project, lib));
        } else if (i && arg[0] != '-' && !platform_path_rooted(arg) && platform_file_kind(arg) == PLATFORM_FILE) {
            /* $CC may be an interpreter plus a project-relative wrapper. */
            args->items[i] = (char *)concat_arg(c, project, arg);
        }
    }
    args->len--;
    vec_push(&c->arena, args, "-Wl,/pdbsourcepath:.");
    vec_push(&c->arena, args, NULL);
    fflush(NULL);
    return platform_windows_run_logged(args->items, log, dir);
#else
    (void)c;
    (void)o;
    (void)dir;
    return run_command(args->items, log);
#endif
}

/* COFF records archive names in the PDB and Darwin records them in its
 * debug map. Link the bundled runtime under the same name in every install. */
static bool stage_runtime_archive(Compiler *c, const char *dir, CStrs *temps, const char **archive)
{
#if defined(_WIN32) || defined(__APPLE__)
    if (*archive) {
        char *path = path_in(c, dir, "libbhop_rt.a", 0);
        FILE *in = platform_open_read(*archive);
        FILE *out = in ? platform_open_write(path) : NULL;
        bool ok = out != NULL;
        char buf[16384];
        size_t n;
        while (ok && (n = fread(buf, 1, sizeof buf, in)) != 0)
            ok = fwrite(buf, 1, n, out) == n;
        if (in) {
            ok = !ferror(in) && ok;
            fclose(in);
        }
        if (out && fclose(out) != 0)
            ok = false;
        if (!ok) {
            tool_fail("cannot-write", "cannot stage runtime archive %s at %s", *archive, path);
            return false;
        }
        vec_push(&c->arena, temps, path);
        *archive = path;
    }
#else
    (void)c;
    (void)dir;
    (void)temps;
    (void)archive;
#endif
    return true;
}

#ifndef _WIN32
static uint32_t cc_jobs(void);
static int run_marked_shards(Compiler *c, const Options *o, const char *dir, char **args, uint32_t nargs,
                             char *const *kcs, char *const *stems, char *const *objs, uint32_t nshards, CStrs *temps);
#endif

static int compile_c(Compiler *c, const KirProgram *kp, const Options *o)
{
    char *runtime = find_runtime(c);
    if (!runtime) {
        tool_fail("cannot-read", "cannot find the runtime (runtime/bhop_rt.h); set BHOPC_RUNTIME");
        return 2;
    }
    char dir[4096];
    if (!platform_build_temp_dir(o->output, dir, sizeof dir)) {
        tool_fail("cannot-write", "cannot create a temporary directory: %s", strerror(errno));
        return 2;
    }
    /* The generated C, with the marks of dbgmap.h. */
    char *cpath = path_in(c, dir, "program.kc", 0), *log = path_in(c, dir, "cc.log", 0);
    const char *maps[4];
    source_prefix_maps(c, dir, runtime, maps);
    char rt_c[4200];
    snprintf(rt_c, sizeof rt_c, "%s/%s", runtime, runtime_source(target_host()->os));
    CStrs temps = { 0 };            /* files to remove on success */
    CStrs objects = { 0 };          /* the C imports' wrappers, compiled */
    CStrs pobjs = { 0 };            /* the program's compiled object(s) */
    vec_push(&c->arena, &temps, log);
    int status = 2;
    cc_kind(c, o, dir, log, &temps);    /* before any cc_command */
    const char *lto_debug_objects = NULL;
    Options configured = *o;
    configure_stack_probes(c, &configured, dir, log, &temps);
    if (!configure_lto(c, &configured, dir, log, &temps))
        goto out;
    o = &configured;
    const CgRecord *rec = cgen_program_record(c, kp);
    if (c->incr && rec)
        incr_note_codegen(c, kp, rec->types.items, rec->types.len);
    if (!rec)
        goto out;
    configured.native_stack &= !rec->c_exports;
    bool unoptimized = rec->long_fn;

    uint32_t nshards = 1;
#ifndef _WIN32
    if (!o->emit_c && !o->lto) {
        uint32_t jobs = cc_jobs();
        if (jobs > 16)
            jobs = 16;
        if (jobs > 1) {
            size_t total_code = 0;
            uint32_t shardable = 0;
            for (uint32_t i = 0; i < rec->pieces.len; i++) {
                const CgPiece *pc = &rec->pieces.items[i];
                if (pc->kind != CK_TYPE && !pc->ext && pc->sec[CG_CODE]) {
                    total_code += strlen(pc->sec[CG_CODE]);
                    if (pc->kind == CK_MAIN || (pc->sec[CG_PROTO] && !strncmp(pc->sec[CG_PROTO], "BHOP_DECL ", 10)))
                        shardable++;
                }
            }
            uint32_t by_size = (uint32_t)(total_code / (512 * 1024));
            if (by_size > 1 && shardable >= 8) {
                nshards = jobs < by_size ? jobs : by_size;
                if (shardable < nshards * 4)
                    nshards = shardable / 4;
                if (nshards < 2)
                    nshards = 1;
            }
        }
    }
#endif

    char inc[4200];
    snprintf(inc, sizeof inc, "-I%s", runtime);
    CStrs pargs = { 0 };
    cc_command(c, o, maps, &pargs);
    /* A function too long to optimize: the optimizers' cost grows faster
     * than the length of one function, and neither gcc nor clang can turn
     * all of it off for one function (DESIGN.md 6). */
    if (unoptimized && !cc_unopt_one(c, o, dir, log, &temps))
        vec_push(&c->arena, &pargs, "-O0");
    vec_push(&c->arena, &pargs, inc);

    if (nshards == 1) {
        vec_push(&c->arena, &temps, cpath);
        FILE *f = platform_open_write(cpath);
        if (!f) {
            tool_fail("cannot-write", "cannot write %s", cpath);
            goto out;
        }
        const CgRecord *one = rec;
        bool wrote = cg_write_tu(c, &one, 1, false, NULL, NULL, NULL, f);
        if (fclose(f) != 0 || !wrote)
            goto out;
        if (o->emit_c)
            write_c(cpath, NULL, 0, o->emit_c, DM_COMMENTS, NULL);
        char *pobj = path_in(c, dir, "program.o", 0);
        if (compile_marked(c, o, dir, log, pargs.items, pargs.len, path_in(c, dir, "program", 0), cpath, NULL, 0, pobj,
                           &temps))
            return 2;                   /* keep the generated C for inspection */
        vec_push(&c->arena, &temps, pobj);
        vec_push(&c->arena, &pobjs, pobj);
    } else {
#ifndef _WIN32
        FILE **outs = arena_alloc(&c->arena, nshards * sizeof *outs);
        char **kcs = arena_alloc(&c->arena, nshards * sizeof *kcs);
        char **stems = arena_alloc(&c->arena, nshards * sizeof *stems);
        char **objs = arena_alloc(&c->arena, nshards * sizeof *objs);
        memset(outs, 0, nshards * sizeof *outs);
        bool open_ok = true;
        for (uint32_t s = 0; s < nshards; s++) {
            kcs[s] = path_in(c, dir, "program_%u.kc", s);
            stems[s] = path_in(c, dir, "program_%u", s);
            objs[s] = path_in(c, dir, "program_%u.o", s);
            vec_push(&c->arena, &temps, kcs[s]);
            vec_push(&c->arena, &temps, objs[s]);
            outs[s] = platform_open_write(kcs[s]);
            if (!outs[s]) {
                tool_fail("cannot-write", "cannot write %s", kcs[s]);
                open_ok = false;
                break;
            }
        }
        bool wrote = open_ok && cg_write_program_shards(c, rec, outs, nshards);
        for (uint32_t s = 0; s < nshards; s++)
            if (outs[s] && fclose(outs[s]) != 0)
                wrote = false;
        if (!wrote)
            goto out;
        if (run_marked_shards(c, o, dir, pargs.items, pargs.len, kcs, stems, objs, nshards, &temps))
            return 2;                   /* keep the generated C for inspection */
        for (uint32_t s = 0; s < nshards; s++)
            vec_push(&c->arena, &pobjs, objs[s]);
#endif
    }
    const char *prebuilt_rt = find_prebuilt_runtime_archive(c, o);
    CStrs extra_libs = { 0 };
    if (compile_shims(c, o, dir, log, maps, inc, &temps, &objects, &extra_libs, NULL,
                      std_uses_prebuilt_shims(c, prebuilt_rt)))
        return 2;
    KernelPlan kplan;
    if (!collect_manifest_kernels(c, o, &kplan))
        return 2;
    if (compile_kernel_table(c, kp, o, &kplan, dir, log, maps, inc, &temps, &objects))
        return 2;

    if (!stage_runtime_archive(c, dir, &temps, &prebuilt_rt))
        return 2;
    const char *rt_input = prebuilt_rt ? prebuilt_rt : rt_c;
    bool need_rt_obj = (o->emit_lib != EMIT_EXE);
#if defined(__APPLE__) || defined(_WIN32)
    need_rt_obj = true;
#endif
    if (!prebuilt_rt && need_rt_obj) {
        char *rt_obj = path_in(c, dir, "runtime.o", 0);
        CStrs rargs = { 0 };
        cc_command(c, o, maps, &rargs);
        vec_push(&c->arena, &rargs, inc);
        if (o->emit_lib != EMIT_EXE)
            vec_push(&c->arena, &rargs, "-DBHOP_RT_NO_MAIN");
        vec_push(&c->arena, &rargs, "-c");
        vec_push(&c->arena, &rargs, rt_c);
        vec_push(&c->arena, &rargs, "-o");
        vec_push(&c->arena, &rargs, rt_obj);
        vec_push(&c->arena, &rargs, NULL);
        int rr = compile_object(c, rargs.items, rt_obj, log);
        if (rr != 0) {
            cc_failed(rr, "on", rt_c, log);
            return 2;
        }
        vec_push(&c->arena, &temps, rt_obj);
        rt_input = rt_obj;
    }

    if (o->emit_header && !emit_c_header(c, o->emit_header))
        return 2;

    if (o->emit_lib == EMIT_STATIC_LIB) {
        platform_unlink_file(o->output);
        CStrs aargs = { 0 };
        vec_push(&c->arena, &aargs, target_host()->os == BHOP_OS_WINDOWS ? "llvm-ar" : "ar");
        vec_push(&c->arena, &aargs, "rcs");
        vec_push(&c->arena, &aargs, (char *)o->output);
        for (uint32_t i = 0; i < pobjs.len; i++)
            vec_push(&c->arena, &aargs, pobjs.items[i]);
        vec_push(&c->arena, &aargs, (char *)rt_input);
        for (uint32_t i = 0; i < objects.len; i++)
            vec_push(&c->arena, &aargs, objects.items[i]);
        vec_push(&c->arena, &aargs, NULL);
        int ar_rc = run_command(aargs.items, log);
        if (ar_rc != 0) {
            cc_failed(ar_rc, "archiving", o->output, log);
            return 2;
        }
        status = 0;
        goto out;
    }

    CStrs args = { 0 };
    cc_command(c, o, maps, &args);
    if (o->emit_lib == EMIT_SHARED_LIB) {
        vec_push(&c->arena, &args, "-shared");
#ifdef __APPLE__
        const char *slash = strrchr(o->output, '/');
        const char *base = slash ? slash + 1 : o->output;
        size_t in_len = strlen(base) + 28;
        char *iname = arena_alloc(&c->arena, in_len);
        snprintf(iname, in_len, "-Wl,-install_name,@rpath/%s", base);
        vec_push(&c->arena, &args, iname);
#endif
    }
    vec_push(&c->arena, &args, inc);
    for (uint32_t i = 0; i < pobjs.len; i++)
        vec_push(&c->arena, &args, pobjs.items[i]);
    vec_push(&c->arena, &args, (char *)rt_input);
    for (uint32_t i = 0; i < objects.len; i++)
        vec_push(&c->arena, &args, objects.items[i]);
    vec_push(&c->arena, &args, "-o");
    vec_push(&c->arena, &args, (char *)o->output);
    /* The libraries after every object and the runtime, so that a linker
     * that drops unused ones (--as-needed) keeps them (test-contract 1). */
    push_all(c, &args, (const char *const *)extra_libs.items, extra_libs.len);
    push_all(c, &args, o->libs, o->nlibs);
    runtime_link_flags(c, target_host()->os, &args);
#ifdef BHOP_LINUX_STACK_TARGET
    if (o->native_stack && o->stack_probes)
        vec_push(&c->arena, &args, "-ldl");
#endif
#ifdef __APPLE__
    if (o->emit_lib == EMIT_EXE)
        vec_push(&c->arena, &args, BHOP_DARWIN_MAIN_STACK_FLAG);
#endif
    push_linker_controls(c, o, target_host()->os, &args);
    if (kernel_plan_needs_device(&kplan)) {
        TargetOs hos = target_host()->os;
        vec_push(&c->arena, &args, hos == BHOP_OS_WINDOWS ? "-Wl,/include:bhop_kernel_table"
                                 : hos == BHOP_OS_MACOS   ? "-Wl,-u,_bhop_kernel_table"
                                                          : "-Wl,-u,bhop_kernel_table");
    }
    link_identity_flags(c, &args);
    if (o->lto_linker)
        vec_push(&c->arena, &args, (char *)o->lto_linker);
    lto_cache_args(c, o, o->lto_cache, &args);
    link_debug_flags(c, dir, &args);
    lto_debug_objects = link_lto_debug_flags(c, o, dir, &args);
    vec_push(&c->arena, &args, NULL);
    incr_note_link(c);
    int r = run_linker(c, o, &args, dir, log);
    if (r != 0) {
        cc_failed(r, "on", cpath, log);
        /* Keep the generated C for inspection. */
        return 2;
    }
    if (o->gcc_lto_symbols) {
        DbgMap m = { 0 };
        FILE *marked = platform_open_read(cpath);
        bool collected = marked && dm_collect_symbols(&m, marked, NULL);
        if (marked)
            fclose(marked);
        if (collected)
            status = restore_lto_symbols(c, o, &m, dir, log, &temps);
        else
            tool_fail("cannot-read", "cannot collect LTO symbols from %s", cpath);
        dm_free(&m);
        if (status)
            goto out;
    }
    status = finish_debug(o, dir, log);
out:
    remove_lto_objects(c, lto_debug_objects);
    for (uint32_t i = 0; i < temps.len; i++)
        platform_unlink_file(temps.items[i]);
    platform_remove_entry(dir);
    return status;
}

/* ---- Building with the cache (DESIGN.md 9.9) ----------------------------------- */

/* Adds a file's bytes to h; false if it cannot be read. */
static bool hash_file(Hasher *h, const char *path)
{
    FILE *f = platform_open_read(path);
    if (!f)
        return false;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0)
        hasher_bytes(h, buf, n);
    bool ok = !ferror(f);
    fclose(f);
    return ok;
}

/* Adds a command to h, without its -ffile-prefix-map options, which name
 * directories of this run and change nothing in what it writes. */
static void hash_command(Hasher *h, char *const *args)
{
    for (uint32_t i = 0; args[i]; i++) {
        if (!strncmp(args[i], "-ffile-prefix-map=", 18))
            continue;
        hasher_str(h, args[i], strlen(args[i]));
    }
}

static const char *hex_name(Compiler *c, Hash h, const char *suffix)
{
    char buf[64];
    snprintf(buf, sizeof buf, "%016llx%016llx%s", (unsigned long long)h.hi, (unsigned long long)h.lo, suffix);
    return arena_strndup(&c->arena, buf, strlen(buf));
}

/* An object of a cached build that is not in the cache: compiled from
 * `text` (compile_marked) or from the file `src`, args[0..nargs) being
 * the C compiler's command with five free slots after it. Compiled in a
 * worker process with its own log and standard error (`err`). */
typedef struct CcJob {
    char **args;
    uint32_t nargs;
    Hash key;
    const char *src, *module, *text, *stem;
    size_t len;
    const char *obj, *log, *err;
    int status;
#ifndef _WIN32
    pid_t pid;
#endif
} CcJob;
typedef Vec(CcJob) CcJobs;

/* Puts the object of key `key` at *obj_out from the object cache, else
 * adds the job that compiles it to `jobs`. The C file
 * is named after the key, so its contents are stable across runs. 2 when
 * the object is known by its text's hash alone and gone: the next attempt
 * makes its text (incr.h). */
static int lookup_cached(Compiler *c, const char *dir, char **args, uint32_t nargs, Hash key, const char *src,
                         const char *module, const char *text, size_t len, CStrs *temps, CcJobs *jobs,
                         const char **obj_out)
{
    char *obj = path_in(c, dir, hex_name(c, key, ".o"), 0);
    *obj_out = obj;
    vec_push(&c->arena, temps, obj);
    if (incr_file_get(c, "obj", key, obj))
        return 0;
    if (!src && !text) {
        incr_restart_text(c);
        return 2;
    }
    uint32_t n = jobs->len;
    CcJob j = { args, nargs, key, src, module, text, NULL, len, obj, path_in(c, dir, "cc%u.log", n),
                path_in(c, dir, "cc%u.err", n), .status = 0 };
    vec_push(&c->arena, temps, (char *)j.log);
    vec_push(&c->arena, temps, (char *)j.err);
    if (text) {
        /* compile_marked's files, which it names in a worker. */
        static const char *const ext[] = { ".c", ".s", ".k.s" };
        for (int k = 0; k < 3; k++)
            vec_push(&c->arena, temps, path_in(c, dir, hex_name(c, key, ext[k]), 0));
    }
    vec_push(&c->arena, jobs, j);
    return 0;
}

/* Compiles job j; a worker's whole work, so its temporary files are
 * named by lookup_cached and its failure written to its err file. */
static int compile_job(Compiler *c, const Options *o, const char *dir, const CcJob *j)
{
    CStrs temps = { 0 };
    if (j->text)
        return compile_marked(c, o, dir, j->log, j->args, j->nargs, path_in(c, dir, hex_name(c, j->key, ""), 0),
                              NULL, j->text, j->len, j->obj, &temps);
    if (j->stem)
        return compile_marked(c, o, dir, j->log, j->args, j->nargs, j->stem, j->src, NULL, 0, j->obj, &temps);
    char **args = j->args;
    args[j->nargs] = "-c";
    args[j->nargs + 1] = (char *)j->src;
    args[j->nargs + 2] = "-o";
    args[j->nargs + 3] = (char *)j->obj;
    args[j->nargs + 4] = NULL;
    int r = compile_object(c, args, j->obj, j->log);
    if (r != 0) {
        cc_failed(r, "on", j->src, j->log);
        return 2;
    }
    return 0;
}

/* How many compiles a cached build runs at once: $BHOPC_JOBS, else the
 * processors online. */
#ifndef _WIN32
static uint32_t cc_jobs(void)
{
    const char *env = getenv("BHOPC_JOBS");
    long n = env && *env ? strtol(env, NULL, 10) : sysconf(_SC_NPROCESSORS_ONLN);
    return n < 1 ? 1 : n > 256 ? 256 : (uint32_t)n;
}

#endif

/* Compiles the jobs, cc_jobs() at a time in worker processes, then, in
 * the jobs' order, stores each object in the cache, or reports the first
 * failure as its worker wrote it. Every object is the same whichever
 * order the workers finish in. */
static int run_jobs(Compiler *c, const Options *o, const char *dir, CcJobs *jobs)
{
#ifdef _WIN32
    /* compile_job uses the compiler arena. Run it on the owning thread
     * on hosts without fork's private copy of that state. */
    for (uint32_t i = 0; i < jobs->len; i++) {
        CcJob *job = &jobs->items[i];
        if (compile_job(c, o, dir, job) != 0)
            return 2;
    }
#else
    uint32_t max = cc_jobs(), next = 0, running = 0;
    uint32_t *slot = arena_alloc(&c->arena, max * sizeof *slot);     /* the running jobs */
    while (next < jobs->len || running) {
        if (next < jobs->len && running < max) {
            CcJob *j = &jobs->items[next];
            fflush(NULL);
            j->pid = fork();
            if (j->pid == 0) {
                int fd = open(j->err, O_WRONLY | O_CREAT | O_TRUNC, 0600);
                if (fd >= 0) {
                    dup2(fd, 2);
                    close(fd);
                }
                int r = compile_job(c, o, dir, j);
                fflush(NULL);
                _exit(r);
            }
            if (j->pid > 0) {
                slot[running++] = next++;
                continue;
            }
            /* No worker: try again after one finishes. */
            if (!running)
                fatal("cannot start the C compiler: %s", strerror(errno));
        }
        int st;
        pid_t pid = waitpid(-1, &st, 0);
        if (pid < 0) {
            if (errno == EINTR)
                continue;
            fatal("waiting for the C compiler: %s", strerror(errno));
        }
        for (uint32_t k = 0; k < running; k++) {
            CcJob *j = &jobs->items[slot[k]];
            if (j->pid == pid) {
                j->status = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
                slot[k] = slot[--running];
                break;
            }
        }
    }
#endif
    for (uint32_t i = 0; i < jobs->len; i++) {
        CcJob *j = &jobs->items[i];
        if (j->status == 0) {
            if (!hash_zero(j->key))
                incr_file_put(c, "obj", j->key, j->obj);
            if (j->text && j->module)
                incr_note_compile(c, j->module);
            continue;
        }
        bool said = false;
        FILE *f = platform_open_read(j->err);
        if (f) {
            char buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
                fwrite(buf, 1, n, stderr);
                said = true;
            }
            fclose(f);
        }
        if (said)
            tool_failures++;    /* the worker's */
        else
            cc_failed(j->status, "on", j->src ? j->src : j->obj, j->log);
        return 2;
    }
    return 0;
}

#ifndef _WIN32
static int run_marked_shards(Compiler *c, const Options *o, const char *dir, char **args, uint32_t nargs,
                             char *const *kcs, char *const *stems, char *const *objs, uint32_t nshards, CStrs *temps)
{
    CcJobs jobs = { 0 };
    static const char *const ext[] = { ".c", ".s", ".k.s" };
    for (uint32_t s = 0; s < nshards; s++) {
        CcJob j = { args, nargs, (Hash){ 0, 0 }, kcs[s], NULL, NULL, stems[s], 0, objs[s],
                    path_in(c, dir, "shard%u.log", s), path_in(c, dir, "shard%u.err", s), .status = 0 };
        vec_push(&c->arena, temps, (char *)j.log);
        vec_push(&c->arena, temps, (char *)j.err);
        for (int k = 0; k < 3; k++)
            vec_push(&c->arena, temps, (char *)concat_arg(c, stems[s], ext[k]));
        vec_push(&c->arena, &jobs, j);
    }
    return run_jobs(c, o, dir, &jobs);
}
#endif

/* Partial links. The linker's memory grows with the number of objects
 * it reads, so a program of many modules is linked from groups of
 * objects, each linked once into one relocatable object (`cc -r`) and
 * cached by its members' keys, and the groups grouped again until few
 * are left (DESIGN.md 9.9). A group ends before an object whose key is
 * 0 modulo LINK_GROUP, or at 2 * LINK_GROUP members, so that an edit
 * changes the groups next to its object only: a rebuild relinks
 * O(log n) groups, of O(1) objects each. objs[0..*n) and keys are
 * replaced by the groups'. */
#define LINK_GROUP 32
static int link_groups(Compiler *c, const char *dir, const char *log, char **objs, Hash *keys, uint32_t *n,
                       CStrs *temps)
{
    CStrs base = {0};
    cc_words(c, &base);
    vec_push(&c->arena, &base, "-r");
    vec_push(&c->arena, &base, "-nostdlib");
#ifdef __APPLE__
    /* The generated modules' private_extern definitions must stay
     * externally referenceable by the other partial-link groups. */
    vec_push(&c->arena, &base, "-Wl,-keep_private_externs");
#endif
    vec_push(&c->arena, &base, NULL);
    Hasher bh;
    hasher_init(&bh, 0x4752);
    hash_command(&bh, base.items);
    Hash base_hash = hasher_done(&bh);
    base.len--;
    while (*n > 2 * LINK_GROUP) {
        uint32_t out = 0;
        for (uint32_t i = 0; i < *n;) {
            uint32_t j = i + 1;
            while (j < *n && j - i < 2 * LINK_GROUP && keys[j].lo % LINK_GROUP != 0)
                j++;
            Hasher h;
            hasher_init(&h, 0x4753);
            hasher_hash(&h, base_hash);
            for (uint32_t k = i; k < j; k++)
                hasher_hash(&h, keys[k]);
            Hash key = hasher_done(&h);
            char *obj = path_in(c, dir, hex_name(c, key, ".o"), 0);
            vec_push(&c->arena, temps, obj);
            if (!incr_file_get(c, "obj", key, obj)) {
                CStrs args = { 0 };
                for (uint32_t k = 0; k < base.len; k++)
                    vec_push(&c->arena, &args, base.items[k]);
                link_debug_flags(c, dir, &args);
                for (uint32_t k = i; k < j; k++)
                    vec_push(&c->arena, &args, objs[k]);
                vec_push(&c->arena, &args, "-o");
                vec_push(&c->arena, &args, obj);
                vec_push(&c->arena, &args, NULL);
                int r = run_command(args.items, log);
                if (r != 0) {
                    cc_failed(r, "linking", obj, log);
                    return 2;
                }
                incr_file_put(c, "obj", key, obj);
            }
            objs[out] = obj;
            keys[out] = key;
            out++;
            i = j;
        }
        *n = out;
    }
    return 0;
}

/* A build with --cache: each module's translation unit is compiled on its
 * own through the object cache, the runtime too, and the program linked
 * only when no executable was linked from the same objects. */
static int build_cached(Compiler *c, const Options *o, const IncrTu *tus, uint32_t ntus)
{
    char *runtime = find_runtime(c);
    if (!runtime) {
        tool_fail("cannot-read", "cannot find the runtime (runtime/bhop_rt.h); set BHOPC_RUNTIME");
        return 2;
    }
    char dir[4096];
    if (!platform_build_temp_dir(o->output, dir, sizeof dir)) {
        tool_fail("cannot-write", "cannot create a temporary directory: %s", strerror(errno));
        return 2;
    }
    char *log = path_in(c, dir, "cc.log", 0);
    const char *maps[4];
    source_prefix_maps(c, dir, runtime, maps);
    CStrs temps = { 0 };
    vec_push(&c->arena, &temps, log);
    int status = 2;
    DbgMap lto_symbols = { 0 };
    cc_kind(c, o, dir, log, &temps);    /* before any cc_command */
    const char *lto_debug_objects = NULL;
    Options configured = *o;
    configure_stack_probes(c, &configured, dir, log, &temps);
    if (!configure_lto(c, &configured, dir, log, &temps))
        goto out;
    o = &configured;
    /* The runtime's sources, which every object includes. */
    Hasher rh;
    hasher_init(&rh, 0x52);
    static const char *const rt_files[] = {
#ifdef _WIN32
        "rt_windows.c", "rt_windows_tasks.c", "rt_windows_io.c", "rt_windows_process.c", "bhop_win_argv.h",
#else
        "bhop_rt.c", "rt_sched.c", "rt_io.c", "rt_chan.c", "rt_str.c", "bhop_case.h", "bhop_stack.h",
#endif
        "rt_format.c", "rt_string_owner.c",
        "rt_scalar.c", "rt_native_ops.c", "rt_native_wide.c", "rt_object_state.h", "rt_refs.c", "rt_native_locals.c", "rt_object_walk.c", "rt_views.c", "rt_frame.c", "rt_boxes.c", "rt_io_kind.c", "rt_spsc.c", "rt_error_report.c", "rt_error_value.c",
        "bhop_rt.h", "bhop_spec.h",
    };
    for (size_t i = 0; i < sizeof rt_files / sizeof rt_files[0]; i++) {
        char p[4200];
        snprintf(p, sizeof p, "%s/%s", runtime, rt_files[i]);
        hasher_str(&rh, rt_files[i], strlen(rt_files[i]));
        if (!hash_file(&rh, p)) {
            tool_fail_at("cannot-read", p, 0, 0, 0, 0, "cannot read %s", p);
            goto out;
        }
    }
    Hash rt_hash = hasher_done(&rh);
    char inc[4200];
    snprintf(inc, sizeof inc, "-I%s", runtime);
    Hasher lh;
    hasher_init(&lh, 0x4C);
    CStrs objs = { 0 };
    Hash *keys = arena_alloc(&c->arena, (ntus + 1) * sizeof *keys);
    bool any_long = false, unopt_one = false;
    for (uint32_t i = 0; i < ntus; i++)
        any_long |= tus[i].long_fn;
    if (any_long)
        unopt_one = cc_unopt_one(c, o, dir, log, &temps);
    /* Every object from the cache, or compiled by run_jobs. */
    CcJobs jobs = { 0 };
    for (uint32_t i = 0; i <= ntus; i++) {
        /* The runtime last. */
        bool rt = i == ntus;
        const char *obj;
        CStrs args = { 0 };
        cc_command(c, o, maps, &args);
        if (!rt && tus[i].long_fn && !unopt_one)
            vec_push(&c->arena, &args, "-O0");
        /* The runtime's directory is in the key by its contents
         * (rt_hash), not its path. */
        uint32_t rt_inc = args.len;
        vec_push(&c->arena, &args, "-Iruntime");
        uint32_t nargs = args.len;
        for (int k = 0; k < 5; k++)
            vec_push(&c->arena, &args, NULL);
        Hasher h;
        /* Generated objects include the assembly symbol rewriter's output. */
        hasher_init(&h, rt ? 0x5254 : 0x4F43);
        hasher_hash(&h, rt_hash);
        hash_command(&h, args.items);
        if (!rt)
            hasher_hash(&h, tus[i].text_hash);
        keys[i] = hasher_done(&h);
        args.items[rt_inc] = inc;
        char *rt_c = rt ? path_in(c, runtime, runtime_source(target_host()->os), 0) : NULL;
        int r = lookup_cached(c, dir, args.items, nargs, keys[i], rt_c, rt ? NULL : tus[i].module,
                              rt ? NULL : tus[i].text, rt ? 0 : tus[i].len, &temps, &jobs, &obj);
        if (r && incr_restarting(c))
            goto out;
        if (r)
            return r;
        vec_push(&c->arena, &objs, (char *)obj);
    }
    if (run_jobs(c, o, dir, &jobs))
        return 2;               /* keep the files for inspection */
    for (uint32_t i = 0; i <= ntus; i++)
        hasher_hash(&lh, keys[i]);
    CStrs shims = { 0 };
    CStrs extra_libs = { 0 };
    if (compile_shims(c, o, dir, log, maps, inc, &temps, &shims, &extra_libs, &lh, false))
        return 2;
    CStrs args = { 0 };
    cc_command(c, o, maps, &args);
#ifdef __APPLE__
    vec_push(&c->arena, &args, BHOP_DARWIN_MAIN_STACK_FLAG);
#endif
    push_linker_controls(c, o, target_host()->os, &args);
    link_identity_flags(c, &args);
    if (o->lto_linker)
        vec_push(&c->arena, &args, (char *)o->lto_linker);
    /* The objects are in the key by their keys, not their temporary
     * paths. */
    vec_push(&c->arena, &args, NULL);
    hash_command(&lh, args.items);
    bool group_objects = !o->lto && target_host()->obj_fmt != TARGET_OBJ_COFF;
    hasher_u32(&lh, group_objects ? LINK_GROUP : 0);
    hasher_u32(&lh, o->lto);
    args.len--;
#ifdef _WIN32
    const char *separator = platform_last_separator(o->output);
    const char *base = separator ? separator + 1 : o->output;
    hasher_str(&lh, base, strlen(base));
#endif
    Hash link_key = hasher_done(&lh);
    /* The libraries of -l are not in the key (their files are found by
     * the linker), nor the headers a C source includes, so a program that
     * names either is always linked. */
    bool keyed = !o->nlibs && !o->ncsrcs;
    if (keyed && incr_link_get(c, link_key)) {
        status = 0;
        goto out;
    }
    if (o->gcc_lto_symbols && !collect_cached_lto_symbols(c, &lto_symbols, tus, ntus, dir, &temps))
        goto out;
    incr_note_link(c);
    /* The runtime stays last, outside the groups. */
    uint32_t nobj = objs.len - 1;
    /* Give LTO every module's bitcode at the final link. */
    if (group_objects) {
        int gr = link_groups(c, dir, log, objs.items, keys, &nobj, &temps);
        if (gr)
            return gr;
    }
    lto_cache_args(c, o, o->lto_cache, &args);
    for (uint32_t i = 0; i < nobj; i++)
        vec_push(&c->arena, &args, objs.items[i]);
    for (uint32_t i = 0; i < shims.len; i++)
        vec_push(&c->arena, &args, shims.items[i]);
    vec_push(&c->arena, &args, objs.items[objs.len - 1]);
    push_all(c, &args, (const char *const *)extra_libs.items, extra_libs.len);
    push_all(c, &args, o->libs, o->nlibs);
    runtime_link_flags(c, target_host()->os, &args);
#ifdef BHOP_LINUX_STACK_TARGET
    if (o->native_stack && o->stack_probes)
        vec_push(&c->arena, &args, "-ldl");
#endif
    link_debug_flags(c, dir, &args);
    lto_debug_objects = link_lto_debug_flags(c, o, dir, &args);
    vec_push(&c->arena, &args, NULL);
    args.items[args.len - 1] = "-o";
    vec_push(&c->arena, &args, (char *)o->output);
    vec_push(&c->arena, &args, NULL);
    int r = run_linker(c, o, &args, dir, log);
    if (r != 0) {
        cc_failed(r, "linking", o->output, log);
        return 2;
    }
    if (o->gcc_lto_symbols && restore_lto_symbols(c, o, &lto_symbols, dir, log, &temps))
        goto out;
    status = finish_debug(o, dir, log);
    if (status != 0)
        goto out;
    if (keyed)
        incr_link_put(c, link_key);
out:
    dm_free(&lto_symbols);
    remove_lto_objects(c, lto_debug_objects);
    for (uint32_t i = 0; i < temps.len; i++)
        platform_unlink_file(temps.items[i]);
    platform_remove_entry(dir);
    return status;
}

/* ---- The pipeline ---------------------------------------------------------------- */

static int finish(Compiler *c, int status)
{
    incr_print_diags(c);
    /* Errors found beside a construct the compiler cannot handle yet may
     * be its consequences: the verdict is an internal limitation. */
    if (c->unimplemented && status != 2)
        return 2;
    if (c->error_count)
        return 1;
    return status;
}

static int run(Compiler *c, const Options *o)
{
    /* The same command on the same files as an earlier run: its result
     * (DESIGN.md 9.4). */
    if (c->incr) {
        int memo = incr_run_memo(c);
        if (memo >= 0)
            return memo;
        /* Which modules this run need not check (DESIGN.md 9.7). */
        if (!o->stop_after_parse)
            incr_discover(c, o->path, o->build);
    }
    if (!program_load(c, o->path, o->build, !o->stop_after_parse, o->dump_ast))
        return finish(c, 2);
    if (o->stop_after_parse || c->error_count)
        return finish(c, 0);
    if (o->warn_fmt) {
        Program *p = c->prog;
        for (uint32_t m = 0; m < p->modules.len; m++) {
            const Module *mod = p->modules.items[m];
            const char *mp = mod->path ? sym_text(&c->names, mod->path) : NULL;
            if (mp && (strncmp(mp, "std/", 4) == 0 || strncmp(mp, "pkg/", 4) == 0))
                continue;
            if (mp && c->ndep_roots > 0) {
                bool is_dep = false;
                for (uint32_t d = 0; d < c->ndep_roots; d++) {
                    const char *al = c->dep_roots[d].alias;
                    size_t alen = strlen(al);
                    if (c->lib_root && strcmp(c->dep_roots[d].dir, c->lib_root) == 0)
                        continue;
                    if (strcmp(mp, al) == 0 || (strncmp(mp, al, alen) == 0 && mp[alen] == '/')) {
                        is_dep = true;
                        break;
                    }
                }
                if (is_dep)
                    continue;
            }
            for (uint32_t fi = 0; fi < mod->files.len; fi++)
                fmt_check_file_warning(c, mod->files.items[fi]);
        }
    }
    if (c->incr) {
        int memo = incr_token_memo(c);
        if (memo >= 0)
            return memo;
    }

    c->building = o->build;
    c->discard_kir = !o->build && !c->incr && !o->dump_kir;
    program_collect(c);
    program_resolve(c);
    program_decorate(c);
    if (c->incr)
        incr_note_interfaces(c);
    /* Bodies are checked after errors in signatures too, so that one run
     * reports the errors of both: anything of type TY_ERROR checks
     * silently. */
    CheckResult *checked = check_program(c);
    diag_settle_held(c);
    if (incr_restarting(c) || incr_errors_restart(c))
        return 0;
    if (c->error_count) {
        /* The build cache keeps the KIR of the clean units (incr.h). */
        if (c->incr)
            incr_kir_quiet(c, checked);
        else
            lower_clean_bodies(c, checked);
        return finish(c, 1);
    }
    /* Lowering also runs the analyses defined on control flow (definite
     * assignment, missing returns), so `check` lowers too. */
    KirProgram *kp = c->unimplemented ? NULL : lower_program(c, checked);
    diag_settle_held_late(c);
    if (kp && o->dump_kir)
        for (uint32_t i = 0; i < kp->bodies.len; i++)
            kir_dump(c, kp->bodies.items[i], stdout);
    if (incr_errors_restart(c))
        return 0;
    if (c->incr && kp && (!o->build || c->error_count))
        incr_kir_store(c, kp);
    if (c->error_count)
        return finish(c, 1);
    if (c->unimplemented) {
        /* Claiming success for a program the compiler did not fully check
         * would be a lie (test contract 1: an internal limitation). */
        incr_print_diags(c);
        /* Each construct was reported at its place; the plain form also
         * counts them, and a run that reported none says so. */
        if (!tool_json)
            fprintf(stderr, "bhopc: %u construct%s not implemented yet\n", c->unimplemented,
                    c->unimplemented == 1 ? " is" : "s are");
        else if (!tool_failures)
            tool_fail("not-implemented", "%u construct%s not implemented yet", c->unimplemented,
                      c->unimplemented == 1 ? " is" : "s are");
        return 2;
    }
    if (!o->build) {
        if (c->dump)
            type_dump_write(c, stdout);
        return finish(c, 0);
    }
    incr_print_diags(c);
#if (defined(__APPLE__) && defined(__aarch64__)) || defined(BHOP_LINUX_STACK_TARGET)
    Options native = *o;
    /* C entry points are accounted for by the final code records, even
     * when the incremental frontend does not reload their declarations. */
    native.native_stack = !o->sanitize && !o->emit_c && !o->ncsrcs && !o->nlibs;
    o = &native;
#endif
    /* With the cache, the code comes from records per unit (incr.h). */
    KernelPlan top_kplan;
    if (!collect_manifest_kernels(c, o, &top_kplan))
        return 2;
    if (o->cache_dir && !o->emit_c && !o->native_backend && !kernel_plan_needs_device(&top_kplan)) {
        IncrTu *tus = NULL;
        uint32_t ntus = 0;
        bool c_exports = false;
        int got = incr_code(c, kp, checked, &tus, &ntus, &c_exports);
        if (incr_restarting(c))
            return 0;
        if (got < 0)
            return 2;
        if (got > 0) {
            Options cached = *o;
            cached.native_stack &= !c_exports;
            int status = build_cached(c, &cached, tus, ntus);
            for (uint32_t i = 0; i < ntus; i++)
                free(tus[i].text);
            if (incr_restarting(c))
                return 0;
            return status == 0 && c->unimplemented ? 2 : status;
        }
    }
    if (o->native_backend) {
        int status = compile_native(c, kp, o);
        if (status == 0 && c->unimplemented)
            status = 2;
        return status;
    }
    int status = compile_c(c, kp, o);
    if (status == 0 && c->unimplemented)
        status = 2;
    return status;
}

static int compile_native(Compiler *c, KirProgram *kp, const Options *o)
{
    const TargetSpec *tgt = o->target ? o->target : target_host();
    const ObjWriter *writer = native_obj_writer(tgt->obj_fmt);
    if (!writer) {
        tool_fail("native-backend", "no object file writer for target '%s'", tgt->name);
        return 2;
    }
    const ArchBackend *arch = native_arch_backend(tgt);
    if (!arch) {
        tool_fail("native-backend", "no native code emitter for target architecture '%s'",
                  target_arch_name(tgt->arch));
        return 2;
    }

    /* Emit device kernels (PTX/MSL/ANE) before kir_opt_program mutates KIR
     * bodies for host native lowering. */
    char dir[4096] = { 0 };
    char *kernel_c = NULL;
    char *runtime = NULL;
    const char *rt_input = NULL;
    if (!o->emit_obj && target_is_host(tgt)) {
        runtime = find_runtime(c);
        if (tgt->os != BHOP_OS_WINDOWS)
            rt_input = find_prebuilt_runtime_archive(c, o);
        if (!runtime && !rt_input) {
            tool_fail("cannot-read", "native backend requires prebuilt libbhop_rt.a or runtime sources");
            return 2;
        }
        if (runtime) {
            KernelPlan kplan;
            if (!collect_manifest_kernels(c, o, &kplan))
                return 2;
            if (kernel_plan_needs_device(&kplan)) {
                if (!platform_build_temp_dir(o->output, dir, sizeof dir)) {
                    tool_fail("cannot-write", "cannot create temporary directory: %s", strerror(errno));
                    return 2;
                }
                kernel_c = path_in(c, dir, "kernels_table.c", 0);
                FILE *kf = platform_open_write(kernel_c);
                if (!kf) {
                    tool_fail("cannot-write", "cannot write kernel table %s", kernel_c);
                    platform_remove_entry(dir);
                    return 2;
                }
                bool ok = kernel_emit_table_c(c, kp, &kplan, kf);
                fclose(kf);
                if (!ok) {
                    platform_unlink_file(kernel_c);
                    platform_remove_entry(dir);
                    return 2;
                }
            }
        }
    }

    kir_opt_program(c, kp);

    LirProgram *lp = lir_lower_program(c, kp, tgt);
    if (!lp) {
        if (kernel_c) { platform_unlink_file(kernel_c); platform_remove_entry(dir); }
        tool_fail("native-backend", "failed to lower program to LIR");
        return 2;
    }
    if (o->dump_lir)
        lir_dump(lp, stdout);

    LirOptStats lir_stats = { 0 };
    if (o->opt > 0)
        lir_opt_program(&c->arena, lp, &lir_stats);
    if (tgt->arch == TARGET_ARCH_X86_64 && o->opt == 3)
        x86_64_vectorize_scans(&c->arena, lp);
    if (o->dump_lir_opt)
        lir_dump(lp, stdout);
    if (o->lir_stats)
        lir_opt_stats_dump(&lir_stats, stderr);

    NativeObj obj = { 0 };
    if (!arch->emit_program(c, tgt, lp, &obj)) {
        if (kernel_c) { platform_unlink_file(kernel_c); platform_remove_entry(dir); }
        tool_fail("native-backend", "failed to emit %s machine code", arch->name);
        return 2;
    }
    native_apply_debug_syms(lp, &obj);

    if (o->emit_obj) {
        if (!writer->write_obj(tgt, &obj, o->emit_obj)) {
            tool_fail("cannot-write", "cannot write %s object %s", writer->name, o->emit_obj);
            return 2;
        }
        return 0;
    }

    if (!target_is_host(tgt)) {
        tool_fail("native-backend",
                  "cannot link non-host target '%s' directly; pass --emit-obj <file.o> and link with a target toolchain",
                  tgt->name);
        return 2;
    }

    if (!dir[0]) {
        if (!platform_build_temp_dir(o->output, dir, sizeof dir)) {
            tool_fail("cannot-write", "cannot create temporary directory: %s", strerror(errno));
            return 2;
        }
    }
    char *obj_path = path_in(c, dir, "program.o", 0);
    char *log = path_in(c, dir, "ld.log", 0);
    if (!writer->write_obj(tgt, &obj, obj_path)) {
        tool_fail("cannot-write", "cannot write %s object %s", writer->name, obj_path);
        return 2;
    }

    CStrs temps = { 0 };
    CStrs objects = { 0 };
    CStrs extra_libs = { 0 };
    vec_push(&c->arena, &temps, obj_path);
    vec_push(&c->arena, &temps, log);
    if (kernel_c)
        vec_push(&c->arena, &temps, kernel_c);

    if (!stage_runtime_archive(c, dir, &temps, &rt_input))
        return 2;
    if (runtime) {
        char inc[4200];
        snprintf(inc, sizeof inc, "-I%s", runtime);
        const char *maps[4];
        source_prefix_maps(c, dir, runtime, maps);
        if (!rt_input) {
            char *rt_c = path_in(c, runtime, runtime_source(tgt->os), 0);
            char *rt_o = path_in(c, dir, "runtime.o", 0);
            if (o->emit_lib != EMIT_EXE) {
                CStrs rflags = { 0 };
                vec_push(&c->arena, &rflags, "-DBHOP_RT_NO_MAIN");
                if (compile_c_source_flags(c, o, log, maps, inc, rt_c, &rflags, rt_o, &temps, &objects, NULL))
                    return 2;
            } else {
                if (compile_c_source(c, o, log, maps, inc, rt_c, rt_o, &temps, &objects, NULL))
                    return 2;
            }
        }
        if (compile_shims(c, o, dir, log, maps, inc, &temps, &objects, &extra_libs, NULL,
                          std_uses_prebuilt_shims(c, rt_input)))
            return 2;
        if (kernel_c) {
            if (compile_c_source(c, o, log, maps, inc, kernel_c, path_in(c, dir, "kernels_table.o", 0),
                                 &temps, &objects, NULL))
                return 2;
        }
    }

    if (o->emit_header && !emit_c_header(c, o->emit_header))
        return 2;

    if (o->emit_lib == EMIT_STATIC_LIB) {
        platform_unlink_file(o->output);
        CStrs aargs = { 0 };
        vec_push(&c->arena, &aargs, target_host()->os == BHOP_OS_WINDOWS ? "llvm-ar" : "ar");
        vec_push(&c->arena, &aargs, "rcs");
        vec_push(&c->arena, &aargs, (char *)o->output);
        vec_push(&c->arena, &aargs, obj_path);
        for (uint32_t i = 0; i < objects.len; i++)
            vec_push(&c->arena, &aargs, objects.items[i]);
        vec_push(&c->arena, &aargs, NULL);
        int ar_rc = run_command(aargs.items, log);
        if (ar_rc != 0) {
            cc_failed(ar_rc, "archiving native static library", o->output, log);
            return 2;
        }
        for (uint32_t i = 0; i < temps.len; i++)
            platform_unlink_file(temps.items[i]);
        platform_remove_entry(dir);
        return 0;
    }

    CStrs args = { 0 };
    cc_words(c, &args);
    if (tgt->os == BHOP_OS_WINDOWS)
        vec_push(&c->arena, &args, "-Wl,/debug");
    if (o->emit_lib == EMIT_SHARED_LIB) {
        vec_push(&c->arena, &args, "-shared");
#ifdef __APPLE__
        const char *slash = strrchr(o->output, '/');
        const char *base = slash ? slash + 1 : o->output;
        size_t in_len = strlen(base) + 28;
        char *iname = arena_alloc(&c->arena, in_len);
        snprintf(iname, in_len, "-Wl,-install_name,@rpath/%s", base);
        vec_push(&c->arena, &args, iname);
#endif
    }
    if (o->sanitize)
        vec_push(&c->arena, &args, o->sanitize == 2 ? "-fsanitize=undefined,thread" : "-fsanitize=undefined,address");
    vec_push(&c->arena, &args, obj_path);
    for (uint32_t i = 0; i < objects.len; i++)
        vec_push(&c->arena, &args, objects.items[i]);
    if (rt_input)
        vec_push(&c->arena, &args, (char *)rt_input);
    vec_push(&c->arena, &args, "-o");
    vec_push(&c->arena, &args, (char *)o->output);
    push_all(c, &args, o->libs, o->nlibs);
    for (uint32_t i = 0; i < extra_libs.len; i++)
        vec_push(&c->arena, &args, extra_libs.items[i]);
    runtime_link_flags(c, tgt->os, &args);
#ifdef __APPLE__
    if (tgt->os == BHOP_OS_MACOS && o->emit_lib == EMIT_EXE)
        vec_push(&c->arena, &args, BHOP_DARWIN_MAIN_STACK_FLAG);
#endif
    push_linker_controls(c, o, tgt->os, &args);
    if (kernel_c) {
        vec_push(&c->arena, &args, tgt->os == BHOP_OS_WINDOWS ? "-Wl,/include:bhop_kernel_table"
                                 : tgt->os == BHOP_OS_MACOS   ? "-Wl,-u,_bhop_kernel_table"
                                                              : "-Wl,-u,bhop_kernel_table");
    }
    link_identity_flags(c, &args);
    link_debug_flags(c, dir, &args);
    vec_push(&c->arena, &args, NULL);

    int r = run_linker(c, o, &args, dir, log);
    if (r != 0) {
        cc_failed(r, "linking native object", obj_path, log);
        return 2;
    }
    if (finish_debug(o, dir, log) != 0)
        return 2;
    for (uint32_t i = 0; i < temps.len; i++)
        platform_unlink_file(temps.items[i]);
    platform_remove_entry(dir);
    return 0;
}

/* The root module's name in symbols (test-contract 1, "Debugging and
 * profiling"): the target's name, the `.bhop` file's stem or the
 * directory's. When a module of the program could have that import path
 * (a directory of that name beside the root's files, or `std`), the root
 * is `<name>#root`, which no import path spells (cn_module_sym), so that
 * no two modules share a name in the symbol table. */
static const char *root_symbol(const char *path)
{
    static char name[4096];
    char full[DRIVER_PATH_CAP];
    bool dir = platform_file_kind(path) == PLATFORM_DIRECTORY;
    const char *p = platform_real_path(path, full, sizeof full) ? full : path;
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/')
        n--;
    size_t b = n;
    while (b > 0 && p[b - 1] != '/')
        b--;
    size_t len = n - b;
    if (!dir && len > 5 && !strncmp(p + n - 5, ".bhop", 5))
        len -= 5;
    if (len == 0 || len >= 1024) {
        snprintf(name, sizeof name, "main");
        return name;
    }
    snprintf(name, sizeof name, "%.*s", (int)len, p + b);
    /* The directory that holds the root's files. */
    char sub[DRIVER_PATH_CAP + 1100];
    if (dir)
        snprintf(sub, sizeof sub, "%.*s/%s", (int)n, p, name);
    else
        snprintf(sub, sizeof sub, "%.*s%s", (int)b, p, name);
    if (!strcmp(name, "std") || platform_file_kind(sub) == PLATFORM_DIRECTORY)
        strncat(name, "#root", sizeof name - strlen(name) - 1);
    return name;
}

static int run_single_target(Options o, const DepRoot *dep_roots, uint32_t ndep_roots,
                             const char *lib_root, bool lib_mode,
                             const char *const *extra_modules, uint32_t nextra_modules)
{
    Compiler c;
    compiler_init(&c);
    /* BHOPC_CACHE and --cache=auto opt into a persistent user build cache. */
    char *auto_cache = NULL;
    if (!o.cache_dir && !o.dump_types) {
        const char *env_cache = getenv("BHOPC_CACHE");
        if (env_cache && *env_cache)
            o.cache_dir = env_cache;
    }
    if (o.cache_dir && strcmp(o.cache_dir, "auto") == 0) {
        const char *def = bundle_default_cache_dir(&c);
        if (!def) {
            tool_fail("cannot-write", "cannot determine default cache directory for --cache=auto");
            arena_release(&c.arena);
            return 2;
        }
        auto_cache = heap_strndup(def, strlen(def));
        o.cache_dir = auto_cache;
    }
    if (o.build && !o.backend_explicit) {
        const TargetSpec *tgt = o.target ? o.target : target_host();
        if (native_arch_backend(tgt) && native_obj_writer(tgt->obj_fmt) &&
            !o.emit_c && !o.cache_dir && o.lto == LTO_OFF && !o.sanitize && o.opt != OPT_DEBUG)
            o.native_backend = true;
    }
    /* The C driver compiles for the host. Native object builds may target
     * another ABI, including when evaluating sizeof during type checking. */
    const TargetSpec *layout_target = o.build && !o.native_backend ? target_host() : o.target;
    c.empty_record_size = layout_target->empty_record_size;
    c.ms_record_layout = layout_target->os == BHOP_OS_WINDOWS;
    c.json_diagnostics = o.json;
    c.xcode_diagnostics = o.xcode_diags;
    c.root_sym = root_symbol(o.path);
    c.opt_debug = o.opt == OPT_DEBUG;
    c.opt_level = o.opt;
    c.emit_spans = o.emit_c != NULL;
    c.dep_roots = dep_roots;
    c.ndep_roots = ndep_roots;
    c.lib_root = lib_root;
    c.lib_mode = lib_mode;
    c.extra_modules = extra_modules;
    c.nextra_modules = nextra_modules;
    c.test_mode = o.test_mode;
    c.test_harness = o.test_harness;
    if (o.dump_types)
        type_dump_init(&c);
    /* A run may make more than one attempt, each with a Compiler of its
     * own (incr.h): what the cache keeps outlives each one's arena. */
    char *runtime = NULL;
    if (o.cache_dir || o.log_path) {
        const char *rt = o.build ? find_runtime(&c) : NULL;
        runtime = rt ? heap_strndup(rt, strlen(rt)) : NULL;
        IncrOptions io = {
            .cache_dir = o.cache_dir, .log_path = o.log_path, .command = o.command,
            .path = o.path, .output = o.output, .runtime = runtime,
            .build = o.build, .native_backend = o.native_backend, .json = o.json, .sanitize = o.sanitize, .opt = o.opt, .lto = o.lto,
            .csrcs = o.csrcs, .ncsrcs = o.ncsrcs, .nlibs = o.nlibs, .libs = o.libs,
            .memo_ok = !o.stop_after_parse && !o.dump_ast && !o.dump_kir && !o.emit_c,
        };
        /* A cache or log that cannot be used: an error of the
         * installation, with no diagnostic (test-contract 7.1). */
        if (!incr_open(&c, &io)) {
            free(runtime);
            free(auto_cache);
            arena_release(&c.arena);
            return 2;
        }
    }
    int status = run(&c, &o);
    while (c.incr && incr_restarting(&c)) {
        if (incr_attempts(&c) >= 8) {
            /* Each restart loads more from source: one more is a bug. */
            tool_fail("internal-error", "internal error: the build cache restarted too often");
            status = 2;
            break;
        }
        Compiler n;
        compiler_init(&n);
        n.empty_record_size = c.empty_record_size;
        n.ms_record_layout = c.ms_record_layout;
        n.json_diagnostics = o.json;
        n.xcode_diagnostics = o.xcode_diags;
        n.root_sym = c.root_sym;
        n.opt_debug = c.opt_debug;
        n.dep_roots = dep_roots;
        n.ndep_roots = ndep_roots;
        n.lib_root = lib_root;
        n.lib_mode = lib_mode;
        n.extra_modules = extra_modules;
        n.nextra_modules = nextra_modules;
        n.test_mode = o.test_mode;
        n.test_harness = o.test_harness;
        incr_next_attempt(&n, &c);
        arena_release(&c.arena);
        c = n;
        /* The interner allocates from its compiler's arena, which has
         * just moved. */
        c.names.arena = &c.arena;
        status = run(&c, &o);
    }
    status = incr_finish(&c, status);
    free(runtime);
    free(auto_cache);
    arena_release(&c.arena);
    return status;
}

static void free_options(Options *o)
{
    for (uint32_t i = 0; i < o->nlibs; i++)
        free((char *)o->libs[i]);
    free(o->csrcs);
    free(o->libs);
    free(o->keep_syms);
}

static int spawn_and_wait(const char *exe, char *const *extra_argv, int extra_argc)
{
    char **argv = malloc((size_t)(extra_argc + 2) * sizeof *argv);
    if (!argv)
        fatal("out of memory");
    argv[0] = (char *)exe;
    for (int i = 0; i < extra_argc; i++)
        argv[i + 1] = extra_argv[i];
    argv[extra_argc + 1] = NULL;
#ifdef _WIN32
    int status = platform_run_wait(argv, NULL, 0);
    free(argv);
    if (status < 0) {
        tool_fail("cannot-exec", "cannot start %s", exe);
        return 2;
    }
    return status;
#else
    pid_t pid = fork();
    if (pid < 0) {
        free(argv);
        tool_fail("cannot-exec", "fork failed: %s", strerror(errno));
        return 2;
    }
    if (pid == 0) {
        execv(exe, argv);
        fprintf(stderr, "bhopc: cannot execute %s: %s\n", exe, strerror(errno));
        _exit(127);
    }
    free(argv);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(st))
        return WEXITSTATUS(st);
    if (WIFSIGNALED(st))
        return 128 + WTERMSIG(st);
    return 1;
#endif
}

static bool manifest_output(char out[DRIVER_PATH_CAP], const char *project, const char *prefix,
                            const char *name, const char *suffix)
{
    char dir[DRIVER_PATH_CAP];
    int n = snprintf(dir, sizeof dir, "%s/build", project);
    if (n >= 0 && (size_t)n < sizeof dir && platform_make_dirs(dir)) {
        n = snprintf(out, DRIVER_PATH_CAP, "%s/%s%s%s", dir, prefix, name, suffix);
        if (n >= 0 && n < DRIVER_PATH_CAP)
            return true;
    }
    tool_fail("cannot-write", "cannot create build output for %s in %s", name, project);
    return false;
}

/* Only remove the generated program and its companions. A failed compile
 * can leave diagnostic sources in a separate directory beside the output. */
static void remove_temporary_program(const char *dir, const char *name)
{
    static const char *const suffixes[] = { EXE_SUFFIX,
#ifdef _WIN32
        ".pdb", ".lib",
#elif defined(__APPLE__)
        ".dSYM",
#endif
    };
    for (size_t i = 0; i < sizeof suffixes / sizeof suffixes[0]; i++) {
        char path[DRIVER_PATH_CAP + 16];
        snprintf(path, sizeof path, "%s/%s%s", dir, name, suffixes[i]);
        remove_temp_tree(path);
    }
    platform_remove_entry(dir);
}

static int print_command_help(const char *cmd, char *prog)
{
    if (!cmd || !*cmd) {
        fputs(usage, stdout);
        return 0;
    }
    char *sub_argv[3] = { prog, (char *)cmd, "--help" };
    if (strcmp(cmd, "init") == 0)          return bhopc_init(3, sub_argv);
    if (strcmp(cmd, "fmt") == 0)           return bhopc_fmt(3, sub_argv);
    if (strcmp(cmd, "fetch") == 0)         return bhopc_fetch(3, sub_argv);
    if (strcmp(cmd, "info") == 0)          return bhopc_info(3, sub_argv);
    if (strcmp(cmd, "lsp") == 0)           return bhopc_lsp(3, sub_argv);
    if (strcmp(cmd, "editor-config") == 0) return bhopc_editor_config(3, sub_argv);
    if (strcmp(cmd, "completions") == 0)   return bhopc_completions(3, sub_argv);
    if (strcmp(cmd, "derive") == 0)        return bhopc_derive(3, sub_argv);
    if (strcmp(cmd, "xcode") == 0)         return bhopc_xcode(3, sub_argv);
    if (strcmp(cmd, "check") == 0) {
        printf("usage: bhopc check [<path>] [--lib] [--bin <name>] [--manifest <file>] [--watch]\n"
               "                   [--diagnostics=json|xcode] [--stop-after=parse]\n"
               "                   [--cache=<dir>] [--build-log=<file>] [--dump-types=json]\n"
               "                   [<c-options>]\n"
               "  Parse and type-check a BunnyHopper file, directory, or manifest project without linking.\n");
        return 0;
    }
    if (strcmp(cmd, "build") == 0) {
        printf("usage: bhopc build [<path>] [-o <executable>] [--lib] [--bin <name>]\n"
               "                   [--manifest <file>] [--diagnostics=json|xcode]\n"
               "                   [--sanitize | --sanitize=thread] [--opt=<level>]\n"
               "                   [--backend=c|native] [--target=<arch>-<os>] [--target-cpu=<cpu>]\n"
               "                   [--lto | --lto-incremental] [--kernel-target=<target[:ver,...]>]\n"
               "                   [--cache=<dir|auto>] [--build-log=<file>] [<c-options>]\n"
               "  Compile and link a BunnyHopper program or library (level: 1, 2, 3, or debug).\n");
        return 0;
    }
    if (strcmp(cmd, "run") == 0) {
        printf("usage: bhopc run [<path>] [--bin <name>] [--manifest <file>] [--opt=<level>]\n"
               "                 [--backend=c|native] [-- <args>...]\n"
               "  Build and run a BunnyHopper executable, forwarding arguments after '--'.\n");
        return 0;
    }
    if (strcmp(cmd, "test") == 0) {
        printf("usage: bhopc test [<dir>] [--filter <substr>] [--manifest <file>] [--opt=<level>] [--watch]\n"
               "                  [--backend=c|native]\n"
               "  Discover and run `pub fn test_*()` functions in `*_test.bhop` files.\n");
        return 0;
    }
    if (strcmp(cmd, "lldb") == 0 || strcmp(cmd, "gdb") == 0) {
        printf("usage: bhopc lldb|gdb [<args>...]\n"
               "  Launch lldb or gdb with BunnyHopper's bundled pretty-printers (str, List, Map) preloaded.\n"
               "  Also accepts an explicit debugger path (e.g. `bhopc /usr/bin/lldb <exe>`).\n");
        return 0;
    }
    if (strcmp(cmd, "runtime-notices") == 0) {
        printf("usage: bhopc runtime-notices [--diagnostics=json]\n"
               "  Print license and copyright notices for the embedded BunnyHopper runtime.\n");
        return 0;
    }
    if (strcmp(cmd, "help") == 0) {
        fputs(usage, stdout);
        return 0;
    }
    fprintf(stderr, "bhopc: unknown command '%s'\n", cmd);
    fputs(usage, stderr);
    return 2;
}

static bool has_help_flag(int argc, char **argv, int start, bool stop_at_ddash)
{
    for (int i = start; i < argc; i++) {
        if (stop_at_ddash && strcmp(argv[i], "--") == 0)
            break;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)
            return true;
    }
    return false;
}

static int bhopc_main(int argc, char **argv)
{
    if (argc >= 2 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        fputs(usage, stdout);
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "--version") == 0) {
        for (int i = 2; i < argc; i++)
            if (strcmp(argv[i], "--diagnostics=json") != 0)
                usage_error("unexpected argument to --version: ", argv[i]);
        if (printf("bhopc %s\n", bhopc_version) < 0 || fflush(stdout) == EOF) {
            tool_fail("cannot-write", "cannot write the version: %s", strerror(errno));
            return 2;
        }
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "help") == 0)
        return print_command_help(argc >= 3 ? argv[2] : NULL, argv[0]);
    if (argc >= 2 && (strcmp(argv[1], "check") == 0 || strcmp(argv[1], "build") == 0 ||
                      strcmp(argv[1], "run") == 0 || strcmp(argv[1], "test") == 0 ||
                      strcmp(argv[1], "runtime-notices") == 0)) {
        if (has_help_flag(argc, argv, 2, strcmp(argv[1], "run") == 0))
            return print_command_help(argv[1], argv[0]);
    }
    if (argc >= 2 && strcmp(argv[1], "init") == 0)
        return bhopc_init(argc, argv);
    if (argc >= 2 && (strcmp(argv[1], "check") == 0 || strcmp(argv[1], "test") == 0)) {
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--watch") == 0 || strcmp(argv[i], "-w") == 0)
                return bhopc_watch(argc, argv);
        }
    }
    if (argc >= 2 && strcmp(argv[1], "fmt") == 0)
        return bhopc_fmt(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "fetch") == 0)
        return bhopc_fetch(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "info") == 0)
        return bhopc_info(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "lsp") == 0)
        return bhopc_lsp(argc, argv);
    if (argc >= 2 && bhopc_is_debugger_cmd(argv[1]))
        return bhopc_debugger(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "editor-config") == 0)
        return bhopc_editor_config(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "completions") == 0)
        return bhopc_completions(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "derive") == 0)
        return bhopc_derive(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "xcode") == 0)
        return bhopc_xcode(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "runtime-notices") == 0) {
        for (int i = 2; i < argc; i++)
            if (strcmp(argv[i], "--diagnostics=json") != 0)
                usage_error("unexpected argument to runtime-notices: ", argv[i]);
#ifdef _WIN32
        /* The embedded notices retain the license files' original line endings. */
        _setmode(_fileno(stdout), _O_BINARY);
#endif
        if (fputs(bhop_runtime_notices_text, stdout) == EOF || fflush(stdout) == EOF) {
            tool_fail("cannot-write", "cannot write runtime notices: %s", strerror(errno));
            return 2;
        }
        return 0;
    }
    Options o = parse_args(argc, argv);
    if (o.target_cpu) {
        char cerr[256] = { 0 };
        if (!target_resolve_cpu(o.target, o.target_cpu, &o.resolved_target, cerr, sizeof cerr)) {
            tool_fail("target-cpu", "%s", cerr);
            free_options(&o);
            return 2;
        }
        o.target = &o.resolved_target;
    }

    Arena m_arena = { 0 };
    ProjectManifest pm = { 0 };
    bool have_manifest = false;
    const DepRoot *dep_roots = NULL;
    uint32_t ndep_roots = 0;
    const char *lib_root = NULL;

    char discovered_manifest[DRIVER_PATH_CAP];
    const char *mpath = o.manifest_path;
    if (!mpath) {
        if (manifest_find_project(o.path ? o.path : ".", discovered_manifest, sizeof discovered_manifest))
            mpath = discovered_manifest;
    }
    if (mpath) {
        char merr[1024];
        if (!manifest_load(&m_arena, mpath, &pm, merr, sizeof merr)) {
            tool_fail("cannot-read", "%s", merr);
            free_options(&o);
            arena_release(&m_arena);
            return 2;
        }
        have_manifest = true;
        if (!o.no_warn_fmt)
            o.warn_fmt = true;
        manifest_build_dep_roots(&m_arena, &pm, &dep_roots, &ndep_roots, &lib_root);
        o.manifest_dirs = pm.manifest_dirs.items;
        o.nmanifest_dirs = pm.manifest_dirs.len;
        if (!o.dead_strip_explicit && pm.no_dead_strip)
            o.no_dead_strip = true;
        if (pm.keep_symbols.len > 0) {
            uint32_t total = o.nkeep_syms + pm.keep_symbols.len;
            const char **merged = realloc(o.keep_syms, (size_t)total * sizeof *merged);
            if (!merged)
                fatal("out of memory");
            for (uint32_t k = 0; k < pm.keep_symbols.len; k++)
                merged[o.nkeep_syms + k] = pm.keep_symbols.items[k];
            o.keep_syms = merged;
            o.nkeep_syms = total;
        }
        o.whole_libs = pm.whole_libs.items;
        o.nwhole_libs = pm.whole_libs.len;
    }

    int status = 0;
    bool path_is_pkg = false;
    if (o.path && have_manifest && platform_file_kind(o.path) == PLATFORM_DIRECTORY && pm.targets.len > 0) {
        char norm_path[DRIVER_PATH_CAP];
        if (platform_real_path(o.path, norm_path, sizeof norm_path) &&
            strcmp(norm_path, pm.project_dir) == 0) {
            path_is_pkg = true;
        }
    }
    const char *out_base = path_is_pkg ? "." : pm.project_dir;
    if (o.path && !path_is_pkg && o.build && !o.run_cmd && !o.test_cmd && !o.output && !o.emit_obj && !o.select_lib) {
        free_options(&o);
        arena_release(&m_arena);
        usage_error("build needs -o <executable>", NULL);
    }

    if (o.test_cmd) {
        const char *search_root = o.path ? o.path : (have_manifest ? pm.project_dir : ".");
        TestModule *tmods = NULL;
        uint32_t ntmods = 0;
        manifest_collect_test_modules(&m_arena, search_root, o.test_filter, &tmods, &ntmods);
        if (ntmods == 0) {
            printf("bhopc test: no tests found\n");
            free_options(&o);
            arena_release(&m_arena);
            return 0;
        }
        uint32_t passed = 0, failed = 0;
        for (uint32_t i = 0; i < ntmods; i++) {
            const TestModule *tm = &tmods[i];
            const char *harness = manifest_generate_test_harness(&m_arena, tm);
            char tmp_dir[DRIVER_PATH_CAP], tmp_exe[DRIVER_PATH_CAP + 16];
            if (!platform_temp_dir(tmp_dir, sizeof tmp_dir)) {
                tool_fail("cannot-write", "cannot create a temporary test directory");
                status = 2;
                goto done;
            }
            snprintf(tmp_exe, sizeof tmp_exe, "%s/test" EXE_SUFFIX, tmp_dir);
            Options to = o;
            to.command = "build";
            to.build = true;
            to.path = tm->abs_dir;
            to.output = tmp_exe;
            to.test_mode = true;
            to.test_harness = harness;
            int brc = run_single_target(to, dep_roots, ndep_roots, lib_root, false, NULL, 0);
            if (brc != 0) {
                fprintf(stderr, "FAIL  %s (compile failed)\n", tm->rel_name);
                failed += tm->ntests;
                remove_temporary_program(tmp_dir, "test");
                continue;
            }
            for (uint32_t j = 0; j < tm->ntests; j++) {
                char *sel_argv[1] = { (char *)tm->tests[j] };
                int trc = spawn_and_wait(tmp_exe, sel_argv, 1);
                if (trc == 0) {
                    printf("ok    %s::%s\n", tm->rel_name, tm->tests[j]);
                    passed++;
                } else {
                    printf("FAIL  %s::%s (exit %d)\n", tm->rel_name, tm->tests[j], trc);
                    failed++;
                }
            }
            remove_temporary_program(tmp_dir, "test");
        }
        printf("bhopc test: %u passed, %u failed\n", passed, failed);
        status = failed == 0 ? 0 : 1;
    } else if (o.run_cmd) {
        if (!o.path || path_is_pkg) {
            if (!have_manifest) {
                free_options(&o);
                arena_release(&m_arena);
                usage_error("no path given and no bhop.manifest found", NULL);
            }
            const ManifestTarget *chosen = NULL;
            uint32_t bin_count = 0;
            for (uint32_t i = 0; i < pm.targets.len; i++) {
                const ManifestTarget *mt = &pm.targets.items[i];
                if (mt->kind != MT_BIN)
                    continue;
                bin_count++;
                if (o.select_bin) {
                    if (strcmp(mt->name, o.select_bin) == 0)
                        chosen = mt;
                } else if (!chosen) {
                    chosen = mt;
                }
            }
            if (!chosen) {
                if (o.select_bin)
                    tool_fail("cannot-read", "no `target bin %s` found in %s", o.select_bin, pm.manifest_path);
                else
                    tool_fail("cannot-read", "no `target bin` found in %s", pm.manifest_path);
                free_options(&o);
                arena_release(&m_arena);
                return 2;
            }
            if (!o.select_bin && bin_count > 1) {
                tool_fail("usage", "%s defines %u bin targets; select one with --bin <name>",
                          pm.manifest_path, bin_count);
                free_options(&o);
                arena_release(&m_arena);
                return 2;
            }
            Options to = o;
            to.command = "build";
            to.path = chosen->abs_root;
            if (!o.opt_explicit && chosen->opt >= 0)
                to.opt = (uint8_t)chosen->opt;
            if (!o.kernel_targets_explicit && chosen->kernel_targets.mask != 0)
                to.kernel_targets = chosen->kernel_targets;
            if (!o.target_cpu_explicit) {
                const char *mcpu = chosen->target_cpu ? chosen->target_cpu : pm.target_cpu;
                if (mcpu) {
                    char cerr[256] = { 0 };
                    if (!target_resolve_cpu(to.target, mcpu, &to.resolved_target, cerr, sizeof cerr)) {
                        tool_fail("target-cpu", "%s", cerr);
                        status = 2;
                        goto done;
                    }
                    to.target = &to.resolved_target;
                }
            }
            char out_buf[DRIVER_PATH_CAP];
            if (!to.output) {
                if (!manifest_output(out_buf, out_base, "", chosen->name, "")) {
                    status = 2;
                    goto done;
                }
                to.output = out_buf;
            }
            status = run_single_target(to, dep_roots, ndep_roots, lib_root, false, NULL, 0);
            if (status == 0)
                status = spawn_and_wait(to.output, o.run_argv, o.run_argc);
        } else {
            char tmp_dir[DRIVER_PATH_CAP], tmp_exe[DRIVER_PATH_CAP + 16];
            Options to = o;
            to.command = "build";
            bool unlink_after = (to.output == NULL);
            if (unlink_after) {
                if (!platform_temp_dir(tmp_dir, sizeof tmp_dir)) {
                    tool_fail("cannot-write", "cannot create a temporary run directory");
                    status = 2;
                    goto done;
                }
                snprintf(tmp_exe, sizeof tmp_exe, "%s/run" EXE_SUFFIX, tmp_dir);
                to.output = tmp_exe;
            }
            status = run_single_target(to, dep_roots, ndep_roots, lib_root, false, NULL, 0);
            if (status == 0)
                status = spawn_and_wait(to.output, o.run_argv, o.run_argc);
            if (unlink_after) {
                remove_temporary_program(tmp_dir, "run");
            }
        }
    } else if (!o.path || path_is_pkg) {
        if (!have_manifest) {
            free_options(&o);
            arena_release(&m_arena);
            usage_error("no path given", NULL);
        }
        if (pm.targets.len == 0) {
            tool_fail("cannot-read", "%s declares no `target lib` or `target bin` targets", pm.manifest_path);
            free_options(&o);
            arena_release(&m_arena);
            return 2;
        }

        /* Filter selected targets. */
        Vec(uint32_t) selected = { 0 };
        uint32_t selected_bins = 0;
        for (uint32_t i = 0; i < pm.targets.len; i++) {
            const ManifestTarget *mt = &pm.targets.items[i];
            if (o.select_lib || o.select_bin) {
                bool match = (o.select_lib && mt->kind == MT_LIB) ||
                             (o.select_bin && mt->kind == MT_BIN && strcmp(mt->name, o.select_bin) == 0);
                if (!match)
                    continue;
            }
            vec_push(&m_arena, &selected, i);
            if (mt->kind == MT_BIN)
                selected_bins++;
        }
        if (selected.len == 0) {
            if (o.select_bin)
                tool_fail("cannot-read", "no `target bin %s` found in %s", o.select_bin, pm.manifest_path);
            else
                tool_fail("cannot-read", "no `target lib` found in %s", pm.manifest_path);
            free_options(&o);
            arena_release(&m_arena);
            return 2;
        }
        if (o.output && selected_bins > 1) {
            tool_fail("usage", "-o cannot be used when building multiple bin targets; select one with --bin <name>");
            free_options(&o);
            arena_release(&m_arena);
            return 2;
        }

        for (uint32_t si = 0; si < selected.len; si++) {
            const ManifestTarget *mt = &pm.targets.items[selected.items[si]];
            Options to = o;
            to.path = mt->abs_root;
            if (!o.opt_explicit && mt->opt >= 0)
                to.opt = (uint8_t)mt->opt;
            if (!o.kernel_targets_explicit && mt->kernel_targets.mask != 0)
                to.kernel_targets = mt->kernel_targets;
            if (!o.target_cpu_explicit) {
                const char *mcpu = mt->target_cpu ? mt->target_cpu : pm.target_cpu;
                if (mcpu) {
                    char cerr[256] = { 0 };
                    if (!target_resolve_cpu(to.target, mcpu, &to.resolved_target, cerr, sizeof cerr)) {
                        tool_fail("target-cpu", "%s", cerr);
                        status = 2;
                        break;
                    }
                    to.target = &to.resolved_target;
                }
            }
            if (!o.dead_strip_explicit && mt->dead_strip >= 0)
                to.no_dead_strip = (mt->dead_strip == 0);

            if (mt->kind == MT_LIB) {
                const char *const *submods = NULL;
                uint32_t nsubmods = 0;
                manifest_collect_lib_submodules(&m_arena, mt->abs_root, &pm, &submods, &nsubmods);
                if (to.build && to.emit_lib != EMIT_EXE) {
                    char out_buf[DRIVER_PATH_CAP];
                    if (!to.output) {
                        const char *lib_name = pm.pkg_name ? pm.pkg_name : mt->name;
                        const char *prefix = "lib";
#ifdef _WIN32
                        const char *ext = to.emit_lib == EMIT_SHARED_LIB ? ".dll" : ".lib";
                        if (to.emit_lib == EMIT_SHARED_LIB) prefix = "";
#elif defined(__APPLE__)
                        const char *ext = (to.emit_lib == EMIT_SHARED_LIB) ? ".dylib" : ".a";
#else
                        const char *ext = (to.emit_lib == EMIT_SHARED_LIB) ? ".so" : ".a";
#endif
                        if (!manifest_output(out_buf, out_base, prefix, lib_name, ext)) {
                            status = 2;
                            goto done;
                        }
                        to.output = out_buf;
                    }
                    status = run_single_target(to, dep_roots, ndep_roots, lib_root, true, submods, nsubmods);
                    if (status != 0)
                        break;
                    if (!o.json)
                        fprintf(stderr, "bhopc: built lib %s -> %s\n", mt->name, to.output);
                } else {
                    /* Ordinary library targets are checked (never linked as an executable). */
                    to.build = false;
                    to.command = "check";
                    to.output = NULL;
                    status = run_single_target(to, dep_roots, ndep_roots, lib_root, true, submods, nsubmods);
                    if (status != 0)
                        break;
                    if (!o.json)
                        fprintf(stderr, "bhopc: ok lib %s (%s)\n", mt->name, mt->root);
                }
            } else {
                char out_buf[DRIVER_PATH_CAP];
                if (to.build && !to.output && !to.emit_obj) {
                    if (!manifest_output(out_buf, out_base, "", mt->name, "")) {
                        status = 2;
                        goto done;
                    }
                    to.output = out_buf;
                }
                status = run_single_target(to, dep_roots, ndep_roots, lib_root, false, NULL, 0);
                if (status != 0)
                    break;
                if (to.build && !o.json && to.output)
                    fprintf(stderr, "bhopc: built bin %s -> %s\n", mt->name, to.output);
                else if (!to.build && !o.json)
                    fprintf(stderr, "bhopc: ok bin %s (%s)\n", mt->name, mt->root);
            }
        }
    } else {
        /* Explicit `<path>` mode (preserves exact existing CLI contract). */
        const char *const *submods = NULL;
        uint32_t nsubmods = 0;
        bool lib_mode = o.select_lib || o.emit_lib != EMIT_EXE;
        if (o.select_lib && o.emit_lib == EMIT_EXE) {
            o.build = false;
            o.command = "check";
            o.output = NULL;
        }
        if (lib_mode) {
            if (platform_file_kind(o.path) == PLATFORM_DIRECTORY)
                manifest_collect_lib_submodules(&m_arena, o.path, have_manifest ? &pm : NULL, &submods, &nsubmods);
        }
        status = run_single_target(o, dep_roots, ndep_roots, lib_root, lib_mode, submods, nsubmods);
    }

done:
    free_options(&o);
    arena_release(&m_arena);
    /* Every run that ends with 2 says why (test-contract 1); one that
     * reached here without a tool failure is a bug of the compiler. */
    if (status == 2 && !tool_failures)
        tool_fail_json("internal-error", "internal error: the compiler stopped without saying why");
    return status;
}

/* The compiler runs on a thread with a large stack (DESIGN.md 1,
 * "Bounded recursion"): passes recurse once per nesting level of blocks,
 * parentheses and other constructs the parser bounds, and the language
 * asks for at least 1024 levels, also under AddressSanitizer. The
 * reservation is address space only; pages are committed as used. */
enum { BHOPC_STACK = 512u << 20 };

typedef struct { int argc; char **argv; int status; size_t stack; } MainArgs;

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static DWORD WINAPI main_thread(void *p)
#else
static void *main_thread(void *p)
#endif
{
    MainArgs *a = p;
    stack_init(__builtin_frame_address(0), a->stack);
    a->status = bhopc_main(a->argc, a->argv);
    return 0;
}

static int driver_main(int argc, char **argv)
{
    /* Tool failures are JSON from the first argument parsed on
     * (test-contract 1): a usage error before the flag too. */
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "--diagnostics=json") == 0)
            tool_json = true;
#ifdef __APPLE__
    /* Set up child-tool environment before creating the compiler thread:
     * setenv is not async-signal-safe in a post-fork child. Darwin ld
     * otherwise puts object mtimes in its debug map. */
    if (setenv("ZERO_AR_DATE", "1", 1) != 0) {
        tool_fail("cannot-write", "cannot configure reproducible linking: %s", strerror(errno));
        return 2;
    }
#endif
    MainArgs a = { argc, argv, 2, BHOPC_STACK };
#ifdef _WIN32
    HANDLE thread = CreateThread(NULL, a.stack, main_thread, &a, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!thread) {
        tool_fail("internal-error", "cannot reserve the compiler thread stack");
        return 2;
    }
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    return a.status;
#else
    pthread_attr_t attr;
    pthread_t t;
    if (pthread_attr_init(&attr) == 0) {
        bool ok = pthread_attr_setstacksize(&attr, a.stack) == 0
               && pthread_create(&t, &attr, main_thread, &a) == 0;
        pthread_attr_destroy(&attr);
        if (ok) {
            pthread_join(t, NULL);
            return a.status;
        }
    }
    /* No thread (an address-space limit too small for the stack): run on
     * the main thread, with the stack its limit allows. */
    struct rlimit rl;
    if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY)
        stack_init(__builtin_frame_address(0), (size_t)rl.rlim_cur);
    return bhopc_main(argc, argv);
#endif
}

#ifdef _WIN32
int wmain(int argc, wchar_t **wide)
{
    Arena arena = {0};
    char **argv = arena_alloc(&arena, ((size_t)argc + 1) * sizeof *argv);
    for (int i = 0; i < argc; i++) {
        int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1, NULL, 0, NULL, NULL);
        if (!n)
            usage_error("invalid Unicode in command line", NULL);
        argv[i] = arena_alloc(&arena, (size_t)n);
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1, argv[i], n, NULL, NULL);
    }
    argv[argc] = NULL;
    int status = driver_main(argc, argv);
    arena_release(&arena);
    return status;
}
#else
int main(int argc, char **argv)
{
    return driver_main(argc, argv);
}
#endif
