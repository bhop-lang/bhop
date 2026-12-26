/* The syntax tree. See bootstrap/README.md for the design.
 *
 * Nodes live in flat arrays indexed by 32-bit NodeIds; node 0 is a
 * placeholder, so 0 means "absent". Each node has a kind, an `op` (operator
 * or sub-kind), `flags`, and three operands a, b, c whose meaning depends on
 * the kind, as documented in NODE_KINDS below. An operand is one of:
 *
 *   node   a NodeId (0 = absent)
 *   list   a ListId: index into `extra` of a count followed by that many
 *          u32 elements (0 = the empty list); the element type is given
 *   sym    an interned Sym (0 = absent)
 *   rec    index into `extra` of a fixed record, read through the accessor
 *          functions below (for kinds with more than three fields)
 *
 * Every node has a source span (file, byte range, line and column of its
 * first byte).
 *
 * Types and expressions share nodes where Appendix A.7 says they share
 * syntax: a named type is a NAME followed by MEMBER and INDEX nodes, `*T`
 * is a UNARY node (DEREF), and a tuple type is a TUPLE. The forms that can only be types have TYPE_* kinds, and may
 * appear wherever the grammar allows a type-only argument in an expression.
 * Whether a node denotes a type or a value is decided by its position, by
 * the checker, never by the parser. */
#ifndef BHOPC_AST_H
#define BHOPC_AST_H

#include <stdio.h>

#include "compiler.h"

typedef uint32_t NodeId;
typedef uint32_t ListId;

