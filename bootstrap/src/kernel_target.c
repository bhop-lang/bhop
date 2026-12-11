/* Extensible kernel target registry and generic `bhop_kernel_table()` emitter. */
#include "kernel_target.h"
#include "msl_emit.h"
#include "ane_emit.h"
#include "ptx_emit.h"

#include <stdlib.h>
#include <string.h>
#if defined(__linux__)
#include <dlfcn.h>
#endif

static bool always_supported(const TargetSpec *tgt)
{
    (void)tgt;
    return true;
}

static bool macos_only(const TargetSpec *tgt)
{
    return tgt && tgt->os == BHOP_OS_MACOS;
}

static bool ane_backend_emit(Compiler *c, const KirProgram *kp, const KirBody *b,
                             KernelTargetVersion tv, EmittedKernel *out, char *reason, size_t reason_cap)
{
    (void)tv;
    char *ir = NULL;
    size_t ir_len = 0;
    if (!ane_emit_kernel(c, kp, b, &ir, &ir_len, reason, reason_cap))
        return false;
    const Decl *dp = decl_get(c, b->fn);
    out->name = sym_text(&c->names, dp->name);
    out->target = "ane";
    out->source = ir;
    out->source_len = ir_len;
    out->grid_dims = 0;
    out->num_buffers = b->nparams;
    out->args_size = 0;
    out->max_group_invocations = 0;
    out->map_scalar = BHOP_MAP_F32;
    out->target_version = 0;
    out->target_flags = 0;
    return true;
}

static const KernelBackend KERNEL_BACKENDS[] = {
    { "cpu",   KTARGET_CPU,   false, always_supported, NULL },
    { "metal", KTARGET_METAL, true,  macos_only,       msl_emit_kernel },
    { "ane",   KTARGET_ANE,   true,  macos_only,       ane_backend_emit },
    { "ptx",   KTARGET_PTX,   true,  always_supported, ptx_emit_kernel },
    { "d3d12", KTARGET_D3D12, true,  always_supported, hlsl_emit_kernel },
};

static const size_t N_KERNEL_BACKENDS = sizeof KERNEL_BACKENDS / sizeof KERNEL_BACKENDS[0];

const KernelBackend *kernel_target_find(const char *name, size_t len)
{
    if (!name || len == 0)
        return NULL;
    for (size_t i = 0; i < N_KERNEL_BACKENDS; i++) {
        if (strlen(KERNEL_BACKENDS[i].name) == len &&
            strncmp(KERNEL_BACKENDS[i].name, name, len) == 0)
            return &KERNEL_BACKENDS[i];
    }
    return NULL;
}

uint32_t kernel_target_device_mask(void)
{
    uint32_t mask = 0;
    for (size_t i = 0; i < N_KERNEL_BACKENDS; i++) {
        if (KERNEL_BACKENDS[i].is_device)
            mask |= KERNEL_BACKENDS[i].bit;
    }
    return mask;
}

static void ktarget_add_ver(KernelTargetVersion *arr, uint32_t *n, KernelTargetVersion tv)
{
    for (uint32_t i = 0; i < *n; i++) {
        if (arr[i].version == tv.version && arr[i].flags == tv.flags)
            return;
    }
    if (*n < KTARGET_MAX_VERSIONS)
        arr[(*n)++] = tv;
}

static bool parse_uint_range(const char *p, size_t len, uint32_t lo, uint32_t hi, uint32_t *out)
{
    if (len == 0 || len > 5) return false;
    uint32_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (p[i] < '0' || p[i] > '9') return false;
        v = v * 10u + (uint32_t)(p[i] - '0');
    }
    if (v < lo || v > hi) return false;
    *out = v;
    return true;
}

