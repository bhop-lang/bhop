#include "types.h"

#include <stdio.h>
#include <stdlib.h>

#include "program.h"
#include "cname.h"

/* ---- Interning ------------------------------------------------------------ */

static uint32_t type_hash(const Type *t, const uint32_t *list, uint32_t n)
{
    uint32_t h = hash_bytes(&t->kind, 1);
    h = (h ^ t->flags) * 16777619u;
    h = (h ^ t->a) * 16777619u;
    h = (h ^ (uint32_t)t->n) * 16777619u;
    h = (h ^ (uint32_t)(t->n >> 32)) * 16777619u;
    h = (h ^ n) * 16777619u;
    for (uint32_t i = 0; i < n; i++)
        h = (h ^ list[i]) * 16777619u;
    return h;
}

uint32_t type_list_len(const Compiler *c, TypeId t)
{
    uint32_t l = type_get(c, t)->list;
    return l ? c->types->lists.items[l] : 0;
}

const uint32_t *type_list(const Compiler *c, TypeId t)
{
    uint32_t l = type_get(c, t)->list;
    return l ? &c->types->lists.items[l + 1] : NULL;
}

static bool type_equal(const Compiler *c, TypeId id, const Type *t, const uint32_t *list, uint32_t n)
{
    const Type *u = type_get(c, id);
    if (u->kind != t->kind || u->flags != t->flags || u->a != t->a || u->n != t->n)
        return false;
    if (type_list_len(c, id) != n)
        return false;
    return n == 0 || memcmp(type_list(c, id), list, n * sizeof *list) == 0;
}

static void rehash(Compiler *c)
{
    TypeStore *s = c->types;
    uint32_t n = s->slot_count * 2;
    uint32_t *slots = arena_alloc(&c->arena, n * sizeof *slots);
    for (TypeId id = 1; id < s->types.len; id++) {
        const Type *t = &s->types.items[id];
        uint32_t i = type_hash(t, type_list(c, id), type_list_len(c, id)) & (n - 1);
        while (slots[i])
            i = (i + 1) & (n - 1);
        slots[i] = id;
    }
    s->slots = slots;
    s->slot_count = n;
}

static TypeId type_intern(Compiler *c, Type t, const uint32_t *list, uint32_t n)
{
    TypeStore *s = c->types;
    if ((s->types.len + 1) * 2 > s->slot_count)
        rehash(c);
    uint32_t mask = s->slot_count - 1;
    uint32_t i = type_hash(&t, list, n) & mask;
    while (s->slots[i]) {
        if (type_equal(c, s->slots[i], &t, list, n)) {
            if (type_depth(c, s->slots[i]) > TYPE_MAX_DEPTH)
                c->deep_types++;
            if (type_parts(c, s->slots[i]) > TYPE_MAX_PARTS && t.kind != TY_TARGS)
                c->complex_types++;
            return s->slots[i];
        }
        i = (i + 1) & mask;
    }
    /* The depth (3.10): 1 more than the deepest component. */
    uint32_t d = 0, sz = 0;    /* sz: the sizes of the components */
    switch (t.kind) {
    case TY_CONSTARG: case TY_CLOSARG: case TY_CEXPR:
        break;
    case TY_ERRUNION:
        d = type_depth(c, t.a);
        if (type_depth(c, (TypeId)t.n) > d)
            d = type_depth(c, (TypeId)t.n);
        sz = type_parts(c, t.a) + type_parts(c, (TypeId)t.n);
        break;
    case TY_DYN:
        d = type_depth(c, t.a) ? type_depth(c, t.a) - 1 : 0;   /* the interface's arguments */
        sz = type_parts(c, t.a) ? type_parts(c, t.a) - 1 : 0;
        break;
    case TY_FN: case TY_EXTFN:
        for (uint32_t k = 0; k < n; k += k ? 2 : 1) {
            if (type_depth(c, list[k]) > d)
                d = type_depth(c, list[k]);
            sz += type_parts(c, list[k]);
        }
        break;
    case TY_TUPLE: case TY_IFACE: case TY_TARGS:
        for (uint32_t k = 0; k < n; k++) {
            if (type_depth(c, list[k]) > d)
                d = type_depth(c, list[k]);
            sz += type_parts(c, list[k]);
        }
        break;
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_PAYLOAD: case TY_DISTINCT: {
        /* An instantiation of a generic type: its type arguments, which
         * instantiate_type sets before it makes the type. */
        const Decl *dp = c->prog && t.a < c->prog->decls.len ? decl_get(c, t.a) : NULL;
        if (dp && dp->generic) {
            uint32_t np = decl_get(c, dp->generic)->ntparams;
            for (uint32_t k = 0; k < np; k++) {
                if (type_depth(c, dp->targs[k]) > d)
                    d = type_depth(c, dp->targs[k]);
                sz += type_parts(c, dp->targs[k]);
                if (type_mentions_var(c, dp->targs[k]))
                    t.has_var = true;
            }
        }
        break;
    }
    case TY_ARRAY: case TY_SLICE: case TY_VIEW: case TY_BORROW: case TY_OPTIONAL: case TY_BUF: case TY_PTR:
    case TY_RANGE: case TY_VECTOR: case TY_MATRIX: case TY_TILE: case TY_COMPLEX: case TY_ONCE_FN: case TY_SHARED:
        d = type_depth(c, t.a);
        sz = type_parts(c, t.a);
        break;
    default:
        break;
    }
    /* Whether it mentions an inference variable: through its list (for a
     * function type, also the modes, which are no variables), its a, or a
     * length parameter. */
    t.has_var = t.has_var || t.kind == TY_VAR;
    if (t.kind >= TY_FIRST_CONSTRUCTED && t.kind != TY_VAR) {
        for (uint32_t k = 0; k < n && !t.has_var; k++)
            t.has_var = list[k] < c->types->types.len && type_mentions_var(c, list[k]);
        bool a_type = t.kind != TY_STRUCT && t.kind != TY_ENUM && t.kind != TY_UNION && t.kind != TY_DISTINCT
                      && t.kind != TY_PAYLOAD && t.kind != TY_PARAM && t.kind != TY_IFACE && t.kind != TY_CONSTARG
                      && t.kind != TY_CLOSARG && t.kind != TY_CEXPR;
        if (a_type && t.a < c->types->types.len && type_mentions_var(c, t.a))
            t.has_var = true;
        if ((t.kind == TY_ERRUNION || (t.flags & TYF_PLEN)) && t.n < c->types->types.len
            && type_mentions_var(c, (TypeId)t.n))
            t.has_var = true;
    }
    t.depth = t.kind == TY_CONSTARG || t.kind == TY_CLOSARG || t.kind == TY_CEXPR
                      || t.kind == TY_NONE ? 0 : d >= 65535 ? 65535 : d + 1;
    if (t.depth > TYPE_MAX_DEPTH)
        c->deep_types++;
    t.parts = !t.depth ? 0 : sz >= 65534 ? 65535 : (uint16_t)(sz + 1);
    if (t.parts > TYPE_MAX_PARTS && t.kind != TY_TARGS)
        c->complex_types++;
    t.list = 0;
    if (n) {
        t.list = s->lists.len;
        vec_push(&c->arena, &s->lists, n);
        for (uint32_t k = 0; k < n; k++)
            vec_push(&c->arena, &s->lists, list[k]);
    }
    TypeId id = s->types.len;
    vec_push(&c->arena, &s->types, t);
    s->slots[i] = id;
    return id;
}

void types_init(Compiler *c)
{
    TypeStore *s = arena_alloc(&c->arena, sizeof *s);
    c->types = s;
    s->slot_count = 1024;
    s->slots = arena_alloc(&c->arena, s->slot_count * sizeof *s->slots);
    vec_push(&c->arena, &s->lists, 0);     /* list index 0: the empty list */
    vec_push(&c->arena, &s->types, ((Type){ .kind = TY_NONE }));
    for (uint32_t k = 1; k < TY_FIRST_CONSTRUCTED; k++) {
        TypeId id = type_intern(c, (Type){ .kind = (uint8_t)k }, NULL, 0);
        if (id != k)
            fatal("types_init: primitive %u has id %u", k, id);
    }
}

TypeId type_array(Compiler *c, TypeId elem, uint64_t len)
{
    return type_intern(c, (Type){ .kind = TY_ARRAY, .a = elem, .n = len }, NULL, 0);
}

TypeId type_slice_min(Compiler *c, TypeId elem, bool mut, uint64_t min_len)
{
    return type_intern(c, (Type){ .kind = TY_SLICE, .flags = mut ? TYF_MUT : 0, .a = elem, .n = min_len }, NULL, 0);
}

TypeId type_slice(Compiler *c, TypeId elem, bool mut)
{
    return type_slice_min(c, elem, mut, 0);
}

TypeId type_view(Compiler *c, TypeId elem, uint64_t rank, bool mut)
{
    return type_intern(c, (Type){ .kind = TY_VIEW, .flags = mut ? TYF_MUT : 0, .a = elem, .n = rank }, NULL, 0);
}

TypeId type_borrow(Compiler *c, TypeId target, bool mut)
{
    return type_intern(c, (Type){ .kind = TY_BORROW, .flags = mut ? TYF_MUT : 0, .a = target }, NULL, 0);
}

TypeId type_optional(Compiler *c, TypeId elem)
{
    return type_intern(c, (Type){ .kind = TY_OPTIONAL, .a = elem }, NULL, 0);
}

TypeId type_errunion(Compiler *c, TypeId value, TypeId error)
{
    return type_intern(c, (Type){ .kind = TY_ERRUNION, .a = value, .n = error }, NULL, 0);
}

TypeId type_range(Compiler *c, TypeId elem)
{
    return type_intern(c, (Type){ .kind = TY_RANGE, .a = elem }, NULL, 0);
}

TypeId type_buf(Compiler *c, TypeId elem)
{
    return type_intern(c, (Type){ .kind = TY_BUF, .a = elem }, NULL, 0);
}

TypeId type_ptr(Compiler *c, TypeId target, bool is_const)
{
    return type_intern(c, (Type){ .kind = TY_PTR, .flags = is_const ? TYF_CONST : 0, .a = target }, NULL, 0);
}

TypeId type_vector(Compiler *c, TypeId elem, uint32_t lanes)
{
    return type_intern(c, (Type){ .kind = TY_VECTOR, .a = elem, .n = lanes }, NULL, 0);
}

TypeId type_matrix(Compiler *c, TypeId elem, uint32_t rows, uint32_t cols)
{
    return type_intern(c, (Type){ .kind = TY_MATRIX, .a = elem, .n = rows | cols << 8 }, NULL, 0);
}

TypeId type_tile(Compiler *c, TypeId elem, uint32_t rows, uint32_t cols)
{
    return type_intern(c, (Type){ .kind = TY_TILE, .a = elem, .n = rows | cols << 8 }, NULL, 0);
}

TypeId type_complex(Compiler *c, TypeId elem)
{
    return type_intern(c, (Type){ .kind = TY_COMPLEX, .a = elem }, NULL, 0);
}

TypeId type_dyn(Compiler *c, TypeId iface, bool mut)
{
    return type_intern(c, (Type){ .kind = TY_DYN, .flags = mut ? TYF_MUT : 0, .a = iface }, NULL, 0);
}

TypeId type_once_fn(Compiler *c, TypeId signature)
{
    return type_intern(c, (Type){ .kind = TY_ONCE_FN, .a = signature }, NULL, 0);
}