#define NODE_KINDS(X)                                                                    \
    X(NONE)             /* the placeholder node 0 */                                     \
    /* ---- Modules and declarations (A.2) ---- */                                       \
    X(MODULE)           /* a: list IMPORT, b: list ITEM */                               \
    X(IMPORT)           /* a: node STRING_LIT, b: sym alias, c: attributes */                           \
    X(ITEM)             /* flags PUB; a: list ATTRIBUTE, b: node declaration, c: sym     \
                           documentation text (2.3). Wraps module items, struct/union  \
                           fields and enum variants */                                   \
    X(ATTRIBUTE)        /* flags HAS_ARGS; a: list sym (dotted name), b: list argument */\
    X(FN_DECL)          /* flags UNSAFE KERNEL PURE HERMETIC HAS_BODY, EXTERN for an     \
                           `extern fn` declaration (13.4) with VARIADIC for a final    \
                           `..`; a: sym name, b: node BLOCK body, c: rec FnRecord */     \
    X(PARAM)            /* flags MUT|MOVE, SELF, PACK (`..dyn`); a: sym (0 for self),    \
                           b: node type (for PACK, the interface after `dyn`) */       \
    X(GENERIC_PARAM)    /* a: sym, b: list node constraint types */                      \
    X(STRUCT_DECL)      /* a: sym, b: list ITEM(FIELD), c: rec TypeRecord */             \
    X(UNION_DECL)       /* a: sym, b: list ITEM(FIELD) */                                \
    X(ENUM_DECL)        /* a: sym, b: list ITEM(VARIANT), c: rec TypeRecord */           \
    X(INTERFACE_DECL)   /* a: sym, b: list FN_DECL, c: rec TypeRecord */                 \
    X(TYPE_DECL)        /* flags DISTINCT; a: sym, b: node type, c: rec TypeRecord */    \
    X(FIELD)            /* a: sym, b: node type, c: node default value */                \
    X(VARIANT)          /* flags PAYLOAD; a: sym, b: list ITEM(FIELD) payload,           \
                           c: node value */                                              \
    X(BINDING)          /* op BindKind; flags ONCE TASK_LOCAL; a: node BIND_NAME         \
                           or BIND_TUPLE, b: node type, c: node initializer */           \
    X(BIND_NAME)        /* a: sym */                                                     \
    X(BIND_TUPLE)       /* a: list BIND_NAME or BIND_TUPLE */                            \
    /* ---- Type-only forms (A.3) ---- */                                                \
    X(TYPE_OPTIONAL)    /* `?T`; a: node */                                              \
    X(TYPE_PTR_CONST)   /* `*const T` (`*T` is UNARY DEREF); a: node */                  \
    X(TYPE_ARRAY)       /* `[]T`, `[N]T`; flags MUT; a: node length (0 for a slice),     \
                           b: node element */                                            \
    X(TYPE_VIEW)        /* `[rank 2]T`, `[rank 3]mut T`; b: rank literal,    \
                           flags MUT; a: node element */                                 \
    X(TYPE_LEXICAL)     /* `&[a]mut T`; a: target type, b: lifetime name */              \
    X(TYPE_SHARED)      /* `shared T`; a: node */                                        \
    X(TYPE_DYN)         /* `dyn I`; a: node */                                           \
    X(TYPE_ERROR_UNION) /* `T ! E`; a: node value type, b: node error type */            \
    X(TYPE_FN)          /* flags EXTERN PURE HERMETIC; a: list FN_PARAM, b: node return  \
                           type */                                                     \
    X(TYPE_BLOCK)       /* `do(A, mut B)` (3.7): a: list FN_PARAM */                     \
    X(FN_PARAM)         /* parameter of a function type, block type, function literal   \
                           or block argument; flags MUT|MOVE; a: sym name, b: node     \
                           type */                                                     \
    X(SELF_TYPE)        /* `Self` */                                                     \
    /* ---- Expressions (A.5) ---- */                                                    \
    X(INT_LIT)          /* flags BYTE; a: sym spelling */                                \
    X(FLOAT_LIT)        /* a: sym spelling */                                            \
    X(CHAR_LIT)         /* a: sym spelling */                                            \
    X(STRING_LIT)       /* op StringKind; flags RAW; a: sym spelling */                  \
    X(EMBED)            /* a: operation sym, b: argument list */                        \
    X(BOOL_LIT)         /* op 1 for true */                                              \
    X(NULL_LIT)                                                                          \
    X(NAME)             /* a: sym */                                                     \
    X(SELF_VALUE)       /* `self` */                                                     \
    X(DOT_NAME)         /* `.Name`; a: sym */                                            \
    X(DOT_LIT)          /* `.{ ... }`; a: list initializer */                            \
    X(PAREN)            /* a: node */                                                    \
    X(TUPLE)            /* a: list node */                                               \
    X(ARRAY_LIT)        /* `[N]T{ ... }`; a: node length, b: node element type (0 when  \
                           left out, `[N]{ ... }`),                                      \
                           c: list initializer */                                        \
    X(COMPOSITE)        /* `T{ ... }`; a: node type expression, b: list initializer */   \
    X(NAMED_INIT)       /* `name = value`; a: sym, b: node */                            \
    X(FN_LIT)           /* flags ARROW; a: list FN_PARAM, b: node return type,          \
                           c: node body (BLOCK, or expression for ARROW) */            \
    X(MATCH_EXPR)       /* flags MUT;  a: node scrutinee, b: list MATCH_ARM */           \
    X(MATCH_ARM)        /* a: list pattern, b: node guard, c: node body (expression,     \
                           jump or statement) */                                         \
    X(UNSAFE_EXPR)      /* a: node BLOCK with a value */                                 \
    X(IF_EXPR)          /* a: list IF_ARM (plain arms whose BLOCK is an expression),     \
                           b: node else expression */                                    \
    X(BINARY)           /* op BinaryOp; a, b: node */                                    \
    X(IS)               /* `e is .V`, `e is not E.V` (5.4); op 1 for `is not`;          \
                           a: node, b: node PAT_DOT or PAT_PATH */                      \
    X(RANGE)            /* flags INCLUSIVE; a: node low, b: node high */                 \
    X(COALESCE)         /* `a ?? b`; a, b: node */                                       \
    X(CATCH)            /* a: node, b: node BIND_NAME error binding, c: node handler */             \
    X(CAST)             /* a: node, b: node type */                                      \
    X(UNARY)            /* op UnaryOp; a: node */                                        \
    X(SPAWN)            /* flags HAS_OPTIONS; a: list OPTION, b: node operand */         \
    X(OPTION)           /* option of spawn or scope; a: sym, b: node value */            \
    X(MEMBER)           /* `x.name`; a: node, b: sym */                                  \
    X(TUPLE_INDEX)      /* `x.0`; a: node, b: sym digits */                              \
    X(TRY)              /* `try x` (9.3); a: node */                                     \
    X(UNWRAP)           /* `x!` (5.5), or with flags CHAIN a link `x?` of an optional    \
                           chain, whose null ends the enclosing CHAIN; a: node */       \
    X(CHAIN)            /* an optional chain `x?.b.c(...)` (5.5): a: node, the postfix   \
                           expression whose links are UNWRAP nodes with CHAIN */        \
    X(CALL)             /* a: node callee, b: list argument, c: node BLOCK_ARG */        \
    X(BLOCK_ARG)        /* `do (params) { ... }` after a call (5.15): a: list FN_PARAM,  \
                           b: node BLOCK */                                            \
    X(INDEX)            /* `x[...]`; a: node, b: list argument */                        \
    X(MUT_ARG)          /* `mut x` argument; a: node */                                  \
    /* ---- Statements (A.4); RETURN..CONTINUE are also jump expressions ---- */          \
    X(BLOCK)            /* a: list statement, b: node final expression (value blocks) */ \
    X(UNSAFE_STMT)      /* a: node BLOCK */                                              \
    X(STATIC_ASSERT)    /* a: node cond, b: node optional msg */                         \
    X(ASM)              /* flags: NF_MUT=volatile; a: template node, b: list ASM_OP, c: bad mod sym */ \
    X(ASM_OP)           /* op: dir; flags: NF_MUT=dst_mut; a: in/clobber, b: out, c: rec */ \
    X(EXPR_STMT)        /* a: node */                                                    \
    X(ASSIGN)           /* op AssignOp; a: node target, b: node value */                 \
    X(IF_STMT)          /* a: list IF_ARM (the `if` and each `else if`, in order),       \
                           b: node BLOCK of the final `else`, c: list ELSE, the      \
                           `else` keywords in order (the i-th follows arm i). Flat, \
                           so that long `else if` chains do not make deep trees */   \
    X(ELSE)             /* an `else` keyword of IF_STMT, for its span */                 \
    X(IF_ARM)           /* arm of IF_STMT or IF_EXPR; flags LET, MUT; plain: a: node        \
                           condition, b: node BLOCK (in IF_EXPR, the expression);     \
                           `if let`: a: list pattern, b: node BLOCK, c: node value */ \
    X(WHILE)            /* a: node condition, b: node BLOCK, c: rec LoopRecord */        \
    X(FOR)              /* flags PARALLEL; a: node iterable, b: node BLOCK,              \
                           c: rec LoopRecord */                                          \
    X(FOR_VAR)          /* flags MUT; a: sym */                                          \
    X(FOR_TUPLE)        /* a: list FOR_VAR or FOR_TUPLE */                               \
    X(MATCH_STMT)       /* flags MUT;  a: node scrutinee, b: list MATCH_ARM */           \
    X(SELECT)           /* a: list SELECT_ARM */                                         \
    X(SELECT_ARM)       /* a: sym binding, b: node operation, c: node statement */       \
    X(SCOPE)            /* flags HAS_OPTIONS; a: list OPTION, b: node BLOCK */           \
    X(PARALLEL)         /* a: list PAR_BIND, b: node BLOCK, c: sym chunk index (0 if omitted) */ \
    X(PAR_BIND)         /* `mut name in expr`; a: sym name, b: node source expr */       \
    X(RETURN)           /* a: node value */                                              \
    X(FAIL)             /* a: node error */                                              \
    X(BREAK)            /* a: sym label */                                               \
    X(CONTINUE)         /* a: sym label */                                               \
    X(DEFER)            /* a: node statement */                                          \
    X(ERRDEFER)         /* a: node BIND_NAME error binding, b: node statement */                    \
    X(ASSERT)           /* a: node */                                                    \
    /* ---- Patterns (A.6) ---- */                                                       \
    X(PAT_PATH)         /* `a.b.C(p)`; flags HAS_BINDING; a: list sym, b: node          \
                           sub-pattern */                                                \
    X(PAT_DOT)          /* `.C(p)`; flags HAS_BINDING; a: sym, b: node sub-pattern */    \
    X(PAT_LIT)          /* a: node literal (UNARY NEG of a literal for `-1`) */          \
    X(PAT_RANGE)        /* `lo..=hi`; a, b: node literal */                              \
    X(PAT_NULL)                                                                          \
    X(PAT_TUPLE)        /* a: list pattern */