static bool detect_native_ptx_versions(KernelTargetSet *dst, char *err, size_t err_sz)
{
#if defined(__linux__)
    void *lib = dlopen("libcuda.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) {
        snprintf(err, err_sz, "ptx:native requested but libcuda.so.1 could not be loaded");
        return false;
    }
    typedef int (*InitFn)(unsigned);
    typedef int (*CountFn)(int *);
    typedef int (*GetFn)(int *, int);
    typedef int (*AttrFn)(int *, int, int);
    InitFn cu_init = (InitFn)dlsym(lib, "cuInit");
    CountFn cu_count = (CountFn)dlsym(lib, "cuDeviceGetCount");
    GetFn cu_get = (GetFn)dlsym(lib, "cuDeviceGet");
    AttrFn cu_attr = (AttrFn)dlsym(lib, "cuDeviceGetAttribute");
    int count = 0;
    uint32_t added = 0;
    if (cu_init && cu_count && cu_get && cu_attr && cu_init(0) == 0 && cu_count(&count) == 0 && count > 0) {
        for (int i = 0; i < count; i++) {
            int dev = 0, maj = 0, min = 0;
            if (cu_get(&dev, i) == 0 &&
                cu_attr(&maj, 75 /* COMPUTE_CAPABILITY_MAJOR */, dev) == 0 &&
                cu_attr(&min, 76 /* COMPUTE_CAPABILITY_MINOR */, dev) == 0 &&
                maj > 0) {
                uint32_t sm = (uint32_t)(maj * 10 + min);
                ktarget_add_ver(dst->ptx_versions, &dst->n_ptx_versions,
                                (KernelTargetVersion){ sm, BHOP_KTARGET_FLAG_NONE });
                added++;
            }
        }
    }
    dlclose(lib);
    if (added == 0) {
        snprintf(err, err_sz, "ptx:native requested but no CUDA GPU was detected");
        return false;
    }
    return true;
#else
    (void)dst;
    snprintf(err, err_sz, "ptx:native is only supported on Linux hosts with CUDA");
    return false;
#endif
}

