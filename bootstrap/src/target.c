/* Target registry and host target detection. */
#include "target.h"

#include <stdio.h>
#include <string.h>

static const TargetSpec TARGET_AARCH64_LINUX = {
    .name = "aarch64-linux",
    .arch = TARGET_ARCH_AARCH64,
    .os = BHOP_OS_LINUX,
    .obj_fmt = TARGET_OBJ_ELF64,
    .abi = TARGET_ABI_AAPCS64_LINUX,
    .probe_stack_pages = true,
    .cpu_features = 0, /* baseline ARMv8.0-A + NEON */
    .sym_underscore = false,
    .pack_stack_args = false,
    .align_i128_reg_pair = true,
    .use_got_for_ext = true,
};

static const TargetSpec TARGET_AARCH64_MACOS = {
    .name = "aarch64-macos",
    .arch = TARGET_ARCH_AARCH64,
    .os = BHOP_OS_MACOS,
    .obj_fmt = TARGET_OBJ_MACHO64,
    .abi = TARGET_ABI_AAPCS64_DARWIN,
    .cpu_features = TARGET_CPUF_ARM64_FP16 | TARGET_CPUF_ARM64_LSE | TARGET_CPUF_ARM64_DOTPROD,
    .sym_underscore = true,
    .pack_stack_args = true,
    .use_got_for_ext = false,
};

static const TargetSpec TARGET_X86_64_LINUX = {
    .name = "x86_64-linux",
    .arch = TARGET_ARCH_X86_64,
    .os = BHOP_OS_LINUX,
    .obj_fmt = TARGET_OBJ_ELF64,
    .abi = TARGET_ABI_SYSV_AMD64,
    .cpu_features = 0,
    .sym_underscore = false,
    .pack_stack_args = false,
    .align_i128_reg_pair = false,
    .use_got_for_ext = true,
};

static const TargetSpec TARGET_X86_64_MACOS = {
    .name = "x86_64-macos",
    .arch = TARGET_ARCH_X86_64,
    .os = BHOP_OS_MACOS,
    .obj_fmt = TARGET_OBJ_MACHO64,
    .abi = TARGET_ABI_SYSV_AMD64,
    .cpu_features = 0,
    .sym_underscore = true,
    .pack_stack_args = false,
    .use_got_for_ext = false,
};

static const TargetSpec TARGET_AARCH64_WINDOWS = {
    .name = "aarch64-windows",
    .arch = TARGET_ARCH_AARCH64,
    .os = BHOP_OS_WINDOWS,
    .empty_record_size = 4,
    .obj_fmt = TARGET_OBJ_COFF,
    .abi = TARGET_ABI_WINDOWS_ARM64,
    .probe_stack_pages = true,
    .align_i128_reg_pair = true,
};

/* The frontend also uses these descriptors for host target selection. */
#if defined(_WIN32) && defined(__x86_64__)
static const TargetSpec TARGET_WINDOWS_HOST = {
    .name = "x86_64-windows",
    .arch = TARGET_ARCH_X86_64,
    .os = BHOP_OS_WINDOWS,
    .empty_record_size = 4,
    .obj_fmt = TARGET_OBJ_COFF,
    .abi = TARGET_ABI_WINDOWS_X64,
};
#endif

const TargetSpec *target_host(void)
{
#if defined(_WIN32) && defined(__aarch64__)
    return &TARGET_AARCH64_WINDOWS;
#elif defined(_WIN32) && defined(__x86_64__)
    return &TARGET_WINDOWS_HOST;
#elif defined(__APPLE__) && defined(__aarch64__)
    return &TARGET_AARCH64_MACOS;
#elif defined(__APPLE__) && defined(__x86_64__)
    return &TARGET_X86_64_MACOS;
#elif defined(__linux__) && defined(__aarch64__)
    return &TARGET_AARCH64_LINUX;
#elif defined(__linux__) && defined(__x86_64__)
    return &TARGET_X86_64_LINUX;
#else
    return &TARGET_AARCH64_LINUX;
#endif
}

const TargetSpec *target_find(const char *name)
{
    if (!name || !*name)
        return NULL;
    if (strcmp(name, "host") == 0 || strcmp(name, target_host()->name) == 0)
        return target_host();
    if (strcmp(name, "aarch64-linux") == 0 || strcmp(name, "arm64-linux") == 0 ||
        strcmp(name, "aarch64-unknown-linux-gnu") == 0)
        return &TARGET_AARCH64_LINUX;
    if (strcmp(name, "aarch64-macos") == 0 || strcmp(name, "arm64-macos") == 0 ||
        strcmp(name, "aarch64-darwin") == 0 || strcmp(name, "arm64-darwin") == 0)
        return &TARGET_AARCH64_MACOS;
    if (strcmp(name, "x86_64-linux") == 0 || strcmp(name, "amd64-linux") == 0 ||
        strcmp(name, "x86_64-unknown-linux-gnu") == 0)
        return &TARGET_X86_64_LINUX;
    if (strcmp(name, "x86_64-macos") == 0 || strcmp(name, "amd64-macos") == 0 ||
        strcmp(name, "x86_64-darwin") == 0)
        return &TARGET_X86_64_MACOS;
    if (strcmp(name, "aarch64-windows") == 0 || strcmp(name, "arm64-windows") == 0 ||
        strcmp(name, "aarch64-pc-windows-msvc") == 0)
        return &TARGET_AARCH64_WINDOWS;
    return NULL;
}

