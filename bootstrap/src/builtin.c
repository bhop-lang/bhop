/* The built-in methods without a declaration (spec 3.2, 3.6, 5.7, 5.13,
 * 8.3): `len`, `contains` and `split_at` of arrays, slices (and `split_at`
 * of a List), the methods of ranges and of N-dimensional views, and the
 * bit methods of integers. See
 * bootstrap/DESIGN.md section 4.9, "Built-in methods".
 *
 * This table is the one source of their signatures: the checker checks a
 * call `x.len()` against it (check_expr.c, check_table_method), conformance
 * counts each entry as a `pub` method with that signature (generics.c,
 * builtin_method_sig), and the `dyn` tables hold, for each, an instance of
 * a wrapper generated from it into std/prelude (builtin_wrappers_text). The
 * methods of `str` and `[]u8` are declared in std/prelude (Str, Bytes) and
 * those of the predeclared interfaces come from 8.5 (pred_method); neither
 * is here. Nor is `to_array[N]()` of slices and Lists (5.7, check_expr.c,
 * check_to_array): generic over its length, it satisfies no interface
 * method (8.3) and has no `dyn` wrapper; it lowers to one KB_TO_ARRAY. A
 * lookup is one hash probe by name, then a switch on the
 * receiver's kind. */
#include "check.h"

#include <stdio.h>
#include <string.h>

enum { RK_SEQ = 1, RK_LIST = 2, RK_RANGE = 4, RK_VIEW = 8, RK_VIEW2 = 16, RK_INT = 32, RK_STR = 64 };

/* Receivers: RK_SEQ an array or a slice, RK_LIST a List, RK_RANGE a range,
 * RK_VIEW a view, RK_VIEW2 a view of rank 2, RK_STR `str`, RK_INT an integer type
 * or a parameter under `Integer`. Arguments: 'u'
 * usize, 'w' u32, 'e' the element type. Results: 'u' usize, 'w' u32, 'b'
 * bool, 's' the receiver, 'i' the receiver, or the underlying type of a
 * distinct type with a `where` predicate (3.3), 'S' a pair of receivers,
 * 'p' a pair of slices of the element type (mutable from a `[]mut T`),
 * 'o' ?element, 'B' `[]u8`. */
typedef struct BuiltinEntry {
    const char *name;
    uint8_t bm;                 /* BuiltinMethod */
    uint8_t kinds;
    const char *args;
    char ret;
    bool pure, mut_self, elem_eq;
} BuiltinEntry;

static const BuiltinEntry entries[] = {
    { "len", BM_LEN, RK_SEQ | RK_RANGE, "", 'u', true, false, false },
    { "contains", BM_CONTAINS, RK_SEQ | RK_RANGE, "e", 'b', true, false, true },
    { "split_at", BM_SPLIT_AT, RK_SEQ | RK_LIST, "u", 'p', true, false, false },
    { "rev", BM_REV, RK_RANGE, "", 's', true, false, false },
    { "step", BM_STEP, RK_RANGE, "u", 's', true, false, false },
    { "next", BM_RANGE_NEXT, RK_RANGE, "", 'o', false, true, false },
    { "start", BM_RANGE_START, RK_RANGE, "", 'E', true, false, false },
    { "end", BM_RANGE_END, RK_RANGE, "", 'E', true, false, false },
    { "is_inclusive", BM_RANGE_INCLUSIVE, RK_RANGE, "", 'b', true, false, false },
    { "extent", BM_EXTENT, RK_VIEW, "u", 'u', true, false, false },
    { "stride", BM_STRIDE, RK_VIEW, "u", 'u', true, false, false },
    { "is_contiguous", BM_IS_CONTIGUOUS, RK_VIEW, "", 'b', true, false, false },
    { "rows", BM_ROWS, RK_VIEW2, "", 'u', true, false, false },
    { "cols", BM_COLS, RK_VIEW2, "", 'u', true, false, false },
    { "transpose", BM_TRANSPOSE, RK_VIEW2, "", 's', true, false, false },
    { "split_rows", BM_SPLIT_ROWS, RK_VIEW2, "u", 'S', true, false, false },
    { "split_cols", BM_SPLIT_COLS, RK_VIEW2, "u", 'S', true, false, false },
    { "count_ones", BM_COUNT_ONES, RK_INT, "", 'w', true, false, false },
    { "leading_zeros", BM_LEADING_ZEROS, RK_INT, "", 'w', true, false, false },
    { "trailing_zeros", BM_TRAILING_ZEROS, RK_INT, "", 'w', true, false, false },
    { "rotate_left", BM_ROTATE_LEFT, RK_INT, "w", 'i', true, false, false },
    { "rotate_right", BM_ROTATE_RIGHT, RK_INT, "w", 'i', true, false, false },
    { "swap_bytes", BM_SWAP_BYTES, RK_INT, "", 'i', true, false, false },
    /* `s.as_bytes()`, a view expression (3.6, std 3). */
    { "slice_bytes", BM_SLICE_BYTES, RK_STR, "uu", 's', true, false, false },
    { "as_bytes", BM_STR_BYTES, RK_STR, "", 'B', true, false, false },
};

enum { NENTRIES = sizeof entries / sizeof entries[0] };

static const BuiltinEntry *entry_of(Compiler *c, Sym name)
{
    Program *p = c->prog;
    if (!p->builtin_names_done) {
        p->builtin_names_done = true;
        for (uint32_t i = 0; i < NENTRIES; i++)
            u32map_put(&c->arena, &p->builtin_names, intern(&c->names, entries[i].name, strlen(entries[i].name)),
                       i + 1);
    }
    uint32_t i;
    return u32map_get(&p->builtin_names, name, &i) ? &entries[i - 1] : NULL;
}