TypeId type_shared(Compiler *c, TypeId target)
{
    return type_intern(c, (Type){ .kind = TY_SHARED, .a = target }, NULL, 0);
}

bool type_shared_indirect(const Compiler *c, TypeId t)
{
    TypeKind k = type_kind(c, type_elem(c, t));
    return type_kind(c, t) == TY_SHARED && (k == TY_DYN || k == TY_FN);
}

bool type_opt_niche(const Compiler *c, TypeId t)
{
    if (type_kind(c, t) != TY_OPTIONAL)
        return false;
    TypeKind k = type_kind(c, type_underlying(c, type_elem(c, t)));
    return k == TY_SHARED || k == TY_PTR || k == TY_CSTR || k == TY_EXTFN;
}

TypeId type_tuple(Compiler *c, const TypeId *elems, uint32_t n)
{
    return type_intern(c, (Type){ .kind = TY_TUPLE }, elems, n);
}

TypeId type_fn(Compiler *c, TypeId ret, const TypeId *params, const uint8_t *modes, uint32_t n)
{
    uint32_t buf[64];
    uint32_t *list = 1 + 2 * n <= 64 ? buf : arena_alloc(&c->arena, (1 + 2 * n) * sizeof *list);
    list[0] = ret;
    for (uint32_t i = 0; i < n; i++) {
        list[1 + 2 * i] = params[i];
        list[2 + 2 * i] = modes ? modes[i] : PM_BORROW;
    }
    return type_intern(c, (Type){ .kind = TY_FN }, list, 1 + 2 * n);
}

TypeId type_extfn(Compiler *c, TypeId ret, const TypeId *params, uint32_t n)
{
    TypeId ft = type_fn(c, ret, params, NULL, n);
    return type_intern(c, (Type){ .kind = TY_EXTFN }, type_list(c, ft), type_list_len(c, ft));
}

TypeId type_fn_with_purity(Compiler *c, TypeId t, Purity p)
{
    Type ty = *type_get(c, t);
    ty.flags = (uint8_t)((ty.flags & ~(TYF_PURE | TYF_HERMETIC))
                         | (p == PUR_PURE ? TYF_PURE : p == PUR_HERMETIC ? TYF_HERMETIC : 0));
    uint32_t n = type_list_len(c, t);
    uint32_t *list = arena_alloc(&c->arena, (n + 1) * sizeof *list);
    if (n)
        memcpy(list, type_list(c, t), n * sizeof *list);
    ty.list = 0;
    return type_intern(c, ty, list, n);
}

TypeId type_block(Compiler *c, const TypeId *params, const uint8_t *modes, uint32_t n)
{
    TypeId t = type_fn(c, TY_BOOL, params, modes, n);
    Type ty = *type_get(c, t);
    ty.flags |= TYF_BLOCK;
    uint32_t len = type_list_len(c, t);
    uint32_t *list = arena_alloc(&c->arena, (len + 1) * sizeof *list);
    if (len)
        memcpy(list, type_list(c, t), len * sizeof *list);
    ty.list = 0;
    return type_intern(c, ty, list, len);
}

bool type_is_block(const Compiler *c, TypeId t)
{
    return t && type_kind(c, t) == TY_FN && (type_get(c, t)->flags & TYF_BLOCK);
}

Purity type_fn_purity(const Compiler *c, TypeId t)
{
    uint8_t f = type_get(c, t)->flags;
    return f & TYF_PURE ? PUR_PURE : f & TYF_HERMETIC ? PUR_HERMETIC : PUR_NONE;
}

TypeId type_nominal(Compiler *c, TypeKind kind, uint32_t decl)
{
    return type_intern(c, (Type){ .kind = (uint8_t)kind, .a = decl }, NULL, 0);
}

TypeId type_var(Compiler *c, uint32_t number)
{
    return type_intern(c, (Type){ .kind = TY_VAR, .a = number }, NULL, 0);
}

TypeId type_rebuild(Compiler *c, TypeId t, TypeId a, uint64_t n, const TypeId *list, uint32_t len)
{
    Type ty = *type_get(c, t);
    ty.a = a;
    ty.n = n;
    ty.list = 0;
    return type_intern(c, ty, list, len);
}

TypeId type_make(Compiler *c, uint8_t kind, uint8_t flags, uint32_t a, uint64_t n, const uint32_t *list,
                 uint32_t len)
{
    return type_intern(c, (Type){ .kind = kind, .flags = flags, .a = a, .n = n }, list, len);
}

TypeId type_param(Compiler *c, uint32_t owner, uint32_t index)
{
    return type_intern(c, (Type){ .kind = TY_PARAM, .a = owner, .n = index }, NULL, 0);
}

TypeId type_iface(Compiler *c, uint32_t decl, uint32_t pred, const TypeId *args, uint32_t n)
{
    Type t = { .kind = TY_IFACE, .a = decl };
    if (!decl) {
        t.flags = TYF_PRED;
        t.n = pred;
    }
    return type_intern(c, t, args, n);
}

TypeId type_constarg(Compiler *c, TypeId int_type, uint64_t bits)
{
    return type_intern(c, (Type){ .kind = TY_CONSTARG, .a = int_type, .n = bits }, NULL, 0);
}

TypeId type_closarg(Compiler *c, uint32_t decl, uint64_t n, const TypeId *args, uint32_t nargs)
{
    return type_intern(c, (Type){ .kind = TY_CLOSARG, .a = decl, .n = n }, args, nargs);
}

TypeId type_cexpr(Compiler *c, uint32_t form, TypeId ty, uint64_t n, const TypeId *list, uint32_t len)
{
    return type_intern(c, (Type){ .kind = TY_CEXPR, .a = form | ty << 8, .n = n }, list, len);
}

TypeId type_targs(Compiler *c, const TypeId *args, uint32_t n)
{
    return type_intern(c, (Type){ .kind = TY_TARGS }, args, n);
}

TypeId type_array_plen(Compiler *c, TypeId elem, TypeId len)
{
    if (len == TY_ERROR || elem == TY_ERROR)
        return TY_ERROR;
    if (type_kind(c, len) == TY_CONSTARG)
        return type_array(c, elem, type_get(c, len)->n);
    return type_intern(c, (Type){ .kind = TY_ARRAY, .flags = TYF_PLEN, .a = elem, .n = len }, NULL, 0);
}

TypeId type_vector_plen(Compiler *c, TypeId elem, TypeId len)
{
    if (len == TY_ERROR || elem == TY_ERROR)
        return TY_ERROR;
    if (type_kind(c, len) == TY_CONSTARG) {
        uint64_t n = type_get(c, len)->n;
        if (n < 2 || n > 64) {
            /* An instantiation of `vec[T, N]` with N outside 2..64:
             * `invalid-builtin-type-argument` at the instantiating use,
             * which the checker reports (8.4). */
            c->lane_errors++;
            n = 2;
        }
        return type_vector(c, elem, (uint32_t)n);
    }
    return type_intern(c, (Type){ .kind = TY_VECTOR, .flags = TYF_PLEN, .a = elem, .n = len }, NULL, 0);
}

TypeId type_matrix_plen(Compiler *c, TypeId elem, TypeId rows, TypeId cols)
{
    if (rows == TY_ERROR || cols == TY_ERROR || elem == TY_ERROR)
        return TY_ERROR;
    if (type_kind(c, rows) == TY_CONSTARG && type_kind(c, cols) == TY_CONSTARG) {
        uint64_t r = type_get(c, rows)->n, k = type_get(c, cols)->n;
        if (r < 2 || r > 4 || k < 2 || k > 4) {
            /* An instantiation of `mat[T, R, C]` with R or C outside 2..4,
             * reported at the instantiating use as a lane count is (8.4). */
            c->lane_errors++;
            return TY_ERROR;
        }
        return type_matrix(c, elem, (uint32_t)r, (uint32_t)k);
    }
    TypeId dims[2] = { rows, cols };
    return type_intern(c, (Type){ .kind = TY_MATRIX, .flags = TYF_PLEN, .a = elem, .n = type_targs(c, dims, 2) },
                       NULL, 0);
}

TypeId type_vector_like(Compiler *c, TypeId t, TypeId elem)
{
    const Type *ty = type_get(c, t);
    return (ty->flags & TYF_PLEN) ? type_vector_plen(c, elem, (TypeId)ty->n) : type_vector(c, elem, (uint32_t)ty->n);
}

TypeId type_payload(Compiler *c, uint32_t enum_decl, uint32_t variant)
{
    return type_intern(c, (Type){ .kind = TY_PAYLOAD, .a = enum_decl, .n = variant }, NULL, 0);
}

TypeId type_fn_ret(const Compiler *c, TypeId fn) { return type_list(c, fn)[0]; }
uint32_t type_fn_param_count(const Compiler *c, TypeId fn) { return (type_list_len(c, fn) - 1) / 2; }
TypeId type_fn_param(const Compiler *c, TypeId fn, uint32_t i) { return type_list(c, fn)[1 + 2 * i]; }
ParamMode type_fn_param_mode(const Compiler *c, TypeId fn, uint32_t i)
{
    return (ParamMode)type_list(c, fn)[2 + 2 * i];
}

/* ---- Classification ------------------------------------------------------- */

bool type_is_integer(TypeId t) { return t >= TY_I8 && t <= TY_USIZE; }
bool type_is_signed(TypeId t) { return t >= TY_I8 && t <= TY_ISIZE; }
bool type_is_float(TypeId t) { return t >= TY_F16 && t <= TY_F64; }

uint32_t type_bits(TypeId t)
{
    switch (t) {
    case TY_I8: case TY_U8: return 8;
    case TY_I16: case TY_U16: case TY_F16: case TY_BF16: return 16;
    case TY_I32: case TY_U32: case TY_F32: return 32;
    case TY_I64: case TY_U64: case TY_ISIZE: case TY_USIZE: case TY_F64: return 64;
    case TY_I128: case TY_U128: return 128;
    default: return 0;
    }
}

TypeId type_underlying(const Compiler *c, TypeId t)
{
    /* Distinct types are resolved acyclically by program_resolve, so this
     * terminates; the bound guards against an unresolved declaration. */
    for (int i = 0; i < 64 && type_kind(c, t) == TY_DISTINCT; i++) {
        TypeId base = c->prog->decls.items[type_decl(c, t)].base;
        if (!base)
            return TY_ERROR;
        t = base;
    }
    return t;
}

TypeId type_op_underlying(const Compiler *c, TypeId t)
{
    if (type_kind(c, t) != TY_DISTINCT)
        return t;
    TypeId base = c->prog->decls.items[type_decl(c, t)].base;
    if (!base)
        return TY_ERROR;
    return type_kind(c, base) == TY_DISTINCT ? t : base;
}

TypeId type_c_enum_int(const Compiler *c, TypeId t)
{
    if (type_kind(c, t) != TY_ENUM)
        return 0;
    return c->prog->decls.items[type_decl(c, t)].base;
}

uint32_t type_drop(const Compiler *c, TypeId t)
{
    TypeKind k = type_kind(c, t);
    if (k != TY_STRUCT && k != TY_ENUM)
        return 0;
    const Decl *d = &c->prog->decls.items[type_get(c, t)->a];
    if (d->generic)
        d = &c->prog->decls.items[d->generic];
    return d->drop;
}

/* Value kind (3.1) and task-free data (11.2) have different dependency
 * graphs: a shared handle's kind never depends on its target's kind,
 * but its authority does. Both use the coinductive memoizer below, with
 * separate keys (2*t for kind, 2*t+1 for authority). Authority uses only
 * KP_NOSEND; value kind uses only bits 0-1. */