bool target_resolve_cpu(const TargetSpec *base, const char *cpu, TargetSpec *out,
                        char *err, size_t err_sz)
{
    if (!base || !out)
        return false;
    *out = *base;
    if (!cpu || !*cpu || strcmp(cpu, "generic") == 0)
        return true;

    if (base->arch == TARGET_ARCH_X86_64) {
        if (strcmp(cpu, "x86-64") == 0 || strcmp(cpu, "x86-64-v1") == 0) {
            out->cpu_name = "x86-64";
            out->cc_cpu_flag = "-march=x86-64";
            out->cpu_features = 0;
            return true;
        }
        if (strcmp(cpu, "x86-64-v2") == 0) {
            out->cpu_name = "x86-64-v2";
            out->cc_cpu_flag = "-march=x86-64-v2";
            out->cpu_features = TARGET_CPUF_X86_SSE42;
            return true;
        }
        if (strcmp(cpu, "x86-64-v3") == 0) {
            out->cpu_name = "x86-64-v3";
            out->cc_cpu_flag = "-march=x86-64-v3";
            out->cpu_features = TARGET_CPUF_X86_SSE42 | TARGET_CPUF_X86_AVX2 | TARGET_CPUF_X86_FMA;
            return true;
        }
        if (strcmp(cpu, "x86-64-v4") == 0) {
            out->cpu_name = "x86-64-v4";
            out->cc_cpu_flag = "-march=x86-64-v4";
            out->cpu_features = TARGET_CPUF_X86_SSE42 | TARGET_CPUF_X86_AVX2 |
                                TARGET_CPUF_X86_FMA | TARGET_CPUF_X86_AVX512F;
            return true;
        }
        if (strcmp(cpu, "native") == 0) {
            out->cpu_name = "native";
            out->cc_cpu_flag = "-march=native";
            uint64_t feats = 0;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
            if (__builtin_cpu_supports("sse4.2")) feats |= TARGET_CPUF_X86_SSE42;
            if (__builtin_cpu_supports("avx2"))   feats |= TARGET_CPUF_X86_AVX2;
            if (__builtin_cpu_supports("fma"))    feats |= TARGET_CPUF_X86_FMA;
            if (__builtin_cpu_supports("avx512f")) feats |= TARGET_CPUF_X86_AVX512F;
#endif
            out->cpu_features = feats;
            return true;
        }
        snprintf(err, err_sz, "invalid --target-cpu '%s' for target '%s' (expected x86-64, x86-64-v2, x86-64-v3, x86-64-v4, generic, or native)",
                 cpu, base->name);
        return false;
    }

    if (base->arch == TARGET_ARCH_AARCH64) {
        if (strcmp(cpu, "armv8.0") == 0 || strcmp(cpu, "armv8.0-a") == 0) {
            out->cpu_name = "armv8.0";
            out->cc_cpu_flag = "-march=armv8-a";
            out->cpu_features = 0;
            return true;
        }
        if (strcmp(cpu, "armv8.2") == 0 || strcmp(cpu, "armv8.2-a") == 0) {
            out->cpu_name = "armv8.2";
            out->cc_cpu_flag = "-march=armv8.2-a+fp16+dotprod";
            out->cpu_features = TARGET_CPUF_ARM64_FP16 | TARGET_CPUF_ARM64_LSE | TARGET_CPUF_ARM64_DOTPROD;
            return true;
        }
        if (strcmp(cpu, "armv8.6") == 0 || strcmp(cpu, "armv8.6-a") == 0) {
            out->cpu_name = "armv8.6";
            out->cc_cpu_flag = "-march=armv8.6-a+fp16+bf16";
            out->cpu_features = TARGET_CPUF_ARM64_FP16 | TARGET_CPUF_ARM64_LSE |
                                TARGET_CPUF_ARM64_DOTPROD | TARGET_CPUF_ARM64_BF16;
            return true;
        }
        if (strcmp(cpu, "armv9.0") == 0 || strcmp(cpu, "armv9.0-a") == 0) {
            out->cpu_name = "armv9.0";
            out->cc_cpu_flag = "-march=armv9-a";
            out->cpu_features = TARGET_CPUF_ARM64_FP16 | TARGET_CPUF_ARM64_LSE |
                                TARGET_CPUF_ARM64_DOTPROD | TARGET_CPUF_ARM64_BF16;
            return true;
        }
        if (strcmp(cpu, "apple-m1") == 0) {
            out->cpu_name = "apple-m1";
            out->cc_cpu_flag = "-mcpu=apple-m1";
            out->cpu_features = TARGET_CPUF_ARM64_FP16 | TARGET_CPUF_ARM64_LSE | TARGET_CPUF_ARM64_DOTPROD;
            return true;
        }
        if (strcmp(cpu, "apple-m2") == 0 || strcmp(cpu, "apple-m3") == 0 || strcmp(cpu, "apple-m4") == 0) {
            out->cpu_name = cpu;
            out->cc_cpu_flag = (cpu[7] == '2') ? "-mcpu=apple-m2"
                             : (cpu[7] == '3') ? "-mcpu=apple-m3" : "-mcpu=apple-m4";
            out->cpu_features = TARGET_CPUF_ARM64_FP16 | TARGET_CPUF_ARM64_LSE |
                                TARGET_CPUF_ARM64_DOTPROD | TARGET_CPUF_ARM64_BF16;
            return true;
        }
        if (strcmp(cpu, "native") == 0) {
            out->cpu_name = "native";
            out->cc_cpu_flag = "-mcpu=native";
            out->cpu_features = base->cpu_features;
            return true;
        }
        snprintf(err, err_sz, "invalid --target-cpu '%s' for target '%s' (expected armv8.0, armv8.2, armv8.6, armv9.0, apple-m1..m4, generic, or native)",
                 cpu, base->name);
        return false;
    }

    snprintf(err, err_sz, "unsupported target architecture for --target-cpu '%s'", cpu);
    return false;
}

