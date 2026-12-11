/* Embed HLSL for scalar maps and indexed f32 kernels. The host chooses
 * the physical workgroup shape when preparing a pipeline. */
#include "kernel_target.h"
#include "check_internal.h"
#include "platform.h"
#include <stdlib.h>
#include <string.h>

static bool place(FILE *f, const KirBody *b, KirPlace q)
{
    if (q.base_kind != KB_LOCAL) return false;
    if (!q.nproj) {
        fprintf(f, "v%u", q.base);
        return true;
    }
    const KirProj *index = &b->projs.items[q.first_proj];
    if (q.nproj != 1 || index->kind != KP_INDEX || q.base == 0 || q.base > b->nparams)
        return false;
    fprintf(f, "buf%u[(uint)v%u]", q.base, index->a);
    return true;
}

static bool operand(FILE *f, const KirBody *b, KirOperand op)
{
    if (op.kind == KO_CONST) {
        ConstValue v = b->consts.items[op.konst];
        if (op.type == TY_F32 && v.kind == CV_FLOAT) {
            float value = (float)v.f;
            uint32_t bits;
            memcpy(&bits, &value, sizeof bits);
            fprintf(f, "asfloat(0x%08xu)", bits);
            return true;
        }
        if (op.type == TY_BOOL && v.kind == CV_BOOL) {
            fputs(v.mag ? "true" : "false", f);
            return true;
        }
        if (op.type == TY_I32 && v.kind == CV_INT) {
            fprintf(f, "%s%u", v.neg ? "-" : "", (unsigned)v.mag);
            return true;
        }
        if (v.kind != CV_INT || v.neg) return false;
        if (op.type == TY_USIZE && b->locals.items[0].type == TY_VOID) {
            fprintf(f, "%lluull", (unsigned long long)v.mag);
            return true;
        }
        if (v.mag > UINT32_MAX) return false;
        fprintf(f, "%uu", (unsigned)v.mag);
        return true;
    }
    if ((op.kind != KO_COPY && op.kind != KO_MOVE))
        return false;
    return place(f, b, op.place);
}

static const char *binary(unsigned op)
{
    switch (op) {
    case BOP_ADD: case BOP_ADD_WRAP: return "+";
    case BOP_SUB: case BOP_SUB_WRAP: return "-";
    case BOP_MUL: case BOP_MUL_WRAP: return "*";
    case BOP_BIT_OR: return "|";
    case BOP_BIT_XOR: return "^";
    case BOP_BIT_AND: return "&";
    default: return NULL;
    }
}

static const char *reduction_name(unsigned op)
{
    switch (op) {
    case KG_WORKGROUP_SUM: return "sum";
    case KG_WORKGROUP_MAX: return "max";
    case KG_WORKGROUP_MIN: return "min";
    default: return NULL;
    }
}

static void emit_reduction(FILE *f, unsigned op)
{
    const char *name = reduction_name(op);
    fprintf(f, "KScalar group_%s(KScalar value, uint local) {\n"
               "  scratch[local] = value; GroupMemoryBarrierWithGroupSync();\n"
               "  for (uint n = TX*TY*TZ; n > 1; n = (n+1)/2) {\n"
               "    uint half_n = (n+1)/2;\n"
               "    if (local < n-half_n) {\n", name);
    if (op == KG_WORKGROUP_SUM)
        fputs("      scratch[local] += scratch[local+half_n];\n", f);
    else
        fprintf(f, "      scratch[local] = %s(scratch[local], scratch[local+half_n]);\n", name);
    fputs("    }\n    GroupMemoryBarrierWithGroupSync();\n  }\n"
          "  KScalar result = scratch[0]; GroupMemoryBarrierWithGroupSync(); return result; }\n", f);
}