enum { KP_NOSEND = 4 };

static uint8_t class_rec(Compiler *c, TypeId t, uint32_t *low, bool authority);
static uint8_t class_body(Compiler *c, TypeId t, uint32_t *low, bool authority);

static uint8_t kp_join(uint8_t a, uint8_t b)
{
    uint8_t ca = a & 3, cb = b & 3;
    return (uint8_t)((ca > cb ? ca : cb) | ((a | b) & KP_NOSEND));
}

/* Only whether a component is sendable: the class of what a borrow or a
 * buffer points at is not its own. */
static uint8_t kp_send_of(Compiler *c, TypeId t, uint32_t *low, bool authority)
{
    return authority ? class_rec(c, t, low, true) & KP_NOSEND : 0;
}

/* The packed class of t from its own declaration and its components'
 * (class_rec), lowering *low to the stack position of any component still
 * being decided. */
static uint8_t class_local(Compiler *c, TypeId t, uint32_t *low, bool authority)
{
    /* `str` is managed. Borrows and slices are second-class, and so is
     * anything containing one; a struct cannot (it is not a view struct).
     * A struct or enum with a `drop` method is owned (7.4). Structs,
     * unions and payloads take the most demanding class of their fields,
     * so an owned field makes a managed struct owned (7.1). Authority
     * follows stored components, not phantom generic arguments. */
    TypeKind tk = type_kind(c, t);
    TypeId boxed = box_target(c, t);
    if (boxed && type_kind(c, boxed) == TY_DYN)
        return authority ? kp_send_of(c, boxed, low, true) : TC_OWNED;
    if (authority)
        return class_body(c, t, low, true) & KP_NOSEND;
    bool second = false;
    if (tk == TY_STRUCT || tk == TY_ENUM || tk == TY_UNION) {
        /* An instance of a generic type with a second-class type argument
         * is second-class (8.2), even one with a `drop` method (which
         * type_needs_drop still reports). */
        const Decl *d = &c->prog->decls.items[type_decl(c, t)];
        if (d->generic) {
            uint32_t n = c->prog->decls.items[d->generic].ntparams;
            for (uint32_t i = 0; i < n; i++)
                /* Parameter-only syntax is independent of stored-field
                 * recursion. Following an argument as a storage edge would
                 * incorrectly taint Phantom[Controller] in a recursive SCC. */
                if (type_po_bad(c, d->targs[i], false))
                    second = true;
        }
    }
    uint8_t v = class_body(c, t, low, false) & 3;
    if (second)
        return (uint8_t)((v & KP_NOSEND) | TC_SECOND_CLASS);
    if (type_drop(c, t))
        return (uint8_t)((v & KP_NOSEND) | TC_OWNED);
    return v;
}

static uint8_t class_body(Compiler *c, TypeId t, uint32_t *low, bool authority)
{
    TypeKind tk = type_kind(c, t);
    switch (tk) {
    case TY_STR:
        return TC_MANAGED;
    case TY_ONCE_FN:
        return TC_OWNED;
    case TY_SHARED:
        /* Stored functions prove their captures at formation (5.11). A
         * function signature is not stored payload. Other shared data
         * must retain its target's authority restriction. */
        return (uint8_t)(TC_MANAGED | (type_kind(c, type_elem(c, t)) == TY_FN
                         ? 0 : kp_send_of(c, type_elem(c, t), low, authority)));
    case TY_ANYERROR:
        /* `Error` refers to an immutable, counted heap copy of the error
         * it was made from (9.5): copying it copies the reference. */
        return TC_MANAGED;
    case TY_DYN:
        return (uint8_t)(TC_SECOND_CLASS |
            (iface_includes(c, type_elem(c, t), type_iface(c, 0, PI_SEND, NULL, 0)) ? 0 : KP_NOSEND));
    case TY_FN: case TY_FORMATTER:
        return TC_SECOND_CLASS | KP_NOSEND;
    case TY_SLICE: case TY_VIEW:
        return (uint8_t)(TC_SECOND_CLASS | kp_send_of(c, type_elem(c, t), low, authority));
    case TY_BORROW:
        return TC_SECOND_CLASS | KP_NOSEND;
    case TY_BUF:
        return kp_send_of(c, type_elem(c, t), low, authority);
    case TY_PTR: case TY_EXTFN: case TY_CVOID:
        return TC_PLAIN;            /* 3.8, whatever it points to */
    case TY_DISTINCT:
        return class_rec(c, type_underlying(c, t), low, authority);
    case TY_STRUCT: case TY_UNION: case TY_PAYLOAD: {
        const Type *ty = type_get(c, t);
        const Decl *d = &c->prog->decls.items[ty->a];
        if (d->recursive)
            return TC_PLAIN;
        uint32_t first = d->first, count = d->count;
        if (ty->kind == TY_PAYLOAD) {
            const Variant *v = &c->prog->variants.items[d->first + (uint32_t)ty->n];
            first = v->first_field;
            count = v->field_count;
        }
        /* Scheduler capabilities are controller-local even though their
         * runtime representation contains only plain words. */
        uint8_t k = ((c->prog->task_decl && (ty->a == c->prog->task_decl || d->generic == c->prog->task_decl))
                     || (c->prog->scope_decl && ty->a == c->prog->scope_decl)) ? KP_NOSEND : TC_PLAIN;
        for (uint32_t i = 0; i < count; i++) {
            TypeId ft = c->prog->fields.items[first + i].type;
            if (ft && c->prog->fields.items[first + i].indirect)
                /* Allocated when built: never plain (4.4). */
                k = kp_join(k, (uint8_t)(TC_OWNED | (class_rec(c, ft, low, authority) & KP_NOSEND)));
            else if (ft)
                k = kp_join(k, class_rec(c, ft, low, authority));
        }
        return k;
    }
    case TY_ENUM: {
        const Decl *d = &c->prog->decls.items[type_get(c, t)->a];
        if (d->recursive || d->base)
            return TC_PLAIN;
        uint8_t k = TC_PLAIN;
        for (uint32_t v = 0; v < d->count; v++)
            k = kp_join(k, class_rec(c, type_payload(c, type_get(c, t)->a, v), low, authority));
        return k;
    }
    case TY_ARRAY: case TY_OPTIONAL:
        return class_rec(c, type_elem(c, t), low, authority);
    case TY_PARAM: {
        /* Storage and controller authority are independent: an unconstrained
         * type parameter may hold a Task even though it is storable. */
        const Decl *d = &c->prog->decls.items[type_get(c, t)->a];
        uint32_t i = (uint32_t)type_get(c, t)->n;
        if (i < d->ntparams) {
            TParam tp = d->tparams[i];
            if (tp.const_type)
                return TC_PLAIN;
            if (tp.scoped)
                return TC_SECOND_CLASS | KP_NOSEND;
            TypeId plain = type_iface(c, 0, PI_PLAIN, NULL, 0);
            TypeId send = type_iface(c, 0, PI_SEND, NULL, 0);
            bool sendable = false;
            for (uint32_t b = 0; b < tp.nbounds; b++) {
                if (iface_includes(c, tp.bounds[b], plain))
                    return TC_PLAIN;
                sendable |= iface_includes(c, tp.bounds[b], send);
            }
            if (sendable)
                return TC_OWNED;
        }
        return TC_OWNED | KP_NOSEND;
    }
    case TY_ERRUNION:
        return kp_join(class_rec(c, type_elem(c, t), low, authority), class_rec(c, type_err(c, t), low, authority));
    case TY_TUPLE: {
        uint8_t k = TC_PLAIN;
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            k = kp_join(k, class_rec(c, type_list(c, t)[i], low, authority));
        return k;
    }
    default:
        return TC_PLAIN;
    }
}

/* Kind and authority, memoized independently per type (DESIGN.md 3.4).
 * A recursive component is decided coinductively: undecided nodes start
 * at plain (kind graph) or task-free (authority graph). Nodes mutually
 * dependent in that graph form a strongly connected component, found by
 * Tarjan's algorithm, and take the join of their own findings. (The first of them
 * alone may have met the others only while they were being decided, as
 * `Box[E]` meets `List[E]` when E has a `Box[E]` and a `List[E]`.) Before program_resolve
 * has found every `drop` method and recursive type
 * (Program.cycles_checked), classes may still change, so what one call
 * learns is forgotten when it returns. Bound: each type's components are
 * visited once per memo lifetime. */
static void class_room(Compiler *c, TypeId t)
{
    TypeStore *s = c->types;
    if (t < s->cls_cap)
        return;
    uint32_t cap = s->cls_cap ? s->cls_cap : 1024;
    while (cap <= t || cap < s->types.len)
        cap *= 2;
    uint8_t *st = arena_alloc(&c->arena, cap);
    uint32_t *pos = arena_alloc(&c->arena, cap * sizeof *pos);
    if (s->cls_cap) {
        memcpy(st, s->cls_state, s->cls_cap);
        memcpy(pos, s->cls_pos, s->cls_cap * sizeof *pos);
    }
    s->cls_state = st;
    s->cls_pos = pos;
    s->cls_cap = cap;
}

enum { CLS_UNKNOWN = 0, CLS_DECIDING = 0xFF };   /* else the packed class + 1 */

static uint8_t class_rec(Compiler *c, TypeId t, uint32_t *low, bool authority)
{
    TypeStore *s = c->types;
    uint32_t key = 2 * t + authority;
    class_room(c, key);
    uint8_t st = s->cls_state[key];
    if (st == CLS_DECIDING) {
        if (s->cls_pos[key] < *low)
            *low = s->cls_pos[key];
        return TC_PLAIN;
    }
    if (st != CLS_UNKNOWN)
        return (uint8_t)(st - 1);
    uint32_t me = s->cls_stack.len, mylow = UINT32_MAX;
    vec_push(&c->arena, &s->cls_stack, key);
    vec_push(&c->arena, &s->cls_vals, 0);
    s->cls_state[key] = CLS_DECIDING;
    s->cls_pos[key] = me;
    uint8_t v = class_local(c, t, &mylow, authority);
    if (mylow < me) {
        /* Part of a component whose first type is further up: decided
         * with it. */
        s->cls_vals.items[me] = v;
        if (mylow < *low)
            *low = mylow;
        return v;
    }
    for (uint32_t i = me + 1; i < s->cls_stack.len; i++)
        v = kp_join(v, s->cls_vals.items[i]);
    for (uint32_t i = me; i < s->cls_stack.len; i++) {
        TypeId m = s->cls_stack.items[i];
        s->cls_state[m] = (uint8_t)(v + 1);
        if (!c->prog->cycles_checked)
            vec_push(&c->arena, &s->cls_log, m);
    }
    s->cls_stack.len = me;
    s->cls_vals.len = me;
    return v;
}

static uint8_t class_packed(const Compiler *cc, TypeId t, bool authority)
{
    Compiler *c = (Compiler *)cc;
    TypeStore *s = c->types;
    bool top = s->cls_stack.len == 0;
    uint32_t low = UINT32_MAX;
    uint8_t v = class_rec(c, t, &low, authority);
    if (top && s->cls_log.len) {
        for (uint32_t i = 0; i < s->cls_log.len; i++)
            s->cls_state[s->cls_log.items[i]] = CLS_UNKNOWN;
        s->cls_log.len = 0;
    }
    return v;
}

TypeClass type_class(const Compiler *c, TypeId t)
{
    return (TypeClass)(class_packed(c, t, false) & 3);
}