bool target_is_host(const TargetSpec *tgt)
{
    const TargetSpec *h = target_host();
    return tgt && tgt->arch == h->arch && tgt->os == h->os;
}

const char *target_os_name(TargetOs os)
{
    switch (os) {
    case BHOP_OS_LINUX: return "linux";
    case BHOP_OS_MACOS: return "macos";
    case BHOP_OS_WINDOWS: return "windows";
    }
    return "unknown";
}

const char *target_arch_name(TargetArch arch)
{
    switch (arch) {
    case TARGET_ARCH_AARCH64: return "aarch64";
    case TARGET_ARCH_X86_64:  return "x86_64";
    }
    return "unknown";
}

static bool has_suffix(const char *s, size_t n, const char *suffix)
{
    size_t m = strlen(suffix);
    return n >= m && memcmp(s + n - m, suffix, m) == 0;
}

/* ---- Platform suffixes (10.7) ------------------------------------------------ */

static const char *const os_names[] = { "linux", "macos", "windows", "freebsd", "openbsd",
                                        "netbsd", "unix", "none", NULL };
static const char *const arch_names[] = { "x86_64", "aarch64", "riscv64", "arm", "x86",
                                          "wasm32", "wasm64", NULL };

static bool host_os(const char *os)
{
#if defined(__linux__)
    return strcmp(os, "linux") == 0 || strcmp(os, "unix") == 0;
#elif defined(__APPLE__)
    return strcmp(os, "macos") == 0 || strcmp(os, "unix") == 0;
#elif defined(_WIN32)
    return strcmp(os, "windows") == 0;
#elif defined(__FreeBSD__)
    return strcmp(os, "freebsd") == 0 || strcmp(os, "unix") == 0;
#else
    (void)os;
    return false;
#endif
}

static bool host_arch(const char *arch)
{
#if defined(__x86_64__)
    return strcmp(arch, "x86_64") == 0;
#elif defined(__aarch64__)
    return strcmp(arch, "aarch64") == 0;
#elif defined(__riscv) && __riscv_xlen == 64
    return strcmp(arch, "riscv64") == 0;
#else
    (void)arch;
    return false;
#endif
}

/* If `stem[0..*n)` ends in `_name` for a name of `names`, strips it and
 * returns the name. */
static const char *strip_suffix(const char *stem, size_t *n, const char *const *names)
{
    for (int i = 0; names[i]; i++) {
        size_t m = strlen(names[i]);
        if (*n > m + 1 && stem[*n - m - 1] == '_' && memcmp(stem + *n - m, names[i], m) == 0) {
            *n -= m + 1;
            return names[i];
        }
    }
    return NULL;
}

/* Whether a `.bhop` file belongs to the module (10.6, 10.7): test files are
 * included only in `bhopc test` mode, and any target suffix must match host. */
bool target_host_includes_source(const char *name, bool include_tests)
{
    size_t n = strlen(name);
    if (n <= 5 || !has_suffix(name, n, ".bhop"))
        return false;
    n -= 5;
    if (has_suffix(name, n, "_test")) {
        if (!include_tests)
            return false;
        n -= 5;
    }
    const char *arch = strip_suffix(name, &n, arch_names);
    if (arch && !host_arch(arch))
        return false;
    const char *os = strip_suffix(name, &n, os_names);
    return !os || host_os(os);
}
