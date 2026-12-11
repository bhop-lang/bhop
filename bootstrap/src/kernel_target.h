/* Extensible kernel target registry (`--kernel-target=...` and `bhop.manifest`).
 *
 * Decouples kernel target selection, manifest planning, and `bhop_kernel_table()`
 * emission from individual device emitters (Metal/MSL, ANE, future Vulkan/CUDA/etc.). */
#ifndef BHOPC_KERNEL_TARGET_H
#define BHOPC_KERNEL_TARGET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "../../runtime/bhop_kernel_table.h"
#include "kir.h"
#include "target.h"

enum {
    KTARGET_CPU   = 1u << 0,
    KTARGET_METAL = 1u << 1,
    KTARGET_ANE   = 1u << 2,
    KTARGET_PTX   = 1u << 3,
    KTARGET_D3D12 = 1u << 4,
};

#define KTARGET_MAX_VERSIONS 8
#define KTARGET_PTX_DEFAULT_SM 80u /* Ampere floor (runs on RTX 3090 sm_86 and newer) */

typedef struct KernelTargetVersion {
    uint32_t version; /* PTX: 75/80/86/89/90/100/120; Metal: 300/301/302; D3D12: 60/66; 0 = default */
    uint32_t flags;   /* BHOP_KTARGET_FLAG_* */
} KernelTargetVersion;

typedef struct KernelTargetSet {
    uint32_t mask; /* KTARGET_* bitmask of enabled backends */
    KernelTargetVersion ptx_versions[KTARGET_MAX_VERSIONS];
    uint32_t n_ptx_versions;
    KernelTargetVersion metal_versions[KTARGET_MAX_VERSIONS];
    uint32_t n_metal_versions;
    KernelTargetVersion d3d12_versions[KTARGET_MAX_VERSIONS];
    uint32_t n_d3d12_versions;
} KernelTargetSet;

typedef struct EmittedKernel {
    const char *name;
    const char *target;     /* target name string stored in BhopKernelEntry.target */
    char *source;           /* malloc'd source/IR payload; freed by table emitter */
    size_t source_len;
    uint32_t grid_dims;
    uint32_t num_buffers;
    uint32_t args_size;
    uint32_t max_group_invocations; /* Zero when only the device/pipeline limits apply. */
    uint32_t map_scalar;
    uint32_t target_version;
    uint32_t target_flags;
} EmittedKernel;

bool hlsl_emit_kernel(Compiler *c, const KirProgram *kp, const KirBody *b,
                      KernelTargetVersion tv, EmittedKernel *out, char *reason, size_t cap);

typedef struct KernelBackend {
    const char *name;       /* CLI / manifest token: "cpu", "metal", "ane", ... */
    uint32_t bit;           /* KTARGET_* bit */
    bool is_device;         /* false for CPU fallback, true for offloaded device targets */
    bool (*supported_on)(const TargetSpec *tgt);
    bool (*emit_kernel)(Compiler *c, const KirProgram *kp, const KirBody *b,
                        KernelTargetVersion tv, EmittedKernel *out, char *reason, size_t reason_cap);
} KernelBackend;

typedef struct KernelDirTarget {
    const char *mod_dir;    /* module directory declaring `kernel-target <targets>` */
    KernelTargetSet targets;
} KernelDirTarget;

typedef struct KernelSpec {
    const char *mod_dir;    /* module directory declaring `kernel <target> <name>...` */
    const char *name;       /* kernel fn name */
    uint32_t targets;       /* KTARGET_* bitmask */
    KernelTargetVersion min_ver; /* Optional minimum target floor from `kernel ptx:sm_89 ...` */
} KernelSpec;

typedef struct KernelPlan {
    KernelTargetSet global_targets;     /* from CLI `--kernel-target=...` (default KTARGET_CPU) */
    const KernelDirTarget *dir_targets; /* modules declaring `kernel-target ...` */
    size_t n_dir_targets;
    const KernelSpec *specs;            /* modules declaring `kernel <target> <name>...` */
    size_t n_specs;
} KernelPlan;

/* Looks up a registered kernel target by name (`len` bytes). Returns NULL if unknown. */
const KernelBackend *kernel_target_find(const char *name, size_t len);

/* Parses a single `--kernel-target` / `kernel-target` spec such as `"ptx"`,
 * `"ptx:sm_80,sm_89,sm_120"`, `"ptx:native"`, or `"metal:3.1"`, merging it into `dst`.
 * Mixing different backends in one spec is rejected with an error message in `err`. */
bool kernel_target_parse_spec(const char *spec, size_t len, KernelTargetSet *dst,
                              char *err, size_t err_sz);

/* Parses a single manifest `kernel <target[:ver]>` token (e.g. `"ptx"` or `"ptx:sm_89"`). */
bool kernel_target_parse_manifest_single(const char *spec, size_t len, uint32_t *out_bit,
                                         KernelTargetVersion *out_ver, char *err, size_t err_sz);

/* Merges `src` into `dst` (unions backend masks and deduplicates target versions). */
void kernel_target_set_merge(KernelTargetSet *dst, const KernelTargetSet *src);

/* Returns the bitmask of all registered device (non-CPU) kernel targets. */
uint32_t kernel_target_device_mask(void);

/* True if `plan` requests any device (non-CPU) kernel emission. */
bool kernel_plan_needs_device(const KernelPlan *plan);

/* Emits a C source file defining `bhop_kernel_table()` with compiled device
 * kernel payloads for all device targets selected by `plan`.
 * Returns false (and prints an error to stderr) if an explicitly declared
 * manifest kernel was not found or could not be compiled. */
bool kernel_emit_table_c(Compiler *c, const KirProgram *kp, const KernelPlan *plan, FILE *out);

#endif