typedef enum NodeKind {
#define X(name) N_##name,
    NODE_KINDS(X)
#undef X
    N_COUNT
} NodeKind;

/* Node flags; each kind uses the subset documented above. */
enum {
    NF_PUB = 1u << 0,
    NF_VARIADIC = 1u << 1,      /* FN_DECL with EXTERN: a final `..` (13.4) */
    NF_TRY_FOR = 1u << 11,       /* FOR: propagate the traversal result */
    NF_HAS_ARGS = 1u << 2,
    NF_HAS_BODY = 1u << 3,
    NF_MUT = 1u << 4,
    NF_MOVE = 1u << 5,
    NF_SELF = 1u << 6,
    NF_PACK = 1u << 7,
    NF_WORKGROUP = 1u << 8,     /* BINDING: `@workgroup var` (12.5) */
    NF_DISTINCT = 1u << 9,
    NF_PAYLOAD = 1u << 10,
    NF_SELECT_EXPR = 1u << 20,  /* CALL: collection-form select */
    NF_ONCE = 1u << 12,
    NF_TASK_LOCAL = 1u << 13,
    NF_EXTERN = 1u << 14,
    NF_RAW = 1u << 15,
    NF_BYTE = 1u << 16,
    NF_ARROW = 1u << 17,
    NF_INCLUSIVE = 1u << 18,
    NF_HAS_OPTIONS = 1u << 19,
    NF_HAS_BINDING = 1u << 21,
    NF_UNSAFE = 1u << 22,
    NF_KERNEL = 1u << 23,
    NF_KERNEL_POLY = 1u << 20,  /* FN_DECL: `kernel? fn` (12.2: inherits caller's overflow mode) */
    NF_PURE = 1u << 24,
    NF_SCOPED = 1u << 25,       /* GENERIC_PARAM: `scoped` type parameter (8.2) */
    NF_LET = 1u << 26,
    NF_OUTER = 1u << 27,        /* NAME made by a decorator (decorate.c): it
                                   names a module-level declaration, and no
                                   local or type parameter hides it */
    NF_FORWARD = 1u << 28,      /* NAME of a parameter a decorator forwards
                                   (decorate.c): it takes the `mut` marker
                                   wherever its parameter's type requires
                                   one (4.2, 4.8) */
    NF_CHAIN = 1u << 29,        /* UNWRAP: a link `?.` or `?[` of a CHAIN */
    NF_VALUE = 1u << 30,        /* VARIANT: a value variant `V(T);`, also
                                   NF_PAYLOAD with one field named `0` */
    NF_HERMETIC = 1u << 31,     /* FN_DECL, TYPE_FN: `hermetic` (14.1) */
    NF_EMBEDDED = NF_VALUE,    /* STRING_LIT: a holds decoded resource bytes */
    NF_FOR_REF = NF_DISTINCT,  /* FOR_VAR: `&x` scoped reference binding (6.5) */
    NF_OUT = NF_RAW,           /* PARAM / MUT_ARG: `out` placement parameter/arg (7.2) */
    NF_DECORATED = NF_OUTER,    /* FN_LIT made by a decorator in form 1
                                   (decorate.c): the function's written
                                   body, whose stores into the function's
                                   parameters follow the function's own
                                   rules (4.8, 7.5) */
};