bool type_sendable(const Compiler *c, TypeId t)
{
    return !(class_packed(c, t, true) & KP_NOSEND);
}

static bool needs_drop_rec(const Compiler *c, TypeId t, int depth);

/* needs_drop_rec once per type: shared parts are walked once. */
static bool needs_drop(const Compiler *cc, TypeId t, int depth)
{
    Compiler *c = (Compiler *)cc;
    TypeStore *s = c->types;
    if (t < s->drop_memo.len && s->drop_memo.items[t])
        return s->drop_memo.items[t] == 2;
    bool r = needs_drop_rec(c, t, depth);
    if (depth > 200)
        return r;                   /* cut off, not known */
    while (s->drop_memo.len <= t)
        vec_push(&c->arena, &s->drop_memo, 0);
    s->drop_memo.items[t] = r ? 2 : 1;
    return r;
}

static bool needs_drop_rec(const Compiler *c, TypeId t, int depth)
{
    if (depth > 200)
        return false;
    if (type_drop(c, t))
        return true;
    const Type *ty = type_get(c, t);
    switch (ty->kind) {
    case TY_ANYERROR: case TY_ONCE_FN: case TY_SHARED: case TY_STR:
        return true;
    case TY_DISTINCT:
        return needs_drop(c, type_underlying(c, t), depth + 1);
    case TY_STRUCT: case TY_UNION: case TY_PAYLOAD: {
        const Decl *d = &c->prog->decls.items[ty->a];
        if (d->recursive)
            return false;
        uint32_t first = d->first, count = d->count;
        if (ty->kind == TY_PAYLOAD) {
            const Variant *v = &c->prog->variants.items[d->first + (uint32_t)ty->n];
            first = v->first_field;
            count = v->field_count;
        }
        for (uint32_t i = 0; i < count; i++) {
            TypeId ft = c->prog->fields.items[first + i].type;
            if (ft && (c->prog->fields.items[first + i].indirect || needs_drop(c, ft, depth + 1)))
                return true;
        }
        return false;
    }
    case TY_ENUM: {
        const Decl *d = &c->prog->decls.items[ty->a];
        if (d->recursive || d->base)
            return false;
        for (uint32_t v = 0; v < d->count; v++)
            if (needs_drop(c, type_payload((Compiler *)c, ty->a, v), depth + 1))
                return true;
        return false;
    }
    case TY_ARRAY: case TY_OPTIONAL:
        return needs_drop(c, ty->a, depth + 1);
    case TY_ERRUNION:
        return needs_drop(c, ty->a, depth + 1) || needs_drop(c, (TypeId)ty->n, depth + 1);
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            if (needs_drop(c, type_list(c, t)[i], depth + 1))
                return true;
        return false;
    default:
        return false;
    }
}

bool type_needs_drop(const Compiler *c, TypeId t)
{
    return needs_drop(c, t, 0);
}

uint8_t *type_memo(const Compiler *cc, TypeMemo w, TypeId t)
{
    Compiler *c = (Compiler *)cc;
    TypeStore *s = c->types;
    while (s->walk_memo[w].len <= t)
        vec_push(&c->arena, &s->walk_memo[w], 0);
    return &s->walk_memo[w].items[t];
}

static bool fn_memo(const Compiler *c, TypeMemo w, TypeId t, bool (*rec)(const Compiler *, TypeId))
{
    if (!t || t == TY_ERROR)
        return false;
    uint8_t m = *type_memo(c, w, t);
    if (m)
        return m == 2;
    if (stack_deep())
        return false;
    *type_memo(c, w, t) = 3;
    bool r = rec(c, t);
    *type_memo(c, w, t) = r ? 2 : 1;
    return r;
}



typedef struct FnFrame {
    TypeId t;
    uint32_t idx, low;          /* Tarjan's numbers */
    uint32_t start, next, end;  /* its components: kids[start, end) */
    bool val;                   /* it, or a settled component, has a fn */
} FnFrame;

static bool targs_any(const Compiler *c, const Type *ty, bool (*f)(const Compiler *, TypeId))
{
    const Decl *d = &c->prog->decls.items[ty->a];
    if (!d->generic || !d->targs)
        return false;
    uint32_t n = c->prog->decls.items[d->generic].ntparams;
    for (uint32_t i = 0; i < n; i++)
        if (f(c, d->targs[i]))
            return true;
    return false;
}

bool type_is_mut_view(const Compiler *c, TypeId t)
{
    if (!t || t == TY_ERROR)
        return false;
    const Type *ty = type_get(c, t);
    switch (ty->kind) {
    case TY_BORROW: case TY_SLICE: case TY_VIEW: case TY_DYN:
        return (ty->flags & TYF_MUT) != 0;
    default:
        return false;
    }
}


static bool list_any(const Compiler *c, TypeId t, bool (*f)(const Compiler *, TypeId))
{
    for (uint32_t i = 0; i < type_list_len(c, t); i++)
        if (f(c, type_list(c, t)[i]))
            return true;
    return false;
}

static bool grants_mut_rec(const Compiler *c, TypeId t)
{
    const Type *ty = type_get(c, t);
    switch (ty->kind) {
    case TY_BORROW: case TY_SLICE: case TY_VIEW: case TY_DYN:
        return (ty->flags & TYF_MUT) != 0;
    case TY_OPTIONAL: case TY_ERRUNION:
        return type_grants_mut(c, ty->a);
    case TY_TUPLE:
        return list_any(c, t, type_grants_mut);
    default:
        return false;
    }
}

bool type_grants_mut(const Compiler *c, TypeId t)
{
    return fn_memo(c, TM_GRANTS_MUT, t, grants_mut_rec);
}

/* Whether t is C-compatible (13.2): a scalar of C's sizes, a raw pointer,
 * `extern fn` or `cstr` or an optional of one, a C-style enum, or a struct
 * or union whose fields are C-compatible or arrays of such. Asked once
 * every field is resolved (program.c's pending_c_types). */
static bool c_compat_rec(const Compiler *c, TypeId t);

static bool c_field_ok(const Compiler *c, TypeId t)
{
    while (type_kind(c, t) == TY_ARRAY)
        t = type_get(c, t)->a;
    return type_c_compatible(c, t);
}

static bool c_compat_rec(const Compiler *c, TypeId t)
{
    const Type *ty = type_get(c, t);
    switch (ty->kind) {
    case TY_BOOL: case TY_I8: case TY_I16: case TY_I32: case TY_I64: case TY_ISIZE:
    case TY_U8: case TY_U16: case TY_U32: case TY_U64: case TY_USIZE: case TY_F32: case TY_F64:
    case TY_CSTR: case TY_EXTFN:
        return true;
    case TY_PTR:
        if (type_kind(c, ty->a) == TY_DISTINCT && c->prog->decls.items[ty->a ? type_decl(c, ty->a) : 0].is_refinement)
            return false;
        return true;
    case TY_OPTIONAL: {
        TypeKind k = type_kind(c, ty->a);
        return k == TY_PTR || k == TY_CSTR || k == TY_EXTFN;
    }
    case TY_ENUM:
        return c->prog->decls.items[ty->a].base != 0;      /* C-style */
    case TY_STRUCT: case TY_UNION: {
        const Decl *dp = &c->prog->decls.items[ty->a];
        if (dp->recursive)
            return false;
        for (uint32_t i = 0; i < dp->count; i++)
            if (!c_field_ok(c, c->prog->fields.items[dp->first + i].type))
                return false;
        return true;
    }
    default:
        return false;
    }
}

bool type_c_compatible(const Compiler *c, TypeId t)
{
    return fn_memo(c, TM_C_COMPAT, t, c_compat_rec);
}

bool type_is_param_only(const Compiler *c, TypeId t)
{
    switch (type_kind(c, t)) {
    case TY_SLICE: case TY_VIEW: case TY_DYN: case TY_FN:
        return true;
    case TY_STRUCT:
        return c->prog->scope_decl && type_get(c, t)->a == c->prog->scope_decl;
    default:
        return false;
    }
}

bool type_is_scoped_param(const Compiler *c, TypeId t)
{
    if (!t || t == TY_ERROR || type_kind(c, t) != TY_PARAM)
        return false;
    const Type *ty = type_get(c, t);
    const Decl *d = &c->prog->decls.items[ty->a];
    return ty->n < d->ntparams && d->tparams && d->tparams[ty->n].scoped;
}

static bool has_scoped_param_rec(const Compiler *c, TypeId t, int depth)
{
    if (!t || t == TY_ERROR || depth > 64)
        return false;
    const Type *ty = type_get(c, t);
    switch (ty->kind) {
    case TY_PARAM:
        return type_is_scoped_param(c, t);
    case TY_BORROW: case TY_SLICE: case TY_VIEW: case TY_ARRAY: case TY_OPTIONAL:
    case TY_SHARED: case TY_PTR: case TY_RANGE: case TY_BUF: case TY_DYN: case TY_ONCE_FN:
        return has_scoped_param_rec(c, ty->a, depth + 1);
    case TY_ERRUNION:
        return has_scoped_param_rec(c, ty->a, depth + 1)
            || has_scoped_param_rec(c, (TypeId)ty->n, depth + 1);
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            if (has_scoped_param_rec(c, type_list(c, t)[i], depth + 1))
                return true;
        return false;
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_DISTINCT: {
        const Decl *d = &c->prog->decls.items[ty->a];
        if (d->generic && d->targs) {
            uint32_t n = c->prog->decls.items[d->generic].ntparams;
            for (uint32_t i = 0; i < n; i++)
                if (has_scoped_param_rec(c, d->targs[i], depth + 1))
                    return true;
        }
        return false;
    }
    case TY_FN:
        if (has_scoped_param_rec(c, type_fn_ret(c, t), depth + 1))
            return true;
        for (uint32_t i = 0; i < type_fn_param_count(c, t); i++)
            if (has_scoped_param_rec(c, type_fn_param(c, t, i), depth + 1))
                return true;
        return false;
    default:
        return false;
    }
}

bool type_has_scoped_param(const Compiler *c, TypeId t)
{
    return has_scoped_param_rec(c, t, 0);
}

static bool scoped_walk(const Compiler *c, TypeId t, bool exclusive)
{
    bool (*contains)(const Compiler *, TypeId) = exclusive ? type_has_exclusive_ref : type_is_scoped;
    const Type *ty = type_get(c, t);
    switch (ty->kind) {
    case TY_BORROW:
        return !exclusive || (ty->flags & TYF_MUT);
    case TY_PARAM:
        return !exclusive && type_is_scoped_param(c, t);
    case TY_DISTINCT:
        return contains(c, type_underlying(c, t));
    case TY_ARRAY: case TY_OPTIONAL:
        return contains(c, ty->a);
    case TY_ERRUNION:
        return contains(c, ty->a) || contains(c, (TypeId)ty->n);
    case TY_TUPLE:
        return list_any(c, t, contains);
    case TY_STRUCT: case TY_UNION: case TY_PAYLOAD: {
        const Decl *d = &c->prog->decls.items[ty->a];
        if (d->recursive)
            return false;
        uint32_t first = d->first, count = d->count;
        if (ty->kind == TY_PAYLOAD) {
            const Variant *v = &c->prog->variants.items[d->first + (uint32_t)ty->n];
            first = v->first_field;
            count = v->field_count;
        }
        for (uint32_t i = 0; i < count; i++)
            if (contains(c, c->prog->fields.items[first + i].type))
                return true;
        return false;
    }
    case TY_ENUM: {
        const Decl *d = &c->prog->decls.items[ty->a];
        if (d->recursive || d->base)
            return false;
        for (uint32_t v = 0; v < d->count; v++)
            if (contains(c, type_payload((Compiler *)c, ty->a, v)))
                return true;
        return false;
    }
    default:
        return false;
    }
}

