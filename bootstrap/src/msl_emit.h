/* Metal Shading Language (MSL) kernel emitter (`--kernel-target=metal` and
 * `bhop.manifest` kernel declarations).
 *
 * Lowers a BunnyHopper `kernel fn` KIR body (and its transitive `kernel fn`
 * callees) into a self-contained MSL compute shader for `bhop_kernel_table()`. */
#ifndef BHOPC_MSL_EMIT_H
#define BHOPC_MSL_EMIT_H

#include "kernel_target.h"

/* Lowers `b` into an MSL compute shader payload in `out`.
 * Returns false if `b` is not an eligible Metal entry kernel. */
bool msl_emit_kernel(Compiler *c, const KirProgram *kp, const KirBody *b,
                     KernelTargetVersion tv, EmittedKernel *out, char *reason, size_t reason_cap);

#endif
