/* Target architecture, OS, ABI, object format, and CPU feature descriptors. */
#ifndef BHOPC_TARGET_H
#define BHOPC_TARGET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum TargetArch {
    TARGET_ARCH_AARCH64 = 0,
    TARGET_ARCH_X86_64,
} TargetArch;

typedef enum TargetOs {
    BHOP_OS_LINUX = 0,
    BHOP_OS_MACOS,
    BHOP_OS_WINDOWS,
} TargetOs;

typedef enum TargetObjFmt {
    TARGET_OBJ_ELF64 = 0,
    TARGET_OBJ_MACHO64,
    TARGET_OBJ_COFF,
} TargetObjFmt;

typedef enum TargetAbi {
    TARGET_ABI_AAPCS64_LINUX = 0,
    TARGET_ABI_AAPCS64_DARWIN,
    TARGET_ABI_SYSV_AMD64,
    TARGET_ABI_WINDOWS_ARM64,
    TARGET_ABI_WINDOWS_X64,
} TargetAbi;

enum {
    TARGET_CPUF_ARM64_FP16    = 1ULL << 0,
    TARGET_CPUF_ARM64_LSE     = 1ULL << 1,
    TARGET_CPUF_ARM64_DOTPROD = 1ULL << 2,
    TARGET_CPUF_ARM64_BF16    = 1ULL << 3,
    TARGET_CPUF_X86_SSE42     = 1ULL << 8,
    TARGET_CPUF_X86_AVX2      = 1ULL << 9,
    TARGET_CPUF_X86_FMA       = 1ULL << 10,
    TARGET_CPUF_X86_AVX512F   = 1ULL << 11,
};

typedef struct TargetSpec {
    const char *name;       /* canonical triple: "aarch64-linux", "aarch64-macos", "x86_64-linux" */
    const char *cpu_name;   /* optional --target-cpu name (NULL = architecture default) */
    const char *cc_cpu_flag;/* optional C compiler flag (e.g. "-march=x86-64-v3", "-mcpu=apple-m2") */
    TargetArch arch;
    TargetOs os;
    TargetObjFmt obj_fmt;
    TargetAbi abi;
    uint64_t cpu_features;  /* TARGET_CPUF_* bitmask */
    unsigned empty_record_size; /* minimum C record size in this ABI */
    bool sym_underscore;    /* true on Mach-O, false on ELF */
    bool pack_stack_args;   /* true on Darwin ARM64, false on Linux AAPCS64 (8-byte slots) */
    bool align_i128_reg_pair; /* true on Linux AAPCS64 (16B-aligned types use even x2n,x2n+1) */
    bool use_got_for_ext;   /* true on Linux ELF PIE for external symbol addresses */
    bool probe_stack_pages; /* touch each 4 KiB page during ARM64 frame allocation */
} TargetSpec;

/* Returns the built-in TargetSpec matching the host compiler environment. */
const TargetSpec *target_host(void);

/* Looks up a built-in TargetSpec by name (e.g. "aarch64-linux", "arm64-macos",
 * "x86_64-linux"). Returns NULL if unknown. */
const TargetSpec *target_find(const char *name);

/* Applies a `--target-cpu` level (e.g. "x86-64-v3", "armv8.6", "apple-m2", "native")
 * onto `base`, writing the resolved TargetSpec into `out`. Returns false and fills
 * `err` if `cpu` is unknown or incompatible with `base->arch`. */
bool target_resolve_cpu(const TargetSpec *base, const char *cpu, TargetSpec *out,
                        char *err, size_t err_sz);

/* Module source selection by filename, including platform and test suffixes (10.7). */
bool target_host_includes_source(const char *name, bool include_tests);

/* True when `tgt` matches the host OS and architecture. */
bool target_is_host(const TargetSpec *tgt);

const char *target_os_name(TargetOs os);
const char *target_arch_name(TargetArch arch);

#endif