static bool parse_one_version(uint32_t bit, const char *tok, size_t len,
                              KernelTargetSet *dst, KernelTargetVersion *single_out,
                              char *err, size_t err_sz)
{
    if (len == 0) {
        snprintf(err, err_sz, "empty version in kernel target specification");
        return false;
    }
    if (kernel_target_find(tok, len) != NULL) {
        snprintf(err, err_sz, "cannot mix kernel backends in one --kernel-target (found '%.*s'); pass --kernel-target multiple times",
                 (int)len, tok);
        return false;
    }
    if (bit == KTARGET_PTX) {
        if (len == 6 && strncmp(tok, "native", 6) == 0) {
            if (!dst) {
                snprintf(err, err_sz, "ptx:native is not allowed on a per-kernel manifest declaration");
                return false;
            }
            return detect_native_ptx_versions(dst, err, err_sz);
        }
        if (len < 5 || strncmp(tok, "sm_", 3) != 0) {
            snprintf(err, err_sz, "invalid PTX target '%.*s' (expected sm_75, sm_80, sm_86, sm_89, sm_90, sm_100, sm_120, or native)",
                     (int)len, tok);
            return false;
        }
        uint32_t flags = BHOP_KTARGET_FLAG_NONE;
        size_t num_len = len - 3;
        if (tok[len - 1] == 'a') {
            flags |= BHOP_KTARGET_FLAG_ARCH_EXACT;
            num_len--;
        }
        uint32_t sm = 0;
        if (!parse_uint_range(tok + 3, num_len, 75, 200, &sm)) {
            snprintf(err, err_sz, "invalid PTX compute capability '%.*s' (expected sm_75..sm_200)",
                     (int)len, tok);
            return false;
        }
        KernelTargetVersion tv = { sm, flags };
        if (dst) ktarget_add_ver(dst->ptx_versions, &dst->n_ptx_versions, tv);
        if (single_out) *single_out = tv;
        return true;
    }
    if (bit == KTARGET_METAL) {
        const char *dot = memchr(tok, '.', len);
        uint32_t maj = 0, min = 0;
        if (!dot ||
            !parse_uint_range(tok, (size_t)(dot - tok), 2, 9, &maj) ||
            !parse_uint_range(dot + 1, len - (size_t)(dot - tok) - 1, 0, 99, &min)) {
            snprintf(err, err_sz, "invalid Metal version '%.*s' (expected <major>.<minor>, e.g. 3.1)",
                     (int)len, tok);
            return false;
        }
        KernelTargetVersion tv = { maj * 100u + min, BHOP_KTARGET_FLAG_NONE };
        if (dst) ktarget_add_ver(dst->metal_versions, &dst->n_metal_versions, tv);
        if (single_out) *single_out = tv;
        return true;
    }
    if (bit == KTARGET_D3D12) {
        /* sm_6_0, sm_6_6, ... */
        if (len < 6 || strncmp(tok, "sm_", 3) != 0) {
            snprintf(err, err_sz, "invalid D3D12 shader model '%.*s' (expected sm_<major>_<minor>, e.g. sm_6_6)",
                     (int)len, tok);
            return false;
        }
        const char *us = memchr(tok + 3, '_', len - 3);
        uint32_t maj = 0, min = 0;
        if (!us ||
            !parse_uint_range(tok + 3, (size_t)(us - (tok + 3)), 5, 9, &maj) ||
            !parse_uint_range(us + 1, len - (size_t)(us - tok) - 1, 0, 9, &min)) {
            snprintf(err, err_sz, "invalid D3D12 shader model '%.*s' (expected sm_<major>_<minor>, e.g. sm_6_6)",
                     (int)len, tok);
            return false;
        }
        KernelTargetVersion tv = { maj * 10u + min, BHOP_KTARGET_FLAG_NONE };
        if (dst) ktarget_add_ver(dst->d3d12_versions, &dst->n_d3d12_versions, tv);
        if (single_out) *single_out = tv;
        return true;
    }
    snprintf(err, err_sz, "kernel target does not accept version '%.*s'", (int)len, tok);
    return false;
}

bool kernel_target_parse_spec(const char *spec, size_t len, KernelTargetSet *dst,
                              char *err, size_t err_sz)
{
    while (len > 0 && (*spec == ' ' || *spec == '\t')) { spec++; len--; }
    while (len > 0 && (spec[len - 1] == ' ' || spec[len - 1] == '\t')) len--;
    if (len == 0) {
        snprintf(err, err_sz, "empty kernel-target specification");
        return false;
    }
    const char *colon = memchr(spec, ':', len);
    if (!colon) {
        if (memchr(spec, ',', len) != NULL) {
            snprintf(err, err_sz, "cannot mix kernel backends in one --kernel-target ('%.*s'); pass --kernel-target multiple times",
                     (int)len, spec);
            return false;
        }
        const KernelBackend *kb = kernel_target_find(spec, len);
        if (!kb) {
            snprintf(err, err_sz, "unknown kernel target '%.*s'", (int)len, spec);
            return false;
        }
        dst->mask |= kb->bit;
        if (kb->bit == KTARGET_PTX && dst->n_ptx_versions == 0) {
            ktarget_add_ver(dst->ptx_versions, &dst->n_ptx_versions,
                            (KernelTargetVersion){ KTARGET_PTX_DEFAULT_SM, BHOP_KTARGET_FLAG_NONE });
        }
        return true;
    }

    size_t blen = (size_t)(colon - spec);
    const KernelBackend *kb = kernel_target_find(spec, blen);
    if (!kb) {
        snprintf(err, err_sz, "unknown kernel target '%.*s'", (int)blen, spec);
        return false;
    }
    const char *vlist = colon + 1;
    size_t vlen = len - blen - 1;
    if (vlen == 0) {
        snprintf(err, err_sz, "empty version list after '%.*s:'", (int)blen, spec);
        return false;
    }
    if (memchr(vlist, ':', vlen) != NULL) {
        snprintf(err, err_sz, "cannot mix kernel backends in one --kernel-target ('%.*s'); pass --kernel-target multiple times",
                 (int)len, spec);
        return false;
    }
    const char *p = vlist;
    const char *end = vlist + vlen;
    while (p < end) {
        const char *comma = memchr(p, ',', (size_t)(end - p));
        size_t tlen = comma ? (size_t)(comma - p) : (size_t)(end - p);
        while (tlen > 0 && (*p == ' ' || *p == '\t')) { p++; tlen--; }
        while (tlen > 0 && (p[tlen - 1] == ' ' || p[tlen - 1] == '\t')) tlen--;
        if (!parse_one_version(kb->bit, p, tlen, dst, NULL, err, err_sz))
            return false;
        p = comma ? comma + 1 : end;
    }
    dst->mask |= kb->bit;
    return true;
}