static bool scoped_rec(const Compiler *c, TypeId t)
{
    return scoped_walk(c, t, false);
}

static bool exclusive_rec(const Compiler *c, TypeId t)
{
    return scoped_walk(c, t, true);
}

bool type_has_exclusive_ref(const Compiler *c, TypeId t)
{
    return fn_memo(c, TM_EXCLUSIVE_REF, t, exclusive_rec);
}

bool type_is_scoped(const Compiler *c, TypeId t)
{
    return fn_memo(c, TM_SCOPED, t, scoped_rec);
}

static bool po_bad_rec(const Compiler *c, TypeId t);

static bool po_bad_any(const Compiler *c, TypeId t)
{
    return fn_memo(c, TM_PO_BAD, t, po_bad_rec);
}

/* The parts of a parameter-only type t, which is in a position that
 * allows it. */
static bool po_parts_bad(const Compiler *c, TypeId t)
{
    const Type *ty = type_get(c, t);
    switch (ty->kind) {
    case TY_SLICE: case TY_VIEW:
        /* No element of a slice or view is one (3.6); an argument pack's
         * `[]dyn I` is made by the parameter, not written (4.2). */
        return po_bad_any(c, ty->a);
    case TY_BORROW:
        return type_po_bad(c, ty->a, true);
    case TY_DYN:
        return po_bad_any(c, ty->a);
    case TY_FN:
        if (po_bad_any(c, type_fn_ret(c, t)))
            return true;
        for (uint32_t i = 0; i < type_fn_param_count(c, t); i++) {
            TypeId p = type_fn_param(c, t, i);
            ParamMode m = type_fn_param_mode(c, t, i);
            /* The last parameter of a function with an argument pack is
             * its `[]dyn I` (4.2). */
            if (i + 1 == type_fn_param_count(c, t) && type_kind(c, p) == TY_SLICE
                && type_kind(c, type_elem(c, p)) == TY_DYN && !po_bad_any(c, type_elem(c, type_elem(c, p))))
                continue;
            if (type_po_bad(c, p, true))
                return true;
            /* Read-only, except `mut dyn I` (3.6, 4.2). */
            if (m != PM_BORROW && type_is_param_only(c, p) && !(m == PM_MUT && type_kind(c, p) == TY_DYN))
                return true;
        }
        return false;
    default:
        return false;
    }
}

static bool po_bad_rec(const Compiler *c, TypeId t)
{
    if (type_is_param_only(c, t))
        return true;
    const Type *ty = type_get(c, t);
    switch (ty->kind) {
    case TY_ONCE_FN: return po_parts_bad(c, ty->a);
    case TY_SHARED: {
        TypeKind k = type_kind(c, ty->a);
        if (k == TY_FN || k == TY_DYN)
            return po_parts_bad(c, ty->a);
        return po_bad_any(c, ty->a);
    }
    case TY_ARRAY: case TY_OPTIONAL: case TY_RANGE: case TY_BUF: case TY_PTR:
        return po_bad_any(c, ty->a);
    case TY_ERRUNION:
        return po_bad_any(c, ty->a) || po_bad_any(c, (TypeId)ty->n);
    case TY_IFACE: case TY_TUPLE:
        return list_any(c, t, po_bad_any);
    case TY_STRUCT: {
        /* `Box[dyn I]` (3.4). */
        const Decl *d = &c->prog->decls.items[ty->a];
        if (d->generic && d->generic == c->prog->box_decl && d->targs && type_kind(c, d->targs[0]) == TY_DYN)
            return po_parts_bad(c, d->targs[0]);
        return targs_any(c, ty, po_bad_any);
    }
    case TY_ENUM: case TY_UNION: case TY_DISTINCT: case TY_PAYLOAD:
        return targs_any(c, ty, po_bad_any);
    default:
        return false;
    }
}

bool type_po_bad(const Compiler *c, TypeId t, bool param)
{
    if (!t || t == TY_ERROR)
        return false;
    if (param && type_is_param_only(c, t))
        return po_parts_bad(c, t);
    return po_bad_any(c, t);
}

bool type_top_ref(const Compiler *c, TypeId t)
{
    for (;;) {
        const Type *ty = type_get(c, t);
        if (ty->kind == TY_BORROW)
            return true;
        if (ty->kind == TY_OPTIONAL) {
            t = ty->a;
            continue;
        }
        if (ty->kind == TY_TUPLE) {
            uint32_t n = type_list_len(c, t);
            const uint32_t *l = type_list(c, t);
            for (uint32_t i = 0; i < n; i++)
                if (type_top_ref(c, l[i]))
                    return true;
        }
        return false;
    }
}


/* ---- Layout ----------------------------------------------------------------- */

static uint64_t align_up(uint64_t n, uint64_t a) { return (n + a - 1) / a * a; }

/* C struct rules over a sequence of members. */
typedef struct LayoutAcc {
    uint64_t size, align;
} LayoutAcc;

/* The context of one layout computation: whether it failed because a size
 * passed TYPE_MAX_SIZE, rather than for a type with no layout. */
typedef struct LayoutCx {
    Compiler *c;
    bool too_large;
} LayoutCx;

static bool layout(LayoutCx *x, TypeId t, uint64_t *size, uint64_t *align, int depth);

/* Every size is at most TYPE_MAX_SIZE, so a sum of a few of them, or of a
 * size and an alignment, cannot overflow 64 bits. */
static bool size_ok(LayoutCx *x, uint64_t size)
{
    if (size <= TYPE_MAX_SIZE)
        return true;
    x->too_large = true;
    return false;
}

static bool acc_add(LayoutCx *x, LayoutAcc *acc, TypeId member, int depth)
{
    uint64_t s, a;
    if (!layout(x, member, &s, &a, depth))
        return false;
    acc->size = align_up(acc->size, a) + s;
    if (!size_ok(x, acc->size))
        return false;
    if (a > acc->align)
        acc->align = a;
    return true;
}

static void acc_finish(LayoutAcc *acc, uint64_t *size, uint64_t *align)
{
    *size = align_up(acc->size, acc->align);
    *align = acc->align;
}

/* First, last, stride, descending, empty, original start and end, inclusive. */
static void range_field_types(TypeId elem, TypeId fields[TYPE_RANGE_FIELDS])
{
    const TypeId layout[] = { elem, elem, TY_U128, TY_BOOL, TY_BOOL, elem, elem, TY_BOOL };
    memcpy(fields, layout, sizeof layout);
}

static bool layout_rec(LayoutCx *x, TypeId t, uint64_t *size, uint64_t *align, int depth);

/* layout_rec once per type (TypeStore.layout_memo): shared parts are
 * laid out once. */
static bool layout(LayoutCx *x, TypeId t, uint64_t *size, uint64_t *align, int depth)
{
    TypeStore *s = x->c->types;
    if (t < s->layout_memo.len && s->layout_memo.items[t].state) {
        const LayoutMemo *m = &s->layout_memo.items[t];
        if (m->state == 2) {
            x->too_large = true;
            return false;
        }
        *size = m->size;
        *align = m->align;
        return true;
    }
    bool before = x->too_large;
    x->too_large = false;
    bool ok = layout_rec(x, t, size, align, depth);
    bool large = x->too_large;
    x->too_large = before || large;
    if (ok || large) {
        while (s->layout_memo.len <= t)
            vec_push(&x->c->arena, &s->layout_memo, ((LayoutMemo){ 0 }));
        s->layout_memo.items[t] = ok ? (LayoutMemo){ *size, *align, 1 } : (LayoutMemo){ 0, 0, 2 };
    }
    return ok;
}

/* Layout recursion follows by-value containment only, which
 * program_resolve has made acyclic (recursive-struct); `depth` stops a
 * cycle it has not seen, such as one under a reported error. */