static bool assign(Compiler *c, FILE *f, const KirBody *b, const KirStmt *s, unsigned slices)
{
    if (s->kind == KS_STORAGE_DEAD) return true;
    if (slices && s->kind == KS_CHECK_BOUNDS && s->nops == 2) {
        const KirOperand *args = &b->operands.items[s->first_op];
        fputs("if (", f);
        if (!operand(f, b, args[0])) return false;
        fputs(" >= ", f);
        if (!operand(f, b, args[1])) return false;
        fputs(") { InterlockedOr(status[0], 1); return; }\n", f);
        return true;
    }
    if (s->kind == KS_BARRIER && !slices) {
        fputs("GroupMemoryBarrierWithGroupSync();\n", f);
        return true;
    }
    if (s->kind != KS_ASSIGN || s->place.base_kind != KB_LOCAL)
        return false;
    KirRvalue rv = s->rv;
    if (!slices && s->place.type == TY_USIZE && rv.kind != KR_GPU_OP && rv.kind != KR_USE) return false;
    const KirOperand *args = rv.nops ? &b->operands.items[rv.first_op] : NULL;
    if (slices && rv.kind == KR_CAST && rv.nops == 1 && args[0].type == TY_F32 && rv.type == TY_I32) {
        fputs("if (!(", f);
        if (!operand(f, b, args[0])) return false;
        fputs(" >= -2147483648.0 && ", f);
        if (!operand(f, b, args[0])) return false;
        fputs(" < 2147483648.0)) { InterlockedOr(status[0], 2); return; }\n", f);
    }
    if (slices && rv.kind == KR_CAST && rv.nops == 1 && args[0].type == TY_I32 && rv.type == TY_USIZE) {
        fputs("if (", f);
        if (!operand(f, b, args[0])) return false;
        fputs(" < 0) { InterlockedOr(status[0], 2); return; }\n", f);
    }
    if (!place(f, b, s->place)) return false;
    fputs(" = ", f);
    if (rv.kind == KR_USE && rv.nops == 1) {
        if (!operand(f, b, args[0])) return false;
    } else if (slices && rv.kind == KR_LEN && rv.nops == 1) {
        KirPlace q = args[0].place;
        if (q.base_kind != KB_LOCAL || q.nproj || !q.base || q.base > slices) return false;
        fprintf(f, "word(%u)", q.base - 1);
    } else if (slices && rv.kind == KR_CAST && !rv.op && rv.nops == 1 &&
               ((rv.type == TY_F32 && (args[0].type == TY_I32 || args[0].type == TY_USIZE)) ||
                (rv.type == TY_I32 && args[0].type == TY_F32) ||
                (rv.type == TY_USIZE && args[0].type == TY_I32))) {
        fputs(rv.type == TY_F32 ? "float(" : rv.type == TY_I32 ? "int(" : "uint64_t(", f);
        if (!operand(f, b, args[0])) return false;
        fputc(')', f);
    } else if (slices && rv.kind == KR_CALL && rv.nops >= 2 && args[0].kind == KO_FN && rv.type == TY_F32) {
        const Decl *fn = decl_get(c, args[0].decl);
        const Module *module = c->prog->modules.items[fn->module];
        if (!module || !module->path || strcmp(sym_text(&c->names, module->path), "std/math")) return false;
        const char *name = sym_text(&c->names, fn->name);
        if (strcmp(name, "atan2") == 0) {
            if (rv.nops != 3) return false;
        } else if (rv.nops != 2 || (strcmp(name,"sqrt") && strcmp(name,"abs") && strcmp(name,"sin") &&
                                    strcmp(name,"cos") && strcmp(name,"exp"))) return false;
        fprintf(f, "%s(", name);
        for (unsigned i = 1; i < rv.nops; i++) {
            if (i > 1) fputc(',', f);
            if (args[i].type != TY_F32 || !operand(f, b, args[i])) return false;
        }
        fputc(')', f);
    } else if (slices && rv.kind == KR_BINARY && rv.op == BOP_REM && rv.type == TY_USIZE &&
               rv.nops == 2 && args[1].kind == KO_CONST && b->consts.items[args[1].konst].mag) {
        if (!operand(f, b, args[0])) return false;
        fputs(" % ", f);
        if (!operand(f, b, args[1])) return false;
    } else if (slices && rv.kind == KR_UNARY && rv.op == UOP_NEG && rv.nops == 1 && rv.type == TY_F32) {
        fputc('-', f);
        if (!operand(f, b, args[0])) return false;
    } else if (slices && rv.kind == KR_BINARY && rv.nops == 2 && !(rv.flags & KRF_TOTAL) &&
               ((rv.op == BOP_DIV && rv.type == TY_F32) || (rv.op >= BOP_EQ && rv.op <= BOP_GE))) {
        if (!operand(f, b, args[0])) return false;
        static const char *const cmp[] = {" == ", " != ", " < ", " <= ", " > ", " >= "};
        fputs(rv.op == BOP_DIV ? " / " : cmp[rv.op - BOP_EQ], f);
        if (!operand(f, b, args[1])) return false;
    } else if (slices && rv.kind == KR_UNARY && rv.op == UOP_BITNOT && rv.nops == 1) {
        fputc('~', f);
        if (!operand(f, b, args[0])) return false;
    } else if (rv.kind == KR_BINARY && rv.nops == 2 && !(rv.flags & KRF_TOTAL) &&
               (s->place.type == TY_F32 || rv.op == BOP_BIT_AND || rv.op == BOP_BIT_XOR || rv.op == BOP_BIT_OR || !(rv.flags & KRF_CHECKED))) {
        const char *op = binary(rv.op);
        if (!op || !operand(f, b, args[0])) return false;
        fprintf(f, " %s ", op);
        if (!operand(f, b, args[1])) return false;
    } else if (!slices && rv.kind == KR_CAST && rv.nops == 1 && args[0].type == TY_USIZE && s->place.type == TY_U32) {
        if (!operand(f, b, args[0])) return false;
    } else if (rv.kind == KR_GPU_OP && !slices) {
        switch (rv.op) {
        case KG_WG_ID_X: case KG_WG_ID_Y: case KG_WG_ID_Z:
            fprintf(f, "group.%c", "xyz"[rv.op - KG_WG_ID_X]); break;
        case KG_WG_LOCAL_ID_X: case KG_WG_LOCAL_ID_Y: case KG_WG_LOCAL_ID_Z:
            fprintf(f, "pos.%c", "xyz"[rv.op - KG_WG_LOCAL_ID_X]); break;
        case KG_WG_LOCAL_INDEX: fputs("local", f); break;
        case KG_WG_SIZE_X: case KG_WG_SIZE_Y: case KG_WG_SIZE_Z:
            fprintf(f, "T%c", "XYZ"[rv.op - KG_WG_SIZE_X]); break;
        case KG_WG_SUBGROUP_COUNT: fputs("wave_count", f); break;
        case KG_SG_INDEX: fputs("wave_index", f); break;
        case KG_SG_SIZE: fputs("WaveGetLaneCount()", f); break;
        case KG_SG_LANE: fputs("WaveGetLaneIndex()", f); break;
        case KG_WORKGROUP_SUM: case KG_WORKGROUP_MIN: case KG_WORKGROUP_MAX:
            if (s->place.type != b->locals.items[0].type) return false;
            fprintf(f, "group_%s(", reduction_name(rv.op));
            if (rv.nops != 1 || !operand(f, b, args[0])) return false;
            fputs(", local)", f);
            break;
        case KG_SUBGROUP_SUM: case KG_SUBGROUP_MAX: case KG_SUBGROUP_MIN:
            fputs(rv.op == KG_SUBGROUP_SUM ? "WaveActiveSum(" :
                  rv.op == KG_SUBGROUP_MIN ? "WaveActiveMin(" : "WaveActiveMax(", f);
            if (rv.nops != 1 || !operand(f, b, args[0])) return false;
            fputc(')', f);
            break;
        default: return false;
        }
    } else return false;
    fputs(";\n", f);
    return true;
}

