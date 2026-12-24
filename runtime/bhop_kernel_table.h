#ifndef BHOP_KERNEL_TABLE_H
#define BHOP_KERNEL_TABLE_H

#include <stddef.h>
#include <stdint.h>

enum {
    BHOP_MAP_NONE,
    BHOP_MAP_U32,
    BHOP_MAP_F32,
    BHOP_SLICE_F32,
    BHOP_SLICE_32  /* slices of f32, u32 or i32 */
};

enum {
    BHOP_KTARGET_FLAG_NONE       = 0,
    BHOP_KTARGET_FLAG_ARCH_EXACT = 1u << 0, /* Exact device architecture only (e.g. sm_90a, sm_100a). */
};

/* Embedded device payload descriptor, shared by the table and package drivers. */
typedef struct {
    const char *name, *target, *source;
    size_t source_len;
    uint32_t grid_dims, num_buffers, args_size;
    uint32_t max_group_invocations; /* Zero means no extra compiler-imposed limit. */
    uint32_t map_scalar;
    uint32_t target_version; /* Architecture floor (e.g. 80/89/120 for PTX, 301 for Metal 3.1; 0 = generic). */
    uint32_t target_flags;   /* BHOP_KTARGET_FLAG_* */
} BhopKernelEntry;
#endif
