/* Internal shared types and declarations for KIR -> LIR lowering
 * (`lir_lower.c`, `lir_lower_builtin.c`, `lir_lower_simd.c`). */
#ifndef BHOP_LIR_LOWER_INTERNAL_H
#define BHOP_LIR_LOWER_INTERNAL_H

#include "lir.h"

typedef enum AbiKind {
    ABI_VOID = 0,
    ABI_SCALAR,     /* 1 scalar reg: lt0 */
    ABI_REG_PAIR,   /* 1..2 scalar fields in GPRs: lt0 @ off0, optional lt1 @ off1 */
    ABI_INDIRECT,   /* passed by pointer / returned via sret x0 */
} AbiKind;

enum { IPCP_UNSEEN, IPCP_SCALAR, IPCP_VARYING, IPCP_SLICE_LEN };

typedef struct AbiClass {
    AbiKind kind;
    uint64_t size;
    uint64_t align;
    LirType lt0;
    LirType lt1;
    uint32_t off0;
    uint32_t off1;
    bool packed_words;
    Arm64Hfa hfa;
} AbiClass;

typedef struct LowerCx {
    const TargetSpec *target;
    Compiler *c;
    const KirProgram *kp;
    LirProgram *lp;
    const KirBody *kb;
    LirFunc *lf;
    LirBlockId cur_bb;
    LirSlotId *local_slot;
    bool *param_is_ro_ptr;      /* true if read-only aggregate param (or direct sret _0) kept as incoming ptr */
    LirSlotId *param_slice_ptr_slot; /* unpacked scalar .ptr slot for read-only TY_SLICE/TY_STR param (or UINT32_MAX) */
    LirSlotId *param_slice_len_slot; /* unpacked scalar .len slot for read-only TY_SLICE/TY_STR param (or UINT32_MAX) */
    bool *local_escaped;        /* true if local's address was taken via KR_REF / KR_SLICE */
    const InstId *block_params; /* known block targets supplied by an inlined caller */
    struct BlockBinding *block_bindings;
    LirSlotId sret_slot;        /* UINT32_MAX if not ABI_INDIRECT return */
    uint64_t sret_size;
    AbiClass ret_abi;           /* unified ABI classification for _0 return */
    LirSlotId frec_slot;        /* UINT32_MAX if no bhop_frec cleanup frame */
    LirSlotId tc_file_slot;     /* UINT32_MAX if not @track_caller */
    LirSlotId tc_line_slot;
    LirSlotId tc_col_slot;
    bool *seen_inst;
    Vec(InstId) work_inst;
    bool *need_drop;
    Vec(uint32_t) work_drop;
    KirTraceQuery trace_query;
    const char **trace_names;
    Vec(uint32_t) work_trace;
    U32Map bhop_type_by_ty;      /* TypeId -> offset in lp->data + 1 */
    U32Map global_off;          /* DeclId -> offset in lp->data + 1 */
    uint32_t task_local_size;   /* initializer image at the start of lp->data */
    uint32_t task_local_align;
    U32Map once_off;            /* DeclId -> offset of bhop_once in lp->data + 1 */
    U32Map vtable_off;          /* vt_id -> offset in lp->data + 1 */
    U32Map fn_tramp_done;       /* InstId -> 1 if ktramp_<id> emitted */
    U32Map vt_thunk_done;       /* InstId -> 1 if kvtm_<id> emitted */
    U32Map retain_done;         /* types with a boxed error retain callback */
    U32Map fmt_done;            /* fmt_id -> 1 if kfmt_<id> emitted */
    U32Map dbg_file_map;        /* Compiler file idx -> 1-based debug_files idx */
    uint32_t *ro_ht_off;        /* open-addressed .rodata dedup table (offset + 1, 0 = empty) */
    uint32_t *ro_ht_len;        /* stored byte length (including optional nul) */
    uint32_t ro_ht_cap;         /* power-of-two capacity */
    uint32_t ro_ht_cnt;         /* entries stored */
    uint32_t cur_file_id;
    uint32_t cur_line;
    uint32_t cur_col;
    uint32_t next_helper_id;
    uint32_t inline_depth;
    bool has_concurrency;
    bool *inst_can_cancel;      /* true if InstId can transitively reach a cancellation point */
    uint32_t *inst_call_cnt;    /* direct call-site count in KirProgram (UINT32_MAX if externally reachable) */
    bool *inst_is_readonly;     /* true if InstId provably writes no caller-visible memory */
    bool *inst_is_argmemonly;   /* true if InstId writes only through pointer args / fresh allocs */
    bool *inst_is_argshallow;   /* true if InstId writes only direct fields of pointer args */
    uint8_t *ipcp_state;        /* [inst * 8 + p]: IPCP fact kind */
    uint64_t *ipcp_val;         /* [inst * 8 + p]: caller-agreed integer or slice length */
    bool caller_in_loop;        /* true while lowering a block inside a loop (inliner hint) */
    bool failed;
} LowerCx;

