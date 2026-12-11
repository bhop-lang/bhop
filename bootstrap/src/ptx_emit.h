#ifndef BHOPC_PTX_EMIT_H
#define BHOPC_PTX_EMIT_H
#include "kernel_target.h"

bool ptx_emit_kernel(Compiler *c, const KirProgram *kp, const KirBody *body,
                     KernelTargetVersion tv, EmittedKernel *out, char *reason, size_t reason_cap);
#endif