bool kernel_target_parse_manifest_single(const char *spec, size_t len, uint32_t *out_bit,
                                         KernelTargetVersion *out_ver, char *err, size_t err_sz)
{
    *out_bit = 0;
    *out_ver = (KernelTargetVersion){ 0, 0 };
    const char *colon = memchr(spec, ':', len);
    if (!colon) {
        const KernelBackend *kb = kernel_target_find(spec, len);
        if (!kb) {
            snprintf(err, err_sz, "unknown kernel target '%.*s'", (int)len, spec);
            return false;
        }
        *out_bit = kb->bit;
        return true;
    }
    size_t blen = (size_t)(colon - spec);
    const KernelBackend *kb = kernel_target_find(spec, blen);
    if (!kb) {
        snprintf(err, err_sz, "unknown kernel target '%.*s'", (int)blen, spec);
        return false;
    }
    const char *v = colon + 1;
    size_t vlen = len - blen - 1;
    if (memchr(v, ',', vlen) != NULL || memchr(v, ':', vlen) != NULL) {
        snprintf(err, err_sz, "manifest `kernel` directive accepts a single version floor, got '%.*s'",
                 (int)len, spec);
        return false;
    }
    if (!parse_one_version(kb->bit, v, vlen, NULL, out_ver, err, err_sz))
        return false;
    *out_bit = kb->bit;
    return true;
}

void kernel_target_set_merge(KernelTargetSet *dst, const KernelTargetSet *src)
{
    if (!src) return;
    dst->mask |= src->mask;
    for (uint32_t i = 0; i < src->n_ptx_versions; i++)
        ktarget_add_ver(dst->ptx_versions, &dst->n_ptx_versions, src->ptx_versions[i]);
    for (uint32_t i = 0; i < src->n_metal_versions; i++)
        ktarget_add_ver(dst->metal_versions, &dst->n_metal_versions, src->metal_versions[i]);
    for (uint32_t i = 0; i < src->n_d3d12_versions; i++)
        ktarget_add_ver(dst->d3d12_versions, &dst->n_d3d12_versions, src->d3d12_versions[i]);
}

bool kernel_plan_needs_device(const KernelPlan *plan)
{
    if (!plan)
        return false;
    uint32_t dmask = kernel_target_device_mask();
    if (plan->global_targets.mask & dmask)
        return true;
    for (size_t i = 0; i < plan->n_dir_targets; i++) {
        if (plan->dir_targets[i].targets.mask & dmask)
            return true;
    }
    for (size_t i = 0; i < plan->n_specs; i++) {
        if (plan->specs[i].targets & dmask)
            return true;
    }
    return false;
}

static void emit_c_escaped_bytes(FILE *out, const char *s, size_t n)
{
    fputc('"', out);
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch == '\\') fputs("\\\\", out);
        else if (ch == '"') fputs("\\\"", out);
        else if (ch == '\n') fputs("\\n\"\n\"", out);
        else if (ch == '\r') fputs("\\r", out);
        else if (ch == '\t') fputs("\\t", out);
        else if (ch >= 32 && ch < 127) fputc((int)ch, out);
        else fprintf(out, "\\x%02x", ch);
    }
    fputc('"', out);
}