typedef enum BindKind { BK_LET, BK_CONST, BK_VAR } BindKind;
typedef enum StringKind { SK_PLAIN, SK_C, SK_BYTES } StringKind;

typedef enum UnaryOp {
    UOP_NEG, UOP_NOT, UOP_BITNOT, UOP_DEREF, UOP_MOVE, UOP_LEXICAL_MUT, UOP_LEXICAL_REF,
    /* Only in KIR: the bit methods of an integer (3.2), whose result is
     * the rvalue type. */
    UOP_COUNT_ONES, UOP_LEADING_ZEROS, UOP_TRAILING_ZEROS, UOP_SWAP_BYTES,
} UnaryOp;

/* Ordered by precedence level of 5.2 where it matters to the parser. */
typedef enum BinaryOp {
    BOP_OR, BOP_AND,
    BOP_EQ, BOP_NE, BOP_LT, BOP_LE, BOP_GT, BOP_GE,
    BOP_BIT_OR, BOP_BIT_XOR, BOP_BIT_AND, BOP_SHL, BOP_SHR,
    BOP_ADD, BOP_SUB, BOP_ADD_WRAP, BOP_SUB_WRAP,
    BOP_MUL, BOP_DIV, BOP_REM, BOP_MUL_WRAP,
    /* The lane-wise comparisons `.==` ... `.>=` (3.3), in the order of
     * BOP_EQ ... BOP_GE: bop_base maps one to its plain comparison. They
     * are only in the syntax tree and the checker; lowering emits the
     * plain comparison with a mask result type. */
    BOP_LANE_EQ, BOP_LANE_NE, BOP_LANE_LT, BOP_LANE_LE, BOP_LANE_GT, BOP_LANE_GE,
    /* Only in KIR: `x.rotate_left(n)` and `x.rotate_right(n)` (3.2), by
     * n % the bits of x, n a u32. */
    BOP_ROTATE_LEFT, BOP_ROTATE_RIGHT,
} BinaryOp;