static bool layout_rec(LayoutCx *x, TypeId t, uint64_t *size, uint64_t *align, int depth)
{
    Compiler *c = x->c;
    if (depth > 256)
        return false;
    if (box_dyn_repr(c, t))
        t = box_dyn_repr(c, t);     /* `Box[dyn I]` is a `shared dyn I` (3.4) */
    const Type *ty = type_get(c, t);
    switch ((TypeKind)ty->kind) {
    case TY_VOID: *size = 0; *align = 1; return true;
    case TY_BOOL: *size = 1; *align = 1; return true;
    case TY_CHAR: *size = 4; *align = 4; return true;
    case TY_I8: case TY_I16: case TY_I32: case TY_I64: case TY_I128: case TY_ISIZE:
    case TY_U8: case TY_U16: case TY_U32: case TY_U64: case TY_U128: case TY_USIZE:
    case TY_F16: case TY_BF16: case TY_F32: case TY_F64:
        *size = *align = type_bits(t) / 8;
        return true;
    case TY_STR: *size = 24; *align = 8; return true;   /* ptr, len, buf (7.8) */
    case TY_SLICE: case TY_DYN: case TY_FN: *size = 16; *align = 8; return true;
    case TY_BUF: case TY_PTR: case TY_EXTFN: *size = 8; *align = 8; return true;
    case TY_VIEW:
        /* A pointer, then the extents and the strides (3.6). */
        *size = ty->n > (UINT64_MAX - 8) / 16 ? UINT64_MAX : 8 + 16 * ty->n;
        *align = 8;
        return true;
    case TY_CSTR: case TY_BORROW: *size = 8; *align = 8; return true;
    case TY_ONCE_FN: *size = 16; *align = 8; return true;
    case TY_SHARED:
        /* A pointer to the object's value; `shared dyn I` and `shared fn`
         * are the pointer and a table or the code (3.5). */
        *size = type_shared_indirect(c, t) ? 16 : 8;
        *align = 8;
        return true;
    case TY_ARRAY: {
        uint64_t s, a;
        if (ty->flags & TYF_PLEN)
            return false;
        if (!layout(x, ty->a, &s, &a, depth + 1))
            return false;
        if (s && ty->n > TYPE_MAX_SIZE / s) {
            x->too_large = true;
            return false;
        }
        *size = ty->n ? s * ty->n : align_up(c->empty_record_size, a);
        *align = a;
        return true;
    }
    case TY_VECTOR: {
        /* N rounded up to a power of two, times the lane size; aligned to
         * its size, up to TYPE_MAX_VECTOR_ALIGN (3.3). */
        uint64_t s, a, lanes = 1;
        if (ty->flags & TYF_PLEN)
            return false;
        if (!layout(x, ty->a, &s, &a, depth + 1))
            return false;
        while (lanes < ty->n)
            lanes *= 2;
        *size = lanes * s;
        if (!size_ok(x, *size))
            return false;
        *align = *size < TYPE_MAX_VECTOR_ALIGN ? *size : TYPE_MAX_VECTOR_ALIGN;
        return true;
    }
    case TY_MATRIX: {
        /* C columns of vec[T, R] (3.3). */
        uint64_t s, a;
        if (ty->flags & TYF_PLEN)
            return false;
        TypeId col = type_vector(c, ty->a, (uint32_t)(ty->n & 0xFF));
        if (!layout(x, col, &s, &a, depth + 1))
            return false;
        *size = s * (ty->n >> 8);
        if (!size_ok(x, *size))
            return false;
        *align = a;
        return true;
    }
    case TY_TILE: {
        uint64_t s, a;
        if (!layout(x, ty->a, &s, &a, depth + 1))
            return false;
        uint64_t rows = ty->n & 0xFFu;
        uint64_t cols = (ty->n >> 8) & 0xFFu;
        *size = rows * cols * s;
        if (!size_ok(x, *size))
            return false;
        *align = a;
        return true;
    }
    case TY_COMPLEX: {
        uint64_t s, a;
        if (!layout(x, ty->a, &s, &a, depth + 1))
            return false;
        *size = 2 * s;
        if (!size_ok(x, *size))
            return false;
        *align = a;
        return true;
    }
    case TY_OPTIONAL: {
        /* A bool followed by T (3.3); for a reference, T itself, with
         * null the zero address. */
        if (type_opt_niche(c, t))
            return layout(x, ty->a, size, align, depth + 1);
        LayoutAcc acc = { 1, 1 };
        if (!acc_add(x, &acc, ty->a, depth + 1))
            return false;
        acc_finish(&acc, size, align);
        return size_ok(x, *size);
    }
    case TY_ERRUNION: {
        /* { bool err; u32 trace; union { T value; E error; }; } with no
         * value for `void`, and E's place a pointer when it is held out of
         * line (DESIGN.md 3.4, 5.6): not C-compatible (9.9), so the layout
         * is bhopc's own. `trace` is the error's return trace (9.8). The
         * value and the error share their bytes, so that a small result,
         * such as `i64 ! E` with E out of line, fits in two registers. */
        LayoutAcc acc = { 1, 1 };
        if (!acc_add(x, &acc, TY_U32, depth + 1))
            return false;
        LayoutAcc u = { 0, 1 };
        uint64_t s, a;
        if (ty->a != TY_VOID && ty->a != TY_NEVER) {
            if (!layout(x, ty->a, &s, &a, depth + 1))
                return false;
            u.size = s;
            u.align = a;
        }
        /* An error held out of line is a pointer to its block. */
        if (!layout(x, type_error_boxed(c, (TypeId)ty->n) ? TY_USIZE : (TypeId)ty->n, &s, &a, depth + 1))
            return false;
        if (s > u.size)
            u.size = s;
        if (a > u.align)
            u.align = a;
        acc.size = align_up(acc.size, u.align) + align_up(u.size, u.align);
        if (u.align > acc.align)
            acc.align = u.align;
        acc_finish(&acc, size, align);
        return size_ok(x, *size);
    }
    case TY_ANYERROR:
        /* bhop_error of the runtime (DESIGN.md 3.4): a kind, then a
         * union of 16-byte alignment that holds a `str`. */
        *size = 48;
        *align = 16;
        return true;
    case TY_TUPLE: {
        LayoutAcc acc = { 0, 1 };
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            if (!acc_add(x, &acc, type_list(c, t)[i], depth + 1))
                return false;
        acc_finish(&acc, size, align);
        return size_ok(x, *size);
    }
    case TY_RANGE: {
        LayoutAcc acc = { 0, 1 };
        TypeId fields[TYPE_RANGE_FIELDS];
        range_field_types(ty->a, fields);
        for (uint32_t i = 0; i < TYPE_RANGE_FIELDS; i++)
            if (!acc_add(x, &acc, fields[i], depth + 1))
                return false;
        acc_finish(&acc, size, align);
        return size_ok(x, *size);
    }
    case TY_STRUCT: {
        /* C layout (3.3), or GCC's and Clang's `packed` for `@packed`:
         * every field aligned to 1 unless it has its own `@align`. A
         * field's `@align(n)` and the struct's raise their alignments
         * (4.7), and the size is rounded up to the struct's. */
        Decl *d = decl_get(c, ty->a);
        if (d->recursive)
            return false;
        bool packed = (d->attrs & DA_PACKED) != 0;
        LayoutAcc acc = { 0, 1 };
        for (uint32_t i = 0; i < d->count; i++) {
            Field *f = decl_field(c, ty->a, i);
            uint64_t fs, fa;
            if (!layout(x, f->type, &fs, &fa, depth + 1))
                return false;
            if (packed)
                fa = 1;
            if (f->align > fa)
                fa = f->align;
            acc.size = align_up(acc.size, fa) + fs;
            if (!size_ok(x, acc.size))
                return false;
            if (fa > acc.align)
                acc.align = fa;
        }
        if (d->align > acc.align)
            acc.align = d->align;
        if (!acc.size)
            acc.size = c->empty_record_size;
        acc_finish(&acc, size, align);
        return size_ok(x, *size);
    }
    case TY_UNION: {
        Decl *d = decl_get(c, ty->a);
        if (d->recursive)
            return false;
        uint64_t s = 0, a = 1;
        for (uint32_t i = 0; i < d->count; i++) {
            uint64_t fs, fa;
            Field *f = decl_field(c, ty->a, i);
            if (!layout(x, f->type, &fs, &fa, depth + 1))
                return false;
            if (f->align > fa)
                fa = f->align;
            if (fs > s) s = fs;
            if (fa > a) a = fa;
        }
        if (d->align > a)
            a = d->align;
        *size = align_up(s ? s : c->empty_record_size, a);
        *align = a;
        return size_ok(x, *size);
    }
    case TY_ENUM: {
        Decl *d = decl_get(c, ty->a);
        if (d->recursive)
            return false;
        if (d->base)
            return layout(x, d->base, size, align, depth + 1);
        /* The tag is the smallest of u8, u16, u32 that holds the variant
         * count, followed by a C union of the payloads (3.3). */
        TypeId tag = d->count <= 0x100 ? TY_U8 : d->count <= 0x10000 ? TY_U16 : TY_U32;
        uint64_t us = 0, ua = 1;
        for (uint32_t v = 0; v < d->count; v++) {
            Variant *var = decl_variant(c, ty->a, v);
            LayoutAcc acc = { 0, 1 };
            for (uint32_t f = 0; f < var->field_count; f++) {
                const Field *fp = &c->prog->fields.items[var->first_field + f];
                uint64_t fs = 8, fa = 8;    /* an indirect field: a pointer (4.4) */
                if (!fp->indirect && !layout(x, fp->type, &fs, &fa, depth + 1))
                    return false;
                if (fp->align > fa)
                    fa = fp->align;
                acc.size = align_up(acc.size, fa) + fs;
                if (!size_ok(x, acc.size))
                    return false;
                if (fa > acc.align)
                    acc.align = fa;
            }
            uint64_t ps, pa;
            acc_finish(&acc, &ps, &pa);
            if (ps > us) us = ps;
            if (pa > ua) ua = pa;
        }
        LayoutAcc acc = { 0, 1 };
        acc_add(x, &acc, tag, depth + 1);
        if (us > 0) {
            acc.size = align_up(acc.size, ua) + align_up(us, ua);
            if (ua > acc.align)
                acc.align = ua;
        }
        acc_finish(&acc, size, align);
        return size_ok(x, *size);
    }
    case TY_DISTINCT:
        if (decl_get(c, ty->a)->recursive)
            return false;
        return layout(x, type_underlying(c, t), size, align, depth + 1);
    case TY_PAYLOAD: {
        Variant *var = decl_variant(c, ty->a, (uint32_t)ty->n);
        LayoutAcc acc = { 0, 1 };
        for (uint32_t f = 0; f < var->field_count; f++) {
            /* As a struct's fields, `@align` included (4.7). */
            const Field *fp = &c->prog->fields.items[var->first_field + f];
            uint64_t fs = 8, fa = 8;
            if (!fp->indirect && !layout(x, fp->type, &fs, &fa, depth + 1))
                return false;
            if (fp->align > fa)
                fa = fp->align;
            acc.size = align_up(acc.size, fa) + fs;
            if (!size_ok(x, acc.size))
                return false;
            if (fa > acc.align)
                acc.align = fa;
        }
        acc_finish(&acc, size, align);
        return size_ok(x, *size);
    }
    default:
        return false;
    }
}

bool type_layout(Compiler *c, TypeId t, uint64_t *size, uint64_t *align)
{
    LayoutCx x = { c, false };
    return layout(&x, t, size, align, 0);
}

bool type_struct_field_offset(Compiler *c, TypeId t, uint32_t field_idx,
                              uint64_t *offset, TypeId *field_type)
{
    t = type_underlying(c, t);
    if (type_kind(c, t) != TY_STRUCT)
        return false;
    const Type *ty = type_get(c, t);
    Decl *d = decl_get(c, ty->a);
    if (d->recursive || field_idx >= d->count)
        return false;
    bool packed = (d->attrs & DA_PACKED) != 0;
    LayoutCx x = { c, false };
    uint64_t off = 0;
    for (uint32_t i = 0; i <= field_idx; i++) {
        Field *f = decl_field(c, ty->a, i);
        uint64_t fs, fa;
        if (!layout(&x, f->type, &fs, &fa, 0))
            return false;
        if (packed)
            fa = 1;
        if (f->align > fa)
            fa = f->align;
        off = align_up(off, fa);
        if (i == field_idx) {
            if (offset) *offset = off;
            if (field_type) *field_type = f->type;
            return true;
        }
        off += fs;
    }
    return false;
}

bool type_tuple_elem_offset(Compiler *c, TypeId t, uint32_t elem_idx,
                            uint64_t *offset, TypeId *elem_type)
{
    t = type_underlying(c, t);
    if (type_kind(c, t) != TY_TUPLE)
        return false;
    uint32_t n = type_list_len(c, t);
    if (elem_idx >= n)
        return false;
    const TypeId *elems = type_list(c, t);
    LayoutCx x = { c, false };
    uint64_t off = 0;
    for (uint32_t i = 0; i <= elem_idx; i++) {
        uint64_t es, ea;
        if (!layout(&x, elems[i], &es, &ea, 0))
            return false;
        off = align_up(off, ea);
        if (i == elem_idx) {
            if (offset) *offset = off;
            if (elem_type) *elem_type = elems[i];
            return true;
        }
        off += es;
    }
    return false;
}

bool type_range_field_offset(Compiler *c, TypeId t, uint32_t field_idx,
                             uint64_t *offset, TypeId *field_type)
{
    t = type_underlying(c, t);
    if (type_kind(c, t) != TY_RANGE || field_idx >= TYPE_RANGE_FIELDS)
        return false;
    TypeId fields[TYPE_RANGE_FIELDS];
    range_field_types(type_elem(c, t), fields);
    LayoutAcc acc = { 0, 1 };
    LayoutCx x = { c, false };
    for (uint32_t i = 0; i < field_idx; i++)
        if (!acc_add(&x, &acc, fields[i], 0))
            return false;
    uint64_t size, align;
    if (!layout(&x, fields[field_idx], &size, &align, 0))
        return false;
    if (offset) *offset = align_up(acc.size, align);
    if (field_type) *field_type = fields[field_idx];
    return true;
}