static bool dir_matches(const char *a, const char *b)
{
    if (!a) a = ".";
    if (!b) b = ".";
    return strcmp(a, b) == 0;
}

static bool plan_mod_has_explicit_target(const KernelPlan *plan, const char *mod_dir, uint32_t tgt)
{
    if (!plan) return false;
    for (size_t i = 0; i < plan->n_specs; i++) {
        if ((plan->specs[i].targets & tgt) && dir_matches(plan->specs[i].mod_dir, mod_dir))
            return true;
    }
    return false;
}

static bool plan_mod_has_all_target(const KernelPlan *plan, const char *mod_dir, uint32_t tgt)
{
    if (!plan) return false;
    for (size_t i = 0; i < plan->n_dir_targets; i++) {
        if ((plan->dir_targets[i].targets.mask & tgt) && dir_matches(plan->dir_targets[i].mod_dir, mod_dir))
            return true;
    }
    return false;
}

static bool plan_wants_kernel(const KernelPlan *plan, const char *mod_dir, const char *kname,
                              uint32_t tgt, bool *is_explicit, KernelTargetVersion *min_ver)
{
    *is_explicit = false;
    *min_ver = (KernelTargetVersion){ 0, 0 };
    if (!plan) return (tgt == KTARGET_METAL);
    if (plan_mod_has_explicit_target(plan, mod_dir, tgt)) {
        for (size_t i = 0; i < plan->n_specs; i++) {
            if ((plan->specs[i].targets & tgt) &&
                dir_matches(plan->specs[i].mod_dir, mod_dir) &&
                strcmp(plan->specs[i].name, kname) == 0) {
                *is_explicit = true;
                *min_ver = plan->specs[i].min_ver;
                return true;
            }
        }
        return false;
    }
    if (plan_mod_has_all_target(plan, mod_dir, tgt))
        return true;
    return (plan->global_targets.mask & tgt) != 0;
}

static uint32_t plan_versions_for(const KernelPlan *plan, const char *mod_dir, uint32_t tgt,
                                  KernelTargetVersion spec_min_ver,
                                  KernelTargetVersion out[KTARGET_MAX_VERSIONS])
{
    uint32_t n = 0;
    const KernelTargetSet *src = NULL;
    if (plan) {
        if (tgt == KTARGET_PTX && plan->global_targets.n_ptx_versions > 0)
            src = &plan->global_targets;
        else if (tgt == KTARGET_METAL && plan->global_targets.n_metal_versions > 0)
            src = &plan->global_targets;
        else if (tgt == KTARGET_D3D12 && plan->global_targets.n_d3d12_versions > 0)
            src = &plan->global_targets;
        if (!src) {
            for (size_t i = 0; i < plan->n_dir_targets; i++) {
                if (!dir_matches(plan->dir_targets[i].mod_dir, mod_dir))
                    continue;
                const KernelTargetSet *ds = &plan->dir_targets[i].targets;
                if ((tgt == KTARGET_PTX && ds->n_ptx_versions > 0) ||
                    (tgt == KTARGET_METAL && ds->n_metal_versions > 0) ||
                    (tgt == KTARGET_D3D12 && ds->n_d3d12_versions > 0)) {
                    src = ds;
                    break;
                }
            }
        }
    }
    if (src) {
        const KernelTargetVersion *vs = (tgt == KTARGET_PTX) ? src->ptx_versions
                                      : (tgt == KTARGET_METAL) ? src->metal_versions
                                      : src->d3d12_versions;
        uint32_t nv = (tgt == KTARGET_PTX) ? src->n_ptx_versions
                    : (tgt == KTARGET_METAL) ? src->n_metal_versions
                    : src->n_d3d12_versions;
        for (uint32_t i = 0; i < nv; i++) {
            if (spec_min_ver.version > 0 && vs[i].version < spec_min_ver.version)
                continue;
            ktarget_add_ver(out, &n, vs[i]);
        }
        return n;
    }
    /* No explicit target versions on CLI or dir manifest: use spec floor or backend default. */
    if (spec_min_ver.version > 0) {
        out[0] = spec_min_ver;
        return 1;
    }
    if (tgt == KTARGET_PTX) {
        out[0] = (KernelTargetVersion){ KTARGET_PTX_DEFAULT_SM, BHOP_KTARGET_FLAG_NONE };
        return 1;
    }
    out[0] = (KernelTargetVersion){ 0, BHOP_KTARGET_FLAG_NONE };
    return 1;
}