/* The receiver kind of t (RK_*), and its element type in *elem. */
static uint8_t receiver_kind(Compiler *c, TypeId t, TypeId *elem)
{
    *elem = 0;
    switch (type_kind(c, t)) {
    case TY_ARRAY: case TY_SLICE:
        *elem = type_elem(c, t);
        return RK_SEQ;
    case TY_RANGE:
        *elem = type_elem(c, t);
        return RK_RANGE;
    case TY_STR:
        return RK_STR;
    case TY_VIEW:
        *elem = type_elem(c, t);
        return type_get(c, t)->n == 2 ? RK_VIEW | RK_VIEW2 : RK_VIEW;
    case TY_DISTINCT:
        /* A distinct type has only the methods declared for it (3.2,
         * 3.3): none of these. */
        return 0;
    case TY_STRUCT: {
        bool sb;
        TypeId se = std_seq_elem(c, t, &sb);
        if (!se || sb)
            return 0;
        *elem = se;
        return RK_LIST;
    }
    default:
        return type_is_integer(t) ? RK_INT : 0;
    }
}

bool builtin_call_sig(Compiler *c, TypeId t, Sym name, BuiltinSig *out)
{
    return builtin_call_sig_of(c, t, name, false, out);
}

bool builtin_call_sig_of(Compiler *c, TypeId t, Sym name, bool integer, BuiltinSig *out)
{
    const BuiltinEntry *be = entry_of(c, name);
    if (!be)
        return false;
    TypeId et;
    uint8_t rk = integer ? RK_INT : receiver_kind(c, t, &et);
    if (integer)
        et = 0;
    if (!(rk & be->kinds))
        return false;
    uint32_t na = (uint32_t)strlen(be->args);
    TypeId params[4];
    uint8_t modes[4] = { be->mut_self ? PM_MUT : PM_BORROW, PM_BORROW, PM_BORROW, PM_BORROW };
    params[0] = t;
    for (uint32_t i = 0; i < na; i++)
        params[i + 1] = be->args[i] == 'e' ? et : be->args[i] == 'w' ? TY_U32 : TY_USIZE;
    TypeId ret = TY_VOID;
    switch (be->ret) {
    case 'u': ret = TY_USIZE; break;
    case 'w': ret = TY_U32; break;
    case 'i': ret = t; break;
    case 'b': ret = TY_BOOL; break;
    case 's':
        /* A view expression is read-only, whatever its source (3.6). */
        ret = type_kind(c, t) == TY_VIEW ? type_view(c, type_elem(c, t), (uint32_t)type_get(c, t)->n, false) : t;
        break;
    case 'o': ret = type_optional(c, et); break;
    case 'E': ret = et; break;
    case 'B': ret = type_slice(c, TY_U8, false); break;
    case 'S': {
        TypeId parts[2] = { t, t };
        ret = type_tuple(c, parts, 2);
        break;
    }
    case 'p': {
        bool mut = type_kind(c, t) == TY_SLICE && (type_get(c, t)->flags & TYF_MUT);
        TypeId s = type_slice(c, et, mut);
        TypeId parts[2] = { s, s };
        ret = type_tuple(c, parts, 2);
        break;
    }
    default:
        break;
    }
    *out = (BuiltinSig){ type_fn(c, ret, params, modes, na + 1), be->bm, be->pure,
                         be->elem_eq && rk == RK_SEQ ? et : 0 };
    return true;
}

const char *builtin_wrapper_name(Compiler *c, Sym name, char *buf, size_t n)
{
    const BuiltinEntry *be = entry_of(c, name);
    if (!be || be->mut_self)
        return NULL;
    snprintf(buf, n, "dyn_builtin_%s", be->name);
    return buf;
}

/* For each method: an interface with the method alone, generic over its
 * argument and result types, and a function generic over a receiver T
 * conforming to it that calls the method. A `dyn` table holds the
 * function's instance for its type (lower.c, vtable_one), so the code is
 * the call's, as the checker and lowering make it for T. `next`, which
 * changes its range, has a slot kind of its own. */
const char *builtin_wrappers_text(Compiler *c)
{
    Vec(char) out = { 0 };
    char line[512];
    for (uint32_t i = 0; i < NENTRIES; i++) {
        const BuiltinEntry *be = &entries[i];
        /* No interface method has a parameter-only result (3.6). */
        if (be->mut_self || be->ret == 'B' || be->ret == 'p')
            continue;
        uint32_t na = (uint32_t)strlen(be->args);
        char targs[64] = "", params[96] = "", fargs[96] = "", call[64] = "";
        for (uint32_t j = 0; j < na; j++) {
            size_t l = strlen(targs);
            snprintf(targs + l, sizeof targs - l, "A%u, ", j);
            l = strlen(params);
            snprintf(params + l, sizeof params - l, ", a%u: A%u", j, j);
            l = strlen(call);
            snprintf(call + l, sizeof call - l, "%sa%u", j ? ", " : "", j);
        }
        snprintf(fargs, sizeof fargs, "%sR", targs);
        const char *pure = be->pure ? "pure " : "";
        int len = snprintf(line, sizeof line,
                           "interface DynBuiltin_%s[%s] { %sfn %s(self%s) R; }\n"
                           "%sfn dyn_builtin_%s[T: DynBuiltin_%s[%s], %s](x: T%s) R { return x.%s(%s); }\n",
                           be->name, fargs, pure, be->name, params, pure, be->name, be->name, fargs, fargs, params,
                           be->name, call);
        for (int j = 0; j < len; j++)
            vec_push(&c->arena, &out, line[j]);
    }
    vec_push(&c->arena, &out, 0);
    return out.items;
}