bool type_enum_layout(Compiler *c, TypeId t, TypeId *tag_type, uint64_t *payload_offset)
{
    t = type_underlying(c, t);
    if (type_kind(c, t) != TY_ENUM)
        return false;
    const Type *ty = type_get(c, t);
    Decl *d = decl_get(c, ty->a);
    if (d->recursive)
        return false;
    if (d->base) {
        if (tag_type) *tag_type = d->base;
        if (payload_offset) *payload_offset = 0;
        return true;
    }
    TypeId tag = d->count <= 0x100 ? TY_U8 : d->count <= 0x10000 ? TY_U16 : TY_U32;
    LayoutCx x = { c, false };
    uint64_t ua = 1;
    for (uint32_t v = 0; v < d->count; v++) {
        Variant *var = decl_variant(c, ty->a, v);
        for (uint32_t f = 0; f < var->field_count; f++) {
            const Field *fp = &c->prog->fields.items[var->first_field + f];
            uint64_t fs = 8, fa = 8;
            if (!fp->indirect && !layout(&x, fp->type, &fs, &fa, 0))
                return false;
            if (fp->align > fa)
                fa = fp->align;
            if (fa > ua) ua = fa;
        }
    }
    uint64_t ts = 1, ta = 1;
    if (!layout(&x, tag, &ts, &ta, 0))
        return false;
    if (tag_type) *tag_type = tag;
    if (payload_offset) *payload_offset = align_up(ts, ua);
    return true;
}

bool type_variant_field_offset(Compiler *c, TypeId t, uint32_t var_idx, uint32_t field_idx,
                               uint64_t *offset, TypeId *field_type)
{
    t = type_underlying(c, t);
    uint32_t first_field = 0, field_count = 0;
    if (type_kind(c, t) == TY_ENUM) {
        const Type *ty = type_get(c, t);
        Decl *d = decl_get(c, ty->a);
        if (d->recursive || d->base || var_idx >= d->count)
            return false;
        Variant *var = decl_variant(c, ty->a, var_idx);
        first_field = var->first_field;
        field_count = var->field_count;
    } else if (type_kind(c, t) == TY_PAYLOAD) {
        const Type *ty = type_get(c, t);
        Variant *var = decl_variant(c, ty->a, (uint32_t)ty->n);
        first_field = var->first_field;
        field_count = var->field_count;
    } else {
        return false;
    }
    if (field_idx >= field_count)
        return false;
    LayoutCx x = { c, false };
    uint64_t off = 0;
    for (uint32_t i = 0; i <= field_idx; i++) {
        const Field *fp = &c->prog->fields.items[first_field + i];
        uint64_t fs = 8, fa = 8;
        if (!fp->indirect && !layout(&x, fp->type, &fs, &fa, 0))
            return false;
        if (fp->align > fa)
            fa = fp->align;
        off = align_up(off, fa);
        if (i == field_idx) {
            if (offset) *offset = off;
            if (field_type) *field_type = fp->type;
            return true;
        }
        off += fs;
    }
    return false;
}

bool type_opt_layout(Compiler *c, TypeId t, uint64_t *val_offset)
{
    t = type_underlying(c, t);
    if (type_kind(c, t) != TY_OPTIONAL)
        return false;
    TypeId inner = type_elem(c, t);
    LayoutCx x = { c, false };
    uint64_t is, ia;
    if (!layout(&x, inner, &is, &ia, 0))
        return false;
    if (val_offset) *val_offset = align_up(1, ia);
    return true;
}

bool type_err_layout(Compiler *c, TypeId t, uint64_t *payload_offset)
{
    t = type_underlying(c, t);
    if (type_kind(c, t) != TY_ERRUNION)
        return false;
    const Type *ty = type_get(c, t);
    LayoutCx x = { c, false };
    uint64_t ua = 1, s = 0, a = 1;
    if (ty->a != TY_VOID && ty->a != TY_NEVER) {
        if (!layout(&x, ty->a, &s, &a, 0))
            return false;
        if (a > ua) ua = a;
    }
    TypeId et = type_error_boxed(c, (TypeId)ty->n) ? TY_USIZE : (TypeId)ty->n;
    if (!layout(&x, et, &s, &a, 0))
        return false;
    if (a > ua) ua = a;
    /* { bool err (0); u32 trace (4); union { ... } (align_up(8, ua)) } */
    if (payload_offset) *payload_offset = align_up(8, ua);
    return true;
}

bool type_error_boxed(Compiler *c, TypeId e)
{
    if (!e || e == TY_ERROR || type_underlying(c, e) == TY_ANYERROR)
        return false;
    uint8_t m = *type_memo(c, TM_ERR_BOXED, e);
    if (m)
        return m == 2;
    if (stack_deep())
        return false;
    *type_memo(c, TM_ERR_BOXED, e) = 3;     /* an error that holds itself */
    uint64_t size, align;
    if (!type_layout(c, e, &size, &align)) {
        *type_memo(c, TM_ERR_BOXED, e) = 0;  /* no layout yet, or none */
        return false;
    }
    bool r = type_class(c, e) != TC_PLAIN && size > TYPE_ERR_INLINE_MAX;
    *type_memo(c, TM_ERR_BOXED, e) = r ? 2 : 1;
    return r;
}

bool type_too_large(Compiler *c, TypeId t)
{
    LayoutCx x = { c, false };
    uint64_t size, align;
    return !layout(&x, t, &size, &align, 0) && x.too_large;
}

/* ---- Printing ----------------------------------------------------------------- */

typedef Vec(char) CharBuf;

static void put(Compiler *c, CharBuf *b, const char *s)
{
    while (*s)
        vec_push(&c->arena, b, *s++);
}

static const char *const prim_names[] = {
    [TY_NONE] = "<none>", [TY_ERROR] = "<error>", [TY_VOID] = "void", [TY_NEVER] = "never",
    [TY_BOOL] = "bool", [TY_CHAR] = "char",
    [TY_I8] = "i8", [TY_I16] = "i16", [TY_I32] = "i32", [TY_I64] = "i64", [TY_I128] = "i128",
    [TY_ISIZE] = "isize", [TY_U8] = "u8", [TY_U16] = "u16", [TY_U32] = "u32", [TY_U64] = "u64",
    [TY_U128] = "u128", [TY_USIZE] = "usize", [TY_F16] = "f16", [TY_BF16] = "bf16",
    [TY_F32] = "f32", [TY_F64] = "f64", [TY_STR] = "str", [TY_CSTR] = "cstr",
    [TY_FORMATTER] = "Formatter",
    [TY_ANYERROR] = "Error",
    [TY_UNTYPED_INT] = "untyped integer", [TY_UNTYPED_FLOAT] = "untyped float",
    [TY_CVOID] = "c_void",
};

static void name_into(Compiler *c, CharBuf *b, TypeId t, int depth, unsigned mode);

/* How a name is written: NM_BLANK prints inference variables as `_`
 * (type_display_name); NM_CANON writes the canonical form of the build
 * log (type_canon_name). */
enum { NM_BLANK = 1, NM_CANON = 2, NM_DUMP = 4, NM_SYM = 8 };

/* Set by a NM_SYM spelling that may stand for more than one type
 * (type_sym_name). */
static bool sym_ambiguous;

static void args_into(Compiler *c, CharBuf *b, const TypeId *args, uint32_t n, int depth, unsigned mode)
{
    put(c, b, "[");
    for (uint32_t i = 0; i < n; i++) {
        if (i)
            put(c, b, ", ");
        name_into(c, b, args[i], depth + 1, mode);
    }
    put(c, b, "]");
}

/* Types nest only as deeply as the type expressions the parser accepted
 * (its nesting limit bounds them), so recursion is bounded here. */
/* Past this many bytes a type's name ends in "...": a name spells out
 * aliases, so it can grow as 2^depth while the type stays small. */
#define TYPE_NAME_MAX 4096

/* The module part of a declared type's name. For messages: the module's
 * path and `.`, except for the prelude's containers, which the universe
 * names. In the canonical form: the module's path and `:`, except for the
 * root module and the predeclared types. */
static void module_prefix(Compiler *c, CharBuf *b, ModuleId mid, unsigned mode)
{
    Module *m = module_get(c, mid);
    if (mode & NM_SYM) {
        /* Symbols: every module by its name, the predeclared types bare. */
        if (mid + 1 == c->prog->prelude)
            return;
        put(c, b, cn_module_sym(c, mid));
        put(c, b, ".");
        return;
    }
    if (!m->path || mid + 1 == c->prog->std_prelude || mid + 1 == c->prog->prelude)
        return;
    put(c, b, sym_text(&c->names, m->path));
    put(c, b, mode & NM_CANON ? ":" : ".");
}

static void name_into(Compiler *c, CharBuf *b, TypeId t, int depth, unsigned mode);

/* A type under a prefix, or the value type of an error union. The dump
 * (NM_DUMP) and messages put an error union there in parentheses:
 * `[3](i32 ! E)`, which no source can write (A.3), is not `[3]i32 ! E`. */
static void operand_into(Compiler *c, CharBuf *b, TypeId t, int depth, unsigned mode)
{
    bool paren = ((mode & NM_DUMP) || !(mode & NM_CANON)) && type_kind(c, t) == TY_ERRUNION;
    if (paren)
        put(c, b, "(");
    name_into(c, b, t, depth, mode);
    if (paren)
        put(c, b, ")");
}

/* A count's normal form (TY_CEXPR, count.c) without its outer parentheses:
 * monomials and their atoms in their order, a term of another operation
 * in parentheses. */
static void cexpr_into(Compiler *c, CharBuf *b, TypeId t, int depth, unsigned mode)
{
    const Type *ty = type_get(c, t);
    char num[48];
    uint32_t n = type_list_len(c, t);
    const TypeId *list = type_list(c, t);
    switch (ty->a & 0xff) {
    case CX_SUM:
        for (uint32_t i = 0; i < n; i++) {
            const Type *m = type_get(c, list[i]);
            bool neg = m->kind == TY_CEXPR && (m->a & 0xff) == CX_MONO && (int64_t)m->n < 0;
            if (i)
                put(c, b, neg ? " - " : " + ");
            else if (neg)
                put(c, b, "-");
            if (m->kind == TY_CEXPR && (m->a & 0xff) == CX_MONO) {
                uint64_t mag = neg ? 0 - m->n : m->n;
                for (uint32_t k = 0; k < type_list_len(c, list[i]); k++) {
                    if (k == 0 && mag != 1) {
                        snprintf(num, sizeof num, "%llu * ", (unsigned long long)mag);
                        put(c, b, num);
                    } else if (k) {
                        put(c, b, " * ");
                    }
                    name_into(c, b, type_list(c, list[i])[k], depth + 1, mode);
                }
            } else {
                name_into(c, b, list[i], depth + 1, mode);
            }
        }
        if ((int64_t)ty->n) {
            snprintf(num, sizeof num, " %s %llu", (int64_t)ty->n < 0 ? "-" : "+",
                     (unsigned long long)((int64_t)ty->n < 0 ? 0 - ty->n : ty->n));
            put(c, b, num);
        }
        break;
    case CX_MONO:
        if ((int64_t)ty->n == -1) {
            put(c, b, "-");
        } else if (ty->n != 1) {
            snprintf(num, sizeof num, "%lld * ", (long long)ty->n);
            put(c, b, num);
        }
        for (uint32_t k = 0; k < n; k++) {
            if (k)
                put(c, b, " * ");
            name_into(c, b, list[k], depth + 1, mode);
        }
        break;
    default: {
        uint32_t op = (uint32_t)ty->n;
        if (op & CX_CAST) {
            name_into(c, b, list[0], depth + 1, mode);
            put(c, b, " as ");
            name_into(c, b, (TypeId)(ty->n >> 32), depth + 1, mode);
        } else if (op & CX_UNARY) {
            put(c, b, "~");
            name_into(c, b, list[0], depth + 1, mode);
        } else {
            name_into(c, b, list[0], depth + 1, mode);
            put(c, b, " ");
            put(c, b, bop_text((BinaryOp)op));
            put(c, b, " ");
            name_into(c, b, list[1], depth + 1, mode);
        }
        break;
    }
    }
}