/* Indexed kernels execute independently per invocation, with no collectives.
 * The final usize is the logical id. Preserve full-width usize arithmetic and
 * report a checked failure before issuing an out-of-bounds resource access. */
static bool emit_slices(Compiler *c, const KirBody *b, EmittedKernel *out)
{
    unsigned slices = 0;
    while (slices < b->nparams) {
        const Type *t = type_get(c, b->locals.items[slices + 1].type);
        if (t->kind != TY_SLICE || t->a != TY_F32) break;
        slices++;
    }
    if (!slices || slices > 8 || slices >= b->nparams || b->explicit_geometry) return false;
    unsigned params = b->nparams - slices - 1;
    if (params > 12 || b->locals.items[b->nparams].type != TY_USIZE) return false;
    for (unsigned i = 1; i <= b->nparams; i++) {
        const KirLocal *l = &b->locals.items[i];
        if (l->by_ref || l->by_pointer || (i > slices && l->type != TY_USIZE && l->type != TY_F32)) return false;
    }
    char *source = NULL;
    size_t len = 0;
    FILE *f = platform_capture_open(&source, &len);
    if (!f) fatal("cannot allocate HLSL source");
    for (unsigned i = 1; i <= slices; i++)
        fprintf(f, "RWStructuredBuffer<float> buf%u : register(u%u);\n", i, i-1);
    fprintf(f, "RWStructuredBuffer<uint> status : register(u%u);\n", slices);
    fputs("cbuffer Grid : register(b0) { uint4 words[9]; };\n"
          "uint word(uint i) { return words[i/4][i%4]; }\n"
          "#ifdef WIDTH\n[WaveSize(WIDTH)]\n#endif\n"
          "[numthreads(TX,TY,TZ)] void main(uint3 group : SV_GroupID, uint local : SV_GroupIndex) {\n"
          "uint64_t id = (uint64_t(group.y)*word(33)+group.x)*(TX*TY*TZ)+local;\n"
          "if (id >= word(32)) return;\n", f);
    bool ok = true;
    for (unsigned i = slices + 1; i < b->locals.len; i++) {
        TypeId t = b->locals.items[i].type;
        if ((t != TY_USIZE && t != TY_F32 && t != TY_BOOL && t != TY_I32) || b->locals.items[i].is_workgroup) { ok = false; break; }
        fprintf(f, "%s v%u", t == TY_USIZE ? "uint64_t" : t == TY_BOOL ? "bool" : t == TY_I32 ? "int" : "precise float", i);
        if (i == b->nparams) fputs(" = id", f);
        else if (i < b->nparams) {
            unsigned w = 8 + 2*(i-slices-1);
            if (t == TY_F32) fprintf(f, " = asfloat(word(%u))", w);
            else fprintf(f, " = uint64_t(word(%u)) | (uint64_t(word(%u)) << 32)", w, w+1);
        }
        fputs(";\n", f);
    }
    bool branching = false;
    for (unsigned i = 0; i < b->blocks.len; i++)
        if (b->blocks.items[i].term.kind == KT_BRANCH) branching = true;
    if (branching) fputs("uint block = 0; [loop] while (true) { switch (block) {\n", f);
    unsigned block = 0;
    for (unsigned step = 0; ok && step < b->blocks.len; step++) {
        if (branching) {
            block = step;
            fprintf(f, "case %u:\n", block);
        }
        const KirBlock *bb = &b->blocks.items[block];
        for (unsigned i = 0; ok && i < bb->stmts.len; i++) ok = assign(c, f, b, &bb->stmts.items[i], slices);
        const KirTerm *t = &bb->term;
        if (t->kind == KT_RETURN) {
            if (!branching) break;
            fputs("return;\n", f);
        } else if (t->kind == KT_BRANCH && t->nops == 1) {
            fputs("block = ", f);
            if (!operand(f, b, b->operands.items[t->first_op])) ok = false;
            fprintf(f, " ? %u : %u; break;\n", t->target, t->other);
        } else if (t->kind == KT_GOTO && t->target < b->blocks.len) {
            block = t->target;
            if (branching) fprintf(f, "block = %u; break;\n", block);
            else if (step + 1 == b->blocks.len) ok = false;
        } else ok = false;
    }
    if (branching) fputs("default: return; } }\n", f);
    fputs("}\n", f);
    if (!platform_capture_finish(f, &source, &len)) ok = false;
    if (!ok) { free(source); return false; }
    *out = (EmittedKernel){sym_text(&c->names, decl_get(c, b->fn)->name), "d3d12", source, len,
                           1, slices, params * 8, 0, BHOP_SLICE_F32, 0, 0};
    return true;
}

