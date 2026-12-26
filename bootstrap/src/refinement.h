#ifndef BHOP_REFINEMENT_H
#define BHOP_REFINEMENT_H

#include "ast.h"
#include "types.h"
#include "exact.h"

/* Inclusive mathematical interval covering scalar integers through u64.
 * base == TY_NONE means no refinement. */
typedef struct IntegerInterval {
    TypeId base;
    bool nonzero;
    int64_t mask;       /* low bits that must be zero (power-of-two - 1) */
    __int128 lo;
    __int128 hi;
} IntegerInterval;

typedef struct RecordRule {
    uint16_t op;        /* BinOp: BOP_LT, BOP_LE, BOP_GT, BOP_GE, BOP_EQ, BOP_NE */
    Sym left;
    Sym right;
    uint8_t len_kind;   /* 0 = field/const, 1 = fixed array .len(), 2 = str .byte_len() */
    uint32_t lhs;       /* field index, UINT32_MAX if unresolved */
    uint32_t rhs;       /* field index, UINT32_MAX if none */
    __int128 constant;
    TypeId field_ty;
} RecordRule;

typedef struct RecordRules {
    uint32_t start;
    uint32_t len;
    bool zero;
} RecordRules;

typedef struct ScalarPair {
    uint32_t earlier;   /* parameter local index (LocalId) */
    uint16_t op;        /* BinOp: current op earlier */
} ScalarPair;

typedef struct ParamContract {
    bool has_bounds;
    IntegerInterval bounds;     /* scalar bounds or slice length bounds */
    uint32_t pair_start;
    uint32_t pair_len;
    uint32_t index_for;         /* LocalId of earlier slice or record param, or UINT32_MAX */
    uint32_t index_slack;
    bool index_inclusive;
    uint32_t index_field;       /* field index on record param, or UINT32_MAX */
    uint32_t slice_eq_root;     /* LocalId of earlier slice param for `self.len() == a.len()`, or UINT32_MAX */
} ParamContract;

IntegerInterval ii_domain(Compiler *c, TypeId base);
bool ii_contains(IntegerInterval iv, __int128 n);
bool ii_contains_exact(IntegerInterval iv, Exact v);
bool ii_includes(IntegerInterval iv, IntegerInterval other);
IntegerInterval ii_normalized(IntegerInterval iv);
IntegerInterval ii_intersect(IntegerInterval a, IntegerInterval b);
bool ii_constrain(IntegerInterval iv, uint16_t op, __int128 n, IntegerInterval *out);

uint16_t swap_comparison(uint16_t op);
uint16_t negate_comparison(uint16_t op);
NodeId ast_unparen(const Ast *ast, NodeId id);
bool flow_literal(Compiler *c, const Ast *ast, NodeId id, __int128 *out);
bool alignment_mask(Compiler *c, const Ast *ast, NodeId id, int64_t *out);
Sym contract_method_len(Compiler *c, const Ast *ast, NodeId id, const char *method_name);

/* mode: 0 = scalar `self`, 1 = slice `self.len()`, 2 = str `self.byte_len()`. */
bool predicate_bounds(Compiler *c, const Ast *ast, NodeId id, IntegerInterval domain,
                      uint32_t depth, uint8_t mode, IntegerInterval *out);

bool parse_record_rule(Compiler *c, const Ast *ast, NodeId id, uint32_t depth, RecordRules *out);
bool rule_accepts_zero(uint16_t op, __int128 n);

/* Type-level refinement queries. */
IntegerInterval type_refinement(Compiler *c, TypeId ty);
bool type_is_transparent_refinement(Compiler *c, TypeId ty);
TypeId type_refinement_base(Compiler *c, TypeId ty);
RecordRules type_record_rules(Compiler *c, TypeId ty);
bool type_record_rule_uses_field(Compiler *c, TypeId ty, Sym field_name);

#endif