static void name_into(Compiler *c, CharBuf *b, TypeId t, int depth, unsigned mode)
{
    if (b->len >= TYPE_NAME_MAX)
        return;                     /* type_name ends it */
    if (depth > 300) {
        sym_ambiguous = true;
        put(c, b, "...");
        return;
    }
    const Type *ty = type_get(c, t);
    char num[32];
    if (ty->kind < TY_FIRST_CONSTRUCTED) {
        put(c, b, prim_names[ty->kind]);
        return;
    }
    switch ((TypeKind)ty->kind) {
    case TY_ARRAY:
        if (ty->flags & TYF_PLEN) {
            put(c, b, "[");
            name_into(c, b, (TypeId)ty->n, depth + 1, mode);
            put(c, b, "]");
        } else {
            snprintf(num, sizeof num, "[%llu]", (unsigned long long)ty->n);
            put(c, b, num);
        }
        operand_into(c, b, ty->a, depth + 1, mode);
        break;
    case TY_SLICE:
        put(c, b, ty->flags & TYF_MUT ? "[]mut " : "[]");
        operand_into(c, b, ty->a, depth + 1, mode);
        break;
    case TY_VIEW:
        {
            char rank[64];
            snprintf(rank, sizeof rank, "[rank %llu", (unsigned long long)ty->n);
            put(c, b, rank);
        }
        put(c, b, ty->flags & TYF_MUT ? "]mut " : "]");
        operand_into(c, b, ty->a, depth + 1, mode);
        break;
    case TY_BORROW:
        put(c, b, ty->flags & TYF_MUT ? "&mut " : "&");
        operand_into(c, b, ty->a, depth + 1, mode);
        break;
    case TY_DYN:
        put(c, b, ty->flags & TYF_MUT ? "dyn mut " : "dyn ");
        operand_into(c, b, ty->a, depth + 1, mode);
        break;
    case TY_ONCE_FN: case TY_SHARED:
        put(c, b, ty->kind == TY_ONCE_FN ? "once " : "shared ");
        operand_into(c, b, ty->a, depth + 1, mode);
        break;
    case TY_OPTIONAL:
        /* `? ?T`, not `??T`, which reads as the `??` operator; the
         * canonical form keeps `??T`, which the dump writes as source does. */
        put(c, b, type_kind(c, ty->a) == TY_OPTIONAL && (!(mode & NM_CANON) || (mode & NM_DUMP))
                      ? "? " : "?");
        operand_into(c, b, ty->a, depth + 1, mode);
        break;
    case TY_ERRUNION:
        operand_into(c, b, ty->a, depth + 1, mode);
        put(c, b, " ! ");
        name_into(c, b, (TypeId)ty->n, depth + 1, mode);
        break;
    case TY_PTR:
        put(c, b, ty->flags & TYF_CONST ? "*const " : "*");
        operand_into(c, b, ty->a, depth + 1, mode);
        break;
    case TY_BUF:
        put(c, b, "builtin.Buf[");
        name_into(c, b, ty->a, depth + 1, mode);
        put(c, b, "]");
        break;
    case TY_RANGE:
        put(c, b, "Range[");
        name_into(c, b, ty->a, depth + 1, mode);
        put(c, b, "]");
        break;
    case TY_VECTOR:
        put(c, b, "vec[");
        name_into(c, b, ty->a, depth + 1, mode);
        if (ty->flags & TYF_PLEN) {
            put(c, b, ", ");
            name_into(c, b, (TypeId)ty->n, depth + 1, mode);
            put(c, b, "]");
        } else {
            snprintf(num, sizeof num, ", %u]", (unsigned)ty->n);
            put(c, b, num);
        }
        break;
    case TY_MATRIX:
        put(c, b, "mat[");
        name_into(c, b, ty->a, depth + 1, mode);
        if (ty->flags & TYF_PLEN) {
            for (uint32_t i = 0; i < 2; i++) {
                put(c, b, ", ");
                name_into(c, b, type_list(c, (TypeId)ty->n)[i], depth + 1, mode);
            }
            put(c, b, "]");
        } else {
            snprintf(num, sizeof num, ", %u, %u]", (unsigned)(ty->n & 0xFF), (unsigned)(ty->n >> 8));
            put(c, b, num);
        }
        break;
    case TY_TILE:
        put(c, b, "tile[");
        name_into(c, b, ty->a, depth + 1, mode);
        snprintf(num, sizeof num, ", %u, %u]", (unsigned)(ty->n & 0xFFu), (unsigned)((ty->n >> 8) & 0xFFu));
        put(c, b, num);
        break;
    case TY_COMPLEX:
        put(c, b, "complex[");
        name_into(c, b, ty->a, depth + 1, mode);
        put(c, b, "]");
        break;
    case TY_TUPLE:
        put(c, b, "(");
        for (uint32_t i = 0; i < type_list_len(c, t); i++) {
            if (i)
                put(c, b, ", ");
            name_into(c, b, type_list(c, t)[i], depth + 1, mode);
        }
        put(c, b, ")");
        break;
    case TY_FN: {
        put(c, b, ty->flags & TYF_BLOCK ? "do(" : ty->flags & TYF_PURE ? "pure fn("
                  : ty->flags & TYF_HERMETIC ? "hermetic fn(" : "fn(");
        for (uint32_t i = 0; i < type_fn_param_count(c, t); i++) {
            if (i)
                put(c, b, ", ");
            ParamMode m = type_fn_param_mode(c, t, i);
            put(c, b, m == PM_MUT ? "mut " : m == PM_MOVE ? "move " : m == PM_OUT ? "out " : "");
            name_into(c, b, type_fn_param(c, t, i), depth + 1, mode);
        }
        put(c, b, ")");
        if (type_fn_ret(c, t) != TY_VOID && !(ty->flags & TYF_BLOCK)) {
            put(c, b, " ");
            name_into(c, b, type_fn_ret(c, t), depth + 1, mode);
        }
        break;
    }
    case TY_EXTFN:
        put(c, b, "extern fn(");
        for (uint32_t i = 0; i < type_fn_param_count(c, t); i++) {
            if (i)
                put(c, b, ", ");
            name_into(c, b, type_fn_param(c, t, i), depth + 1, mode);
        }
        put(c, b, ")");
        if (type_fn_ret(c, t) != TY_VOID && !(ty->flags & TYF_BLOCK)) {
            put(c, b, " ");
            name_into(c, b, type_fn_ret(c, t), depth + 1, mode);
        }
        break;
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_DISTINCT: {
        Decl *d = decl_get(c, ty->a);
        module_prefix(c, b, d->module, mode);
        put(c, b, sym_text(&c->names, d->name));
        if (d->generic)
            args_into(c, b, d->targs, decl_get(c, d->generic)->ntparams, depth, mode);
        break;
    }
    case TY_PARAM: {
        const Decl *d = decl_get(c, ty->a);
        sym_ambiguous = true;
        put(c, b, (uint32_t)ty->n < d->ntparams && d->tparams[ty->n].name
                      ? sym_text(&c->names, d->tparams[ty->n].name) : "Self");
        break;
    }
    case TY_IFACE:
        if (!(ty->flags & TYF_PRED) && (mode & NM_CANON))
            module_prefix(c, b, decl_get(c, ty->a)->module, mode);
        put(c, b, ty->flags & TYF_PRED ? predeclared_interface_name((uint32_t)ty->n)
                                       : sym_text(&c->names, decl_get(c, ty->a)->name));
        if (type_list_len(c, t))
            args_into(c, b, type_list(c, t), type_list_len(c, t), depth, mode);
        break;
    case TY_CONSTARG:
        if (type_is_signed(ty->a))
            snprintf(num, sizeof num, "%lld", (long long)ty->n);
        else
            snprintf(num, sizeof num, "%llu", (unsigned long long)ty->n);
        put(c, b, num);
        break;
    case TY_TARGS:
        args_into(c, b, type_list(c, t), type_list_len(c, t), depth, mode);
        break;
    case TY_CEXPR:
        /* Its normal form, which source can write: `(2 * N + 1)`. */
        sym_ambiguous = true;
        put(c, b, "(");
        cexpr_into(c, b, t, depth, mode);
        put(c, b, ")");
        break;
    case TY_CLOSARG: {
        /* test-contract 7.2: `saxpy`, `util:Grid.sum#2`, `kern[g[i32]#1]`. */
        const Decl *d = decl_get(c, ty->a);
        module_prefix(c, b, d->module, mode | NM_CANON);
        if (d->owner) {
            DeclId o = d->owner;
            for (int i = 0; i < 64 && decl_get(c, o)->generic; i++)
                o = decl_get(c, o)->generic;
            put(c, b, sym_text(&c->names, decl_get(c, o)->name));
            put(c, b, ".");
        }
        put(c, b, sym_text(&c->names, d->name));
        if (type_list_len(c, t))
            args_into(c, b, type_list(c, t), type_list_len(c, t), depth, mode);
        if (ty->n != CLOSARG_FN) {
            snprintf(num, sizeof num, "#%llu", (unsigned long long)ty->n);
            put(c, b, num);
        }
        break;
    }
    case TY_PAYLOAD: {
        Decl *d = decl_get(c, ty->a);
        if (mode & NM_CANON)
            module_prefix(c, b, d->module, mode);
        put(c, b, sym_text(&c->names, d->name));
        /* A symbol names the instance, `Opt[i32].Some`, so that the
         * payloads of two instances do not share one. */
        if ((mode & NM_SYM) && d->generic)
            args_into(c, b, d->targs, decl_get(c, d->generic)->ntparams, depth, mode);
        put(c, b, ".");
        put(c, b, sym_text(&c->names, decl_variant(c, ty->a, (uint32_t)ty->n)->name));
        break;
    }
    case TY_VAR:
        sym_ambiguous = true;
        if (mode & NM_BLANK) {
            put(c, b, "_");
            break;
        }
        snprintf(num, sizeof num, "?T%u", ty->a);
        put(c, b, num);
        break;
    default:
        sym_ambiguous = true;
        put(c, b, "<?>");
        break;
    }
}

static const char *named(Compiler *c, TypeId t, unsigned mode)
{
    CharBuf b = { 0 };
    name_into(c, &b, t, 0, mode);
    /* Cut only a longer name: items[TYPE_NAME_MAX] is then written. */
    if (b.len > TYPE_NAME_MAX) {
        sym_ambiguous = true;
        b.len = TYPE_NAME_MAX;
        while (b.len > 0 && ((unsigned char)b.items[b.len] & 0xC0) == 0x80)
            b.len--;                /* not inside a UTF-8 sequence */
        put(c, &b, "...");
    }
    vec_push(&c->arena, &b, 0);
    return b.items;
}

const char *type_name(Compiler *c, TypeId t)
{
    return named(c, t, 0);
}

const char *type_display_name(Compiler *c, TypeId t)
{
    return named(c, t, NM_BLANK);
}

const char *type_canon_name(Compiler *c, TypeId t)
{
    return named(c, t, NM_CANON);
}

const char *type_sym_name(Compiler *c, TypeId t, bool *ambiguous)
{
    sym_ambiguous = false;
    const char *s = named(c, t, NM_CANON | NM_SYM);
    if (sym_ambiguous)
        *ambiguous = true;
    return s;
}

const char *type_dump_name(Compiler *c, TypeId t)
{
    return named(c, t, NM_CANON | NM_DUMP);
}