bool hlsl_emit_kernel(Compiler *c, const KirProgram *kp, const KirBody *b,
                      KernelTargetVersion tv, EmittedKernel *out, char *reason, size_t cap)
{
    (void)kp;
    if (b->closure || !decl_is_kernel(c, b->fn)) return false;
    if (b->locals.items[0].type == TY_VOID) {
        if (emit_slices(c, b, out)) { out->target_version = tv.version; out->target_flags = tv.flags; return true; }
        snprintf(reason, cap, "unsupported signature or operation in an indexed D3D12 kernel");
        return false;
    }
    if (b->nparams != 1 || (b->locals.items[0].type != TY_U32 && b->locals.items[0].type != TY_F32) ||
        b->locals.items[1].type != b->locals.items[0].type || b->locals.items[1].by_ref || b->locals.items[1].by_pointer) {
        snprintf(reason, cap, "D3D12 map kernels require fn(u32) u32 or fn(f32) f32");
        return false;
    }
    char *source = NULL;
    size_t len = 0;
    FILE *f = platform_capture_open(&source, &len);
    if (!f) fatal("cannot allocate HLSL source");
    bool fp = b->locals.items[0].type == TY_F32;
    fprintf(f, "RWStructuredBuffer<%s> data : register(u0);\n", fp ? "float" : "uint");
    bool number_waves = false;
    unsigned reductions = 0;
    for (unsigned j = 0; j < b->blocks.len; j++) {
        const KirBlock *bb = &b->blocks.items[j];
        for (unsigned i = 0; i < bb->stmts.len; i++) {
            const KirStmt *s = &bb->stmts.items[i];
            if (s->kind == KS_ASSIGN && s->rv.kind == KR_GPU_OP && reduction_name(s->rv.op))
                reductions |= 1u << (s->rv.op - KG_WORKGROUP_SUM);
            if (s->kind == KS_ASSIGN && s->rv.kind == KR_GPU_OP &&
                (s->rv.op == KG_WG_SUBGROUP_COUNT || s->rv.op == KG_SG_INDEX)) number_waves = true;
        }
    }
    if (reductions) {
        fprintf(f, "typedef %s KScalar;\ngroupshared KScalar scratch[TX*TY*TZ];\n", fp ? "float" : "uint");
        for (unsigned op = KG_WORKGROUP_SUM; op <= KG_WORKGROUP_MIN; op++)
            if (reductions & (1u << (op - KG_WORKGROUP_SUM))) emit_reduction(f, op);
    }
    if (number_waves) fputs("groupshared uint wave_count;\n", f);
    fputs("cbuffer Grid : register(b0) { uint groups_x; uint groups_y; };\n"
          "#ifdef WIDTH\n[WaveSize(WIDTH)]\n#endif\n"
          "[numthreads(TX,TY,TZ)] void main(uint3 group : SV_GroupID, uint local : SV_GroupIndex, uint3 pos : SV_GroupThreadID) {\n"
          "uint index = ((group.z * groups_y + group.y) * groups_x + group.x) * (TX*TY*TZ) + local;\n", f);
    if (number_waves)
        fputs("if (local == 0) wave_count = 0;\nGroupMemoryBarrierWithGroupSync();\n"
              "uint wave_index = 0;\nif (WaveIsFirstLane()) InterlockedAdd(wave_count, 1, wave_index);\n"
              "wave_index = WaveReadLaneFirst(wave_index);\nGroupMemoryBarrierWithGroupSync();\n", f);
    bool ok = true;
    for (unsigned i = 0; i < b->locals.len; i++) {
        TypeId ty = b->locals.items[i].type;
        if ((ty != TY_U32 && ty != TY_F32 && ty != TY_USIZE) || b->locals.items[i].is_workgroup) ok = false;
        fprintf(f, "%s v%u = %s;\n", ty == TY_F32 ? "precise float" : "uint", i, i == 1 ? "data[index]" : "0");
    }
    unsigned block = 0;
    for (unsigned step = 0; ok; step++) {
        if (step >= b->blocks.len || block >= b->blocks.len) { ok = false; break; }
        const KirBlock *bb = &b->blocks.items[block];
        for (unsigned i = 0; ok && i < bb->stmts.len; i++) ok = assign(c, f, b, &bb->stmts.items[i], 0);
        if (bb->term.kind == KT_RETURN) break;
        if (bb->term.kind != KT_GOTO) ok = false;
        block = bb->term.target;
    }
    fputs("data[index] = v0;\n}\n", f);
    if (!platform_capture_finish(f, &source, &len)) ok = false;
    if (!ok) {
        free(source);
        snprintf(reason, cap, "unsupported type, operation or control flow in D3D12 scalar map");
        return false;
    }
    *out = (EmittedKernel){sym_text(&c->names, decl_get(c, b->fn)->name), "d3d12", source, len, 3, 1, 0, 0, fp ? BHOP_MAP_F32 : BHOP_MAP_U32, tv.version, tv.flags};
    return true;
}
