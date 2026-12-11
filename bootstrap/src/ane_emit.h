/* Apple Neural Engine (ANE / NPU) KIR validator and graph emitter.
 *
 * Validates that a `kernel fn` fits the static straight-line tensor-graph subset
 * supported by Apple's Neural Engine (CoreML MIL) and lowers it to ANE_IR text
 * embedded in `bhop_kernel_table()` under target `"ane"`. */
#ifndef BHOPC_ANE_EMIT_H
#define BHOPC_ANE_EMIT_H

#include "kir.h"

/* Validates and lowers `b` to ANE_IR.
 * On success returns true and sets `*out_ir` (malloc'd) and `*out_len`.
 * On failure returns false and writes a human-readable diagnostic into `reason`. */
bool ane_emit_kernel(Compiler *c, const KirProgram *kp, const KirBody *b,
                     char **out_ir, size_t *out_len,
                     char *reason, size_t reason_cap);

#endif