/* Shared core lowering helpers defined in lir_lower.c */
void lower_fail(LowerCx *cx, const char *msg);
uint32_t u32map_lookup(const U32Map *m, uint32_t key);
LirType scalar_lir_type(Compiler *c, TypeId t);
bool is_signed_type(Compiler *c, TypeId t);
uint32_t lir_type_bits(LirType ty);
LirVReg new_vreg(LowerCx *cx);
LirBlockId new_block(LowerCx *cx);
void emit_inst(LowerCx *cx, LirInst inst);
uint64_t add_rodata(LowerCx *cx, const void *bytes, size_t len, bool nul_term);
const char *drop_sym_name(Compiler *c, uint32_t drop_id);
void require_inst(LowerCx *cx, InstId id);
void require_drop(LowerCx *cx, uint32_t drop_id);
const char *inst_sym_name(Compiler *c, const KirProgram *kp, InstId id);
bool inst_tracks_caller(Compiler *c, const KirProgram *kp, InstId id);
uint64_t float_bits(double f, LirType lt);
LirVReg emit_const(LowerCx *cx, LirType ty, uint64_t imm);
LirVReg emit_add_off(LowerCx *cx, LirVReg base, uint64_t off);
LirVReg emit_rodata_addr(LowerCx *cx, uint64_t off);
LirVReg emit_sym_addr(LowerCx *cx, const char *sym);
uint8_t c_string_arg(const LowerCx *cx);
void emit_call_x8(LowerCx *cx, LirType ret_ty, LirVReg dst, LirVReg x8_sret,
                  const char *callee, const LirVReg *args, const uint8_t *arg_tys, uint32_t nargs);
void emit_call(LowerCx *cx, LirType ret_ty, LirVReg dst, const char *callee,
               const LirVReg *args, const uint8_t *arg_tys, uint32_t nargs);
void emit_panic_site(LowerCx *cx, Span span, LirVReg args[3]);
void emit_panic_if_false(LowerCx *cx, LirVReg ok, Span span, const char *kind, const char *msg);
LirVReg emit_shift_check(LowerCx *cx, LirVReg b, TypeId b_ty, LirType op_lt, bool checked, Span span);
AbiClass abi_classify_ret(Compiler *c, TypeId rty);
AbiClass abi_classify_param(Compiler *c, TypeId ty, bool by_pointer, bool by_ref);
void emit_abi_store_pair(LowerCx *cx, LirVReg dst_addr, LirVReg r0, LirVReg r1, AbiClass abi);
void emit_abi_load_pair(LowerCx *cx, LirVReg src_addr, AbiClass abi,
                        LirVReg *out_w0, LirVReg *out_w1);
LirVReg emit_abi_get_ret1(LowerCx *cx, AbiClass abi);
const char *get_or_emit_fmt(LowerCx *cx, uint32_t fmt_id);
const char *get_or_emit_type_fmt(LowerCx *cx, TypeId ty);
LirVReg lower_place_addr(LowerCx *cx, const KirPlace *p, TypeId *out_ty);
LirVReg lower_operand_scalar(LowerCx *cx, const KirOperand *op);
void store_operand_into(LowerCx *cx, LirVReg dst_addr, TypeId dst_ty, const KirOperand *op);

/* Builtin / stdlib / concurrency / GPU-tile lowering in lir_lower_builtin.c */
void lir_lower_kprint(LowerCx *cx, const KirStmt *st);
void lir_lower_spawn_call(LowerCx *cx, const KirStmt *st);
void lir_lower_tile_gpu_op(LowerCx *cx, const KirStmt *st);
bool lir_lower_runtime_stmt(LowerCx *cx, const KirStmt *st);

/* SIMD / vector rvalue lowering in lir_lower_simd.c */
bool lir_lower_simd_agg(LowerCx *cx, const KirRvalue *rv, TypeId dst_u, LirVReg daddr, Span span);
LirVReg lir_lower_simd_scalar(LowerCx *cx, const KirRvalue *rv);

#endif /* BHOP_LIR_LOWER_INTERNAL_H */