static const char *kernel_target_name_of_bit(uint32_t bit)
{
    for (size_t i = 0; i < N_KERNEL_BACKENDS; i++) {
        if (KERNEL_BACKENDS[i].bit & bit)
            return KERNEL_BACKENDS[i].name;
    }
    return "unknown";
}

bool kernel_emit_table_c(Compiler *c, const KirProgram *kp, const KernelPlan *plan, FILE *out)
{
    EmittedKernel *list = NULL;
    size_t count = 0, cap = 0;
    bool had_error = false;

    bool *spec_hit = NULL;
    if (plan && plan->n_specs > 0)
        spec_hit = calloc(plan->n_specs, sizeof *spec_hit);

    for (uint32_t i = 0; i < kp->bodies.len; i++) {
        const KirBody *b = kp->bodies.items[i];
        if (!b->fn) continue;
        const Decl *dp = decl_get(c, b->fn);
        const Module *mod = c->prog->modules.items[dp->module];
        const char *mod_dir = (mod && mod->dir) ? mod->dir : ".";
        const char *kname = sym_text(&c->names, dp->name);

        for (size_t bi = 0; bi < N_KERNEL_BACKENDS; bi++) {
            const KernelBackend *kb = &KERNEL_BACKENDS[bi];
            if (!kb->is_device || !kb->emit_kernel)
                continue;

            bool is_exp = false;
            KernelTargetVersion spec_min_ver = { 0, 0 };
            if (!plan_wants_kernel(plan, mod_dir, kname, kb->bit, &is_exp, &spec_min_ver))
                continue;

            KernelTargetVersion vers[KTARGET_MAX_VERSIONS];
            uint32_t nvers = plan_versions_for(plan, mod_dir, kb->bit, spec_min_ver, vers);
            if (nvers == 0) {
                /* All requested target versions are below this kernel's declared manifest floor. */
                if (plan && spec_hit) {
                    for (size_t s = 0; s < plan->n_specs; s++) {
                        if ((plan->specs[s].targets & kb->bit) &&
                            dir_matches(plan->specs[s].mod_dir, mod_dir) &&
                            strcmp(plan->specs[s].name, kname) == 0)
                            spec_hit[s] = true;
                    }
                }
                continue;
            }

            for (uint32_t vi = 0; vi < nvers; vi++) {
                EmittedKernel ek = { 0 };
                char reason[256] = { 0 };
                if (kb->emit_kernel(c, kp, b, vers[vi], &ek, reason, sizeof reason)) {
                    if (ek.target_version == 0)
                        ek.target_version = vers[vi].version;
                    if (ek.target_flags == 0)
                        ek.target_flags = vers[vi].flags;
                    if (count == cap) {
                        cap = cap ? cap * 2 : 8;
                        list = realloc(list, cap * sizeof *list);
                    }
                    list[count++] = ek;
                    if (plan && spec_hit) {
                        for (size_t s = 0; s < plan->n_specs; s++) {
                            if ((plan->specs[s].targets & kb->bit) &&
                                dir_matches(plan->specs[s].mod_dir, mod_dir) &&
                                strcmp(plan->specs[s].name, kname) == 0)
                                spec_hit[s] = true;
                        }
                    }
                } else if (strncmp(reason, "version:", 8) == 0) {
                    fprintf(stderr,
                            "bhopc: error[kernel-target-version]: kernel '%s': %s\n",
                            kname, reason + 8);
                    had_error = true;
                    if (plan && spec_hit) {
                        for (size_t s = 0; s < plan->n_specs; s++) {
                            if ((plan->specs[s].targets & kb->bit) &&
                                dir_matches(plan->specs[s].mod_dir, mod_dir) &&
                                strcmp(plan->specs[s].name, kname) == 0)
                                spec_hit[s] = true;
                        }
                    }
                } else if (is_exp && reason[0]) {
                    fprintf(stderr,
                            "bhopc: error[kernel-target-unsupported]: kernel '%s' cannot target '%s': %s\n",
                            kname, kb->name, reason);
                    had_error = true;
                    if (plan && spec_hit) {
                        for (size_t s = 0; s < plan->n_specs; s++) {
                            if ((plan->specs[s].targets & kb->bit) &&
                                dir_matches(plan->specs[s].mod_dir, mod_dir) &&
                                strcmp(plan->specs[s].name, kname) == 0)
                                spec_hit[s] = true;
                        }
                    }
                }
            }
        }
    }

    /* Validate that every explicitly declared manifest kernel was found and compiled. */
    uint32_t dmask = kernel_target_device_mask();
    if (plan && spec_hit) {
        for (size_t s = 0; s < plan->n_specs; s++) {
            uint32_t dtgt = plan->specs[s].targets & dmask;
            if (dtgt && !spec_hit[s]) {
                fprintf(stderr,
                        "bhopc: error[manifest-kernel]: kernel '%s' declared for target '%s' in %s/bhop.manifest was not found or is not eligible\n",
                        plan->specs[s].name, kernel_target_name_of_bit(dtgt), plan->specs[s].mod_dir);
                had_error = true;
            }
        }
    }
    free(spec_hit);
    if (had_error) {
        for (size_t i = 0; i < count; i++)
            free(list[i].source);
        free(list);
        return false;
    }

    fputs("#include \"bhop_kernel_table.h\"\n\n", out);

    for (size_t i = 0; i < count; i++) {
        fprintf(out, "static const char bhop_ksrc_%zu[] =\n", i);
        emit_c_escaped_bytes(out, list[i].source, list[i].source_len);
        fputs(";\n\n", out);
    }

    if (count > 0) {
        fputs("#ifdef _WIN32\n#pragma comment(linker, \"/include:bhop_kernel_table\")\n#endif\n", out);
        fputs("static const BhopKernelEntry bhop_kernel_entries[] = {\n", out);
        for (size_t i = 0; i < count; i++) {
            fprintf(out, "    { \"%s\", \"%s\", bhop_ksrc_%zu, %zuu, %uu, %uu, %uu, %uu, %uu, %uu, %uu },\n",
                    list[i].name, list[i].target, i, list[i].source_len,
                    list[i].grid_dims, list[i].num_buffers, list[i].args_size,
                    list[i].max_group_invocations, list[i].map_scalar,
                    list[i].target_version, list[i].target_flags);
        }
        fputs("};\n\n", out);
        fprintf(out,
                "const BhopKernelEntry *bhop_kernel_table(size_t *out_count)\n"
                "{\n"
                "    if (out_count) *out_count = %zuu;\n"
                "    return bhop_kernel_entries;\n"
                "}\n", count);
    } else {
        fputs("const BhopKernelEntry *bhop_kernel_table(size_t *out_count)\n"
              "{\n"
              "    if (out_count) *out_count = 0;\n"
              "    return NULL;\n"
              "}\n", out);
    }

    for (size_t i = 0; i < count; i++)
        free(list[i].source);
    free(list);
    return true;
}