static inline bool bop_lanewise(BinaryOp op)
{
    return op >= BOP_LANE_EQ && op <= BOP_LANE_GE;
}

/* The operator's spelling, for messages. */
static inline const char *bop_text(BinaryOp op)
{
    static const char *const t[] = { "||", "&&", "==", "!=", "<", "<=", ">", ">=", "|", "^", "&",
                                      "<<", ">>", "+", "-", "+%", "-%", "*", "/", "%", "*%",
                                      ".==", ".!=", ".<", ".<=", ".>", ".>=" };
    return t[op];
}

/* The plain comparison of a lane-wise one; any other op unchanged. */
static inline BinaryOp bop_base(BinaryOp op)
{
    return bop_lanewise(op) ? (BinaryOp)(op - BOP_LANE_EQ + BOP_EQ) : op;
}

typedef enum AssignOp {
    AOP_ASSIGN, AOP_ADD, AOP_SUB, AOP_MUL, AOP_DIV, AOP_REM,
    AOP_ADD_WRAP, AOP_SUB_WRAP, AOP_MUL_WRAP,
    AOP_BIT_AND, AOP_BIT_OR, AOP_BIT_XOR, AOP_SHL, AOP_SHR,
} AssignOp;

typedef struct Node {
    uint16_t kind;
    uint16_t op;
    uint32_t flags;
    uint32_t a, b, c;
} Node;

typedef struct Span {
    uint32_t file;
    uint32_t start, end;    /* byte range [start, end) */
    uint32_t line, col;     /* of `start`, 1-based */
} Span;

/* Records for kinds with more than three fields, stored in `extra`. */
typedef struct FnRecord {
    Sym receiver;           /* `Type` in `fn Type.method` */
    ListId receiver_generics;
    ListId generics;        /* GENERIC_PARAM */
    ListId params;          /* PARAM */
    NodeId return_type;
    NodeId specialization;  /* INDEX containing the complete explicit key */
} FnRecord;

typedef struct TypeRecord {
    ListId generics;        /* GENERIC_PARAM */
    ListId conformance;     /* node types after `:` */
} TypeRecord;

typedef struct LoopRecord {
    Sym label;
    ListId vars;            /* FOR: FOR_VAR or FOR_TUPLE */
    uint32_t unroll;        /* 0 = auto, 1 = no unroll, 2..64 = factor, 0xFFFF = full */
} LoopRecord;

/* The syntax tree of one source file. */
typedef struct Ast {
    Compiler *compiler;
    uint32_t file;
    Vec(Node) nodes;
    Vec(Span) spans;
    Vec(uint32_t) extra;
    NodeId root;            /* MODULE */
} Ast;

void ast_init(Ast *ast, Compiler *c, uint32_t file);
NodeId ast_add(Ast *ast, NodeKind kind, uint16_t op, uint32_t flags,
               uint32_t a, uint32_t b, uint32_t c, Span span);
ListId ast_add_list(Ast *ast, const uint32_t *items, uint32_t n);
uint32_t ast_add_record(Ast *ast, const uint32_t *words, uint32_t n);

static inline const Node *ast_node(const Ast *ast, NodeId id) { return &ast->nodes.items[id]; }
/* The one rewrite of a parsed tree: the checker turns `*r` of a reference
 * into a parenthesis marked UOP_DEREF (check_unary, 7.3). */
static inline void ast_mark_deref_paren(const Ast *ast, NodeId id) { ast->nodes.items[id].kind = N_PAREN; }
static inline Span ast_span(const Ast *ast, NodeId id) { return ast->spans.items[id]; }
static inline uint32_t ast_list_len(const Ast *ast, ListId l) { return ast->extra.items[l]; }
static inline const uint32_t *ast_list(const Ast *ast, ListId l) { return &ast->extra.items[l + 1]; }

FnRecord ast_fn_record(const Ast *ast, NodeId fn);
TypeRecord ast_type_record(const Ast *ast, NodeId decl);
LoopRecord ast_loop_record(const Ast *ast, NodeId loop);

const char *node_kind_name(NodeKind k);

/* Calls `fn` for each child node of `id`, in source order. Syms are not
 * nodes and are not visited. */
void ast_children(const Ast *ast, NodeId id, void (*fn)(void *ctx, NodeId child), void *ctx);

/* Writes the tree in an indented S-expression form, for debugging the
 * parser (`bhopc check --dump-ast`). Not part of any contract. */
void ast_dump(const Ast *ast, NodeId id, FILE *out);

#endif
