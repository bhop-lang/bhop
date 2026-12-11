/* C type declarations, naming, layout, and drop/trace/free/step glue. */
#include "cgen_internal.h"

#include <stdlib.h>

/* The type C code works with: distinct types and C-style enums are their
 * underlying types. */
TypeId repr(Cgen *g, TypeId t)
{
    t = type_underlying(g->c, t);
    TypeId bd = box_dyn_repr(g->c, t);
    if (bd)
        return bd;              /* `Box[dyn I]`: a `shared dyn I` of one handle */
    if (type_opt_niche(g->c, t))
        t = type_underlying(g->c, type_elem(g->c, t));   /* null is the zero reference */
    TypeId e = type_c_enum_int(g->c, t);
    if (type_kind(g->c, t) == TY_VIEW && (type_get(g->c, t)->flags & TYF_MUT))
        return type_view(g->c, type_elem(g->c, t), (uint32_t)type_get(g->c, t)->n, false);
    return e ? e : t;
}

bool is_aggregate(Cgen *g, TypeId t)
{
    switch (type_kind(g->c, repr(g, t))) {
    case TY_ARRAY: case TY_SLICE: case TY_OPTIONAL: case TY_ERRUNION: case TY_TUPLE: case TY_RANGE:
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_PAYLOAD:
    case TY_VECTOR: case TY_MATRIX: case TY_TILE: case TY_COMPLEX: case TY_VIEW:
        return true;
    default:
        return false;
    }
}

/* Vectors, matrices and complex numbers: operators apply to their lanes
 * (elements, parts) in lane loops. */
bool lanewise(Cgen *g, TypeId t)
{
    TypeKind k = type_kind(g->c, repr(g, t));
    return k == TY_VECTOR || k == TY_MATRIX || k == TY_COMPLEX;
}

/* The scalar type of one lane of t, or t itself. */
TypeId lane_type(Cgen *g, TypeId t)
{
    t = repr(g, t);
    return lanewise(g, t) ? repr(g, type_elem(g->c, t)) : t;
}

bool is_half(TypeId t)
{
    return t == TY_F16 || t == TY_BF16;
}

const char *half_name(TypeId t)
{
    return t == TY_F16 ? "f16" : "bf16";
}

static bool nominal(Cgen *g, TypeId t)
{
    TypeKind k = type_kind(g->c, t);
    return k == TY_STRUCT || k == TY_ENUM || k == TY_UNION || k == TY_PAYLOAD;
}


/* The C name of aggregate t (repr'd): T and the hash of its structure. */
static const char *tname(Cgen *g, TypeId t)
{
    Compiler *c = g->c;
    CgShared *sh = g->sh;
    if (t >= sh->ntnames) {
        uint32_t n = sh->ntnames ? sh->ntnames : 1024;
        while (n <= t || n < c->types->types.len)
            n *= 2;
        const char **nt = arena_alloc(&c->arena, n * sizeof *nt);
        memset(nt, 0, n * sizeof *nt);
        if (sh->ntnames)
            memcpy(nt, sh->tnames, sh->ntnames * sizeof *nt);
        sh->tnames = nt;
        sh->ntnames = n;
    }
    if (!sh->tnames[t])
        sh->tnames[t] = hexname(g, "T", cn_type(c, t));
    return sh->tnames[t];
}

/* The piece of aggregate t (repr'd), needed by the current one. A
 * nominal type's definition belongs to its unit (cn_unit_type). */
uint32_t need_type(Cgen *g, TypeId t, bool byval)
{
    const char *name = tname(g, t);
    uint32_t idx = find_piece(g, name);
    if (idx) {
        idx--;
    } else {
        bool owned = nominal(g, t);
        idx = add_piece(g, name, CK_TYPE, t, 0, owned, owned ? cn_unit_type(g->c, t) : (Hash){ 0, 0 });
    }
    need(g, idx, byval);
    return idx;
}

void emit_ctype_v(Cgen *g, TypeId t, bool byval);
void emit_held_ctype(Cgen *g, TypeId t);

void emit_ctype(Cgen *g, TypeId t)
{
    emit_ctype_v(g, t, false);
}

/* The C type of a held value of type t: a local or a parameter, where a
 * `void` value is a bhop_void (3.2). */
void emit_held_ctype(Cgen *g, TypeId t)
{
    if (type_kind(g->c, repr(g, t)) == TY_VOID)
        emit(g, "bhop_void");
    else
        emit_ctype(g, t);
}

/* Emits the C type of `t`. Aggregates are typedefs named T<h>; borrows
 * are pointers. Recursion follows borrow chains only, which the parser's
 * nesting limit bounds. A type definition needs the aggregates it holds
 * by value (byval) defined before it. */
void emit_ctype_v(Cgen *g, TypeId t, bool byval)
{
    t = repr(g, t);
    switch (type_kind(g->c, t)) {
    case TY_VOID:
        /* A held `void` value is a bhop_void; a result is C's `void`. */
        emit(g, byval ? "bhop_void" : "void");
        return;
    case TY_NEVER: emit(g, "void"); return;
    case TY_CVOID: emit(g, "void"); return;     /* only pointed to: `distinct c_void` (13.1) */
    case TY_BOOL: emit(g, "bool"); return;
    case TY_CHAR: emit(g, "uint32_t"); return;
    case TY_I8: emit(g, "int8_t"); return;
    case TY_I16: emit(g, "int16_t"); return;
    case TY_I32: emit(g, "int32_t"); return;
    case TY_I64: case TY_ISIZE: emit(g, "int64_t"); return;
    case TY_I128: emit(g, "bhop_i128"); return;
    case TY_U8: emit(g, "uint8_t"); return;
    case TY_U16: emit(g, "uint16_t"); return;
    case TY_U32: emit(g, "uint32_t"); return;
    case TY_U64: case TY_USIZE: emit(g, "uint64_t"); return;
    case TY_U128: emit(g, "bhop_u128"); return;
    case TY_F16: emit(g, "bhop_f16"); return;
    case TY_BF16: emit(g, "bhop_bf16"); return;
    case TY_F32: emit(g, "float"); return;
    case TY_F64: emit(g, "double"); return;
    case TY_STR: emit(g, "bhop_str"); return;
    case TY_ANYERROR: emit(g, "bhop_error"); return;
    case TY_BORROW: case TY_BUF:
        emit_held_ctype(g, type_elem(g->c, t));
        emit(g, " *");
        return;
    case TY_FN: emit(g, "bhop_fn"); return;
    case TY_DYN: emit(g, "bhop_dyn"); return;
    case TY_PTR:
        /* `*T` and `*const T` are both a `T *`: constness is the
         * checker's (13.1). `*c_void` is a `void *`. */
        if (type_elem(g->c, t) == TY_CVOID)
            emit(g, "void");
        else
            emit_held_ctype(g, type_elem(g->c, t));
        emit(g, " *");
        return;
    case TY_CSTR: emit(g, "const char *"); return;
    case TY_EXTFN: emit(g, "void *"); return;     /* called only through C (13.2) */
    case TY_ONCE_FN: emit(g, "bhop_fn"); return;
    case TY_SHARED:
        /* A pointer to the object's value; `shared dyn I` and `shared fn`
         * are a `dyn I` and a `fn` whose data and environment are objects. */
        if (type_shared_indirect(g->c, t)) {
            emit(g, type_kind(g->c, type_elem(g->c, t)) == TY_DYN ? "bhop_dyn" : "bhop_fn");
            return;
        }
        emit_held_ctype(g, type_elem(g->c, t));
        emit(g, " *");
        return;
    case TY_FORMATTER: emit(g, "bhop_fmt"); return;
    default:
        if (is_aggregate(g, t)) {
            need_type(g, t, byval);
            emit(g, "%s", tname(g, t));
            return;
        }
        unsupported(g, type_name(g->c, t));
        emit(g, "int");
        return;
    }
}

/* The C names of members: a struct's or union's fields and a payload's
 * after their names, and an enum's payloads after their variants', so
 * that code reading one does not depend on the others (DESIGN.md 9.8). */
const char *field_name(Cgen *g, DeclId d, uint32_t i)
{
    return cid(g, decl_field(g->c, d, i)->name);
}

const char *pfield_name(Cgen *g, DeclId d, uint32_t v, uint32_t i)
{
    Variant *var = decl_variant(g->c, d, v);
    return cid(g, g->c->prog->fields.items[var->first_field + i].name);
}

const char *variant_name(Cgen *g, DeclId d, uint32_t v)
{
    return cid(g, decl_variant(g->c, d, v)->name);
}

/* A member `T <prefix><name>;` held by value. */
static void emit_member(Cgen *g, const char *indent, TypeId t, const char *prefix, const char *name)
{
    emit(g, "%s", indent);
    emit_ctype_v(g, t, true);
    emit(g, " %s%s;\n", prefix, name);
}

/* The definition of aggregate t, a TYPE piece's. */
static void define_type(Cgen *g, TypeId t)
{
    Compiler *c = g->c;
    const char *tn = tname(g, t);
    switch (type_kind(c, t)) {
    case TY_ARRAY:
        emit(g, "struct %s {\n    ", tn);
        emit_ctype_v(g, type_elem(c, t), true);
        emit(g, " a[%" PRIu64 "];\n", type_get(c, t)->n);
        /* Keep a zero-length wrapper's size a multiple of its element alignment. */
        if (!type_get(c, t)->n && c->empty_record_size)
            emit(g, "    unsigned char padding[%u];\n", c->empty_record_size);
        emit(g, "};\n");
        break;
    case TY_VECTOR: {
        /* The lanes, padded to a power of two and aligned (3.3). */
        uint64_t lanes = 1, size = 0, align = 1;
        while (lanes < type_get(c, t)->n)
            lanes *= 2;
        type_layout(c, t, &size, &align);
        /* MS record layout propagates an explicitly aligned member type's
         * alignment through packed parents. Use a naturally aligned union
         * member when a scalar supplies the required vector alignment. */
        if (c->ms_record_layout && align <= 16) {
            const char *member = align == 16 ? "bhop_u128" : align == 8 ? "uint64_t" :
                                 align == 4 ? "uint32_t" : align == 2 ? "uint16_t" : "uint8_t";
            emit(g, "struct %s { union { ", tn);
            emit_ctype_v(g, type_elem(c, t), true);
            emit(g, " a[%" PRIu64 "]; %s alignment; }; };\n", lanes, member);
            break;
        }
        emit(g, "struct __attribute__((aligned(%" PRIu64 "))) %s {  /* %s */\n    ", align, tn,
             type_name(c, t));
        emit_ctype_v(g, type_elem(c, t), true);
        emit(g, " a[%" PRIu64 "];\n};\n", lanes);
        break;
    }
    case TY_MATRIX:
        /* Columns of vec[T, R] (3.3). */
        emit(g, "struct %s {  /* %s */\n    ", tn, type_name(c, t));
        emit_ctype_v(g, type_vector(c, type_elem(c, t), (uint32_t)(type_get(c, t)->n & 0xFF)), true);
        emit(g, " a[%u];\n};\n", (unsigned)(type_get(c, t)->n >> 8));
        break;
    case TY_TILE: {
        uint32_t m = type_tile_rows(c, t), n = type_tile_cols(c, t);
        emit(g, "struct %s {  /* %s */\n    ", tn, type_name(c, t));
        emit_ctype_v(g, type_elem(c, t), true);
        emit(g, " a[%u];\n};\n", m * n);
        break;
    }
    case TY_COMPLEX:
        /* re, im: the layout of C's _Complex T (3.3). */
        emit(g, "struct %s {  /* %s */\n    ", tn, type_name(c, t));
        emit_ctype_v(g, type_elem(c, t), true);
        emit(g, " a[2];\n};\n");
        break;
    case TY_SLICE:
        emit(g, "struct %s {\n    ", tn);
        emit_held_ctype(g, type_elem(c, t));
        emit(g, " *ptr;\n    uint64_t len;\n};\n");
        break;
    case TY_VIEW:
        /* The pointer, the extents and the strides (3.6). */
        emit(g, "struct %s {  /* %s */\n    ", tn, type_name(c, t));
        emit_held_ctype(g, type_elem(c, t));
        emit(g, " *ptr;\n    uint64_t ext[%" PRIu64 "];\n    uint64_t str[%" PRIu64 "];\n};\n", type_get(c, t)->n,
             type_get(c, t)->n);
        break;
    case TY_OPTIONAL:
        emit(g, "struct %s {\n    bool has;\n", tn);
        if (repr(g, type_elem(c, t)) != TY_VOID)
            emit_member(g, "    ", type_elem(c, t), "", "value");
        emit(g, "};\n");
        break;
    case TY_ERRUNION: {
        /* { err, trace, union { value, error } }, without a value for
         * `void` (types.c) */
        TypeId vt = type_elem(c, t);
        emit(g, "struct %s {  /* %s */\n    bool err;\n    uint32_t trace;\n    union {\n", tn, type_name(c, t));
        if (vt != TY_VOID && vt != TY_NEVER)
            emit_member(g, "        ", vt, "", "value");
        if (type_error_boxed(c, type_err(c, t))) {
            /* Held out of line (DESIGN.md 5.6): a pointer to the value in
             * its counted block. */
            emit(g, "        ");
            emit_ctype_v(g, type_err(c, t), false);
            emit(g, " *error;\n");
        } else {
            emit_member(g, "        ", type_err(c, t), "", "error");
        }
        emit(g, "    };\n};\n");
        break;
    }
    case TY_RANGE:
        emit(g, "struct %s {\n", tn);
        /* first, last, stride, descending, empty (lower.c, range values) */
        emit_member(g, "    ", type_elem(c, t), "", "f0");
        emit_member(g, "    ", type_elem(c, t), "", "f1");
        emit(g, "    bhop_u128 f2;\n    bool f3;\n    bool f4;\n");
        /* start, end and inclusive, as written (5.13) */
        emit_member(g, "    ", type_elem(c, t), "", "f5");
        emit_member(g, "    ", type_elem(c, t), "", "f6");
        emit(g, "    bool f7;\n};\n");
        break;
    case TY_TUPLE:
        emit(g, "struct %s {\n", tn);
        for (uint32_t i = 0; i < type_list_len(c, t); i++) {
            /* A held C void token can occupy storage on the Microsoft ABI.
             * The BunnyHopper element has size zero and contributes no member. */
            if (repr(g, type_list(c, t)[i]) == TY_VOID)
                continue;
            char name[16];
            snprintf(name, sizeof name, "e%u", i);
            emit_member(g, "    ", type_list(c, t)[i], "", name);
        }
        emit(g, "};\n");
        break;
    case TY_STRUCT: case TY_UNION: {
        /* `@packed` and `@align` (4.7) become the GCC and Clang attributes
         * whose layout types.c computes. */
        DeclId d = type_decl(c, t);
        Decl *dp = decl_get(c, d);
        emit(g, "%s ", type_kind(c, t) == TY_UNION ? "union" : "struct");
        if ((dp->attrs & DA_PACKED) || dp->align) {
            emit(g, "__attribute__((");
            if (dp->attrs & DA_PACKED)
                emit(g, "packed%s", dp->align ? ", " : "");
            if (dp->align)
                emit(g, "aligned(%u)", dp->align);
            emit(g, ")) ");
        }
        emit(g, "%s {  /* %s */\n", tn, type_name(c, t));
        if (type_kind(c, t) == TY_UNION) {
            /* First, so that `{ 0 }` zeroes every byte: C initializes only
             * the first member of a union, and leaves the rest of an
             * automatic one unspecified. Its size is the union's own. */
            uint64_t size = 0, align = 0;
            if (!type_layout(c, t, &size, &align))
                size = 1;
            emit(g, "    uint8_t z[%" PRIu64 "];\n", size ? size : 1);
        }
        for (uint32_t i = 0; i < dp->count; i++) {
            Field *f = decl_field(c, d, i);
            emit(g, "    ");
            emit_ctype_v(g, f->type, true);
            emit(g, " f_%s", field_name(g, d, i));
            if (f->align)
                emit(g, " __attribute__((aligned(%u)))", f->align);
            emit(g, ";\n");
        }
        emit(g, "};\n");
        break;
    }
    case TY_ENUM: {
        DeclId d = type_decl(c, t);
        uint32_t nv = decl_get(c, d)->count;
        const char *tag = nv <= 0x100 ? "uint8_t" : nv <= 0x10000 ? "uint16_t" : "uint32_t";
        emit(g, "struct %s {  /* %s */\n    %s tag;\n", tn, type_name(c, t), tag);
        bool any = false;
        for (uint32_t v = 0; v < nv; v++)
            any |= decl_variant(c, d, v)->field_count > 0;
        if (any) {
            emit(g, "    union {\n");
            for (uint32_t v = 0; v < nv; v++)
                if (decl_variant(c, d, v)->field_count)
                    emit_member(g, "        ", type_payload(c, d, v), "v_", variant_name(g, d, v));
            emit(g, "    } u;\n");
        }
        emit(g, "};\n");
        break;
    }
    case TY_PAYLOAD: {
        /* The payload struct of a variant (3.3): a member of its enum's
         * union, and the type of payload bindings and `E.Variant`. A
         * payload without fields is an empty struct, size 0 in GNU C. */
        DeclId d = (DeclId)type_get(c, t)->a;
        uint32_t v = (uint32_t)type_get(c, t)->n;
        Variant *var = decl_variant(c, d, v);
        emit(g, "struct %s {  /* %s */\n", tn, type_name(c, t));
        for (uint32_t f = 0; f < var->field_count; f++) {
            const Field *fp = &c->prog->fields.items[var->first_field + f];
            emit(g, "    ");
            /* An indirect field (4.4): a pointer to its box. */
            emit_ctype_v(g, fp->type, !fp->indirect);
            emit(g, "%s f_%s", fp->indirect ? " *" : "", pfield_name(g, d, v, f));
            if (fp->align)
                emit(g, " __attribute__((aligned(%u)))", fp->align);
            emit(g, ";\n");
        }
        emit(g, "};\n");
        break;
    }
    default:
        return;
    }
    uint64_t size, align;
    if (type_layout(c, t, &size, &align)) {
        const char *what = type_name(c, t);
        emit(g, "_Static_assert(sizeof(%s) == %" PRIu64 " && _Alignof(%s) == %" PRIu64 ", \"layout of \" ",
             tn, size, tn, align);
        emit_message_string(g, what);               /* a C type's name has quotes */
        emit(g, ");\n");
    }
}

void gen_type(Cgen *g, uint32_t idx)
{
    TypeId t = g->pid.items[idx];
    SecSave s;
    if (!sec_open(g, &s, idx))
        return;
    const char *tn = tname(g, t);
    emit(g, "typedef %s %s %s;\n", type_kind(g->c, t) == TY_UNION ? "union" : "struct", tn, tn);
    sec_close(g, &s, CG_TDECL);
    if (!g->define.items[idx])
        return;
    if (!sec_open(g, &s, idx))
        return;
    define_type(g, t);
    sec_close(g, &s, CG_TDEF);
    if (nominal(g, t))
        vec_push(&g->c->arena, &g->rec->types, t);
}
/* ---- Integer helpers -------------------------------------------------------- */


/* Whether a part of type t is a `shared T` held as a bare pointer (also
 * a `?shared T`), which `step` glue releases itself. */
static bool step_ref(Cgen *g, TypeId t)
{
    t = repr(g, t);
    return type_kind(g->c, t) == TY_SHARED && !type_shared_indirect(g->c, t);
}

/* The type of field i: of struct d when d is set, else program field i. */
static TypeId step_field_type(Cgen *g, DeclId d, uint32_t i)
{
    return d ? decl_field(g->c, d, i)->type : g->c->prog->fields.items[i].type;
}

/* Whether an object of type t gets `step` glue (bhop_type.step, 7.4): a
 * struct, payload or enum with a field that is a `shared T`. */
static bool has_step_glue(Cgen *g, TypeId t)
{
    Compiler *c = g->c;
    switch (type_kind(c, t)) {
    case TY_STRUCT: {
        DeclId d = type_decl(c, t);
        for (uint32_t i = 0; i < decl_get(c, d)->count; i++)
            if (step_ref(g, decl_field(c, d, i)->type))
                return true;
        return false;
    }
    case TY_PAYLOAD: {
        Variant *var = decl_variant(c, (DeclId)type_get(c, t)->a, (uint32_t)type_get(c, t)->n);
        for (uint32_t i = 0; i < var->field_count; i++)
            if (step_ref(g, c->prog->fields.items[var->first_field + i].type))
                return true;
        return false;
    }
    case TY_ENUM: {
        DeclId d = type_decl(c, t);
        for (uint32_t v = 0; v < decl_get(c, d)->count; v++) {
            Variant *var = decl_variant(c, d, v);
            for (uint32_t i = 0; var->payload && i < var->field_count; i++)
                if (step_ref(g, c->prog->fields.items[var->first_field + i].type))
                    return true;
        }
        return false;
    }
    default:
        return false;
    }
}

/* The fields of `step` glue, last first, from step s on: each the step of
 * its index from the end. A handle whose release leaves its object to
 * destroy returns that object and the next step. Fields are those of
 * struct d (first is 0), or n program fields from `first`, at `p->` and
 * prefix pre. */
static void emit_step_fields(Cgen *g, const char *pre, DeclId d, uint32_t first, uint32_t n)
{
    uint32_t e;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t i = n - 1 - k;
        TypeId ft = step_field_type(g, d, first + i);
        if (step_ref(g, ft))
            emit(g, "    if (s <= %u && (*child = bhop_ref_release_take(p->%sf_%s)))\n        return %u;\n", k, pre,
                 step_field_name(g, d, first + i), k + 1);
        else if ((e = part_glue(g, ft)) && !d && g->c->prog->fields.items[first + i].indirect)
            emit(g, "    if (s <= %u)\n        bhop_box_drop((void **)&p->%sf_%s, %s);\n", k, pre,
                 step_field_name(g, d, first + i), glue_ref(g, CK_BSTEP, e));
        else if (e)
            emit(g, "    if (s <= %u)\n        %s(&p->%sf_%s);\n", k, glue_ref(g, CK_DROP, e), pre,
                 step_field_name(g, d, first + i));
    }
}

/* ---- Glue pieces ------------------------------------------------------------ */

const char *cat(Cgen *g, const char *a, const char *b, const char *c, const char *d)
{
    size_t n = strlen(a) + strlen(b) + strlen(c) + strlen(d) + 1;
    char *s = arena_alloc(&g->c->arena, n);
    snprintf(s, n, "%s%s%s%s", a, b, c, d);
    return s;
}

static const char *glue_prefix(CgKind k)
{
    switch (k) {
    case CK_DROP: return "kdrop_";
    case CK_RET: return "kret_";
    case CK_OWN: return "kown_";
    case CK_PARTS: return "kparts_";
    case CK_STEP: return "kstep_";
    case CK_FREE: return "kfree_";
    case CK_FREEV: return "kfreev_";
    case CK_SHTR: return "ksh_";
    case CK_BSTEP: return "kbstep_";
    default: return "kdropv_";
    }
}

/* The role of glue of kind k in its symbol (DESIGN.md 6.1). */
static const char *glue_role(CgKind k)
{
    switch (k) {
    case CK_DROP: return "#drop";
    case CK_RET: return "#ret";
    case CK_OWN: return "#own";
    case CK_PARTS: return "#parts";
    case CK_STEP: return "#step";
    case CK_FREE: return "#free";
    case CK_FREEV: return "#free_void";
    case CK_SHTR: return "#shared_refs";
    case CK_BSTEP: return "#box_step";
    default: return "#drop_void";
    }
}

/* Glue of drop glue id's type, named after the type: a nominal type's
 * belongs to the type's unit, except the `void *` form an Error holds,
 * which its users copy. */
static bool free_pure(Cgen *g, uint32_t id);

/* Glue of kind for id's type exactly, without the substitution below. */
const char *glue_ref_exact(Cgen *g, CgKind kind, uint32_t id)
{
    TypeId t = repr(g, g->kp->drops.items[id].type);
    const char *name = hexname(g, glue_prefix(kind), cn_type(g->c, t));
    /* Free glue, cold and needed by few units, is copied into each unit
     * that names it rather than defined with its type for every type. So
     * is the step of a box (CK_BSTEP): whether a type is ever held in a
     * box is decided by the enums holding it, such as an instance of a
     * generic enum whose unit is not the type's, so its own record cannot
     * know to define it. */
    bool owned = kind != CK_DROPV && kind != CK_FREEV && kind != CK_FREE && kind != CK_SHTR && kind != CK_BSTEP
                 && nominal(g, t);
    need_named(g, name, kind, id, 0, owned, owned ? cn_unit_type(g->c, t) : (Hash){ 0, 0 });
    return name;
}

/* The free glue of a type whose drop glue runs no `drop` is its drop
 * glue, run while bhop_reaping is set (free_pure): only the types that
 * need one get free glue of their own. A reference by pointer (CK_FREEV)
 * names the drop glue; a direct call names free glue, except from a frame
 * record (free_call), because one more caller of a static function keeps
 * gcc -O1 from inlining it where it is called once. */
const char *glue_ref(Cgen *g, CgKind kind, uint32_t id)
{
    if (kind == CK_FREEV && free_pure(g, id))
        kind = CK_DROPV;
    return glue_ref_exact(g, kind, id);
}

static bool shtr_needed(Cgen *g, uint32_t id);

uint32_t kind_glue(Cgen *g, CgKind kind, TypeId t)
{
    uint32_t id = part_glue(g, t);
    return kind != CK_SHTR || shtr_needed(g, id) ? id : 0;
}

static void emit_part_call(Cgen *g, const char *indent, CgKind kind, uint32_t e, const char *path)
{
    emit(g, "%s%s(&p->%s%s);\n", indent, glue_ref(g, kind, e), path, kind == CK_SHTR ? ", v" : "");
}

/* emit_part_call of an indirect field (4.4), the pointer to its box at
 * p->path, null when its value moved out: drop destroys the value and
 * frees the box with step glue (bhop_box_drop), free glue frees both. */
static void emit_box_part_call(Cgen *g, const char *indent, CgKind kind, uint32_t e, const char *path)
{
    switch (kind) {
    case CK_DROP:
        emit(g, "%sbhop_box_drop((void **)&p->%s, %s);\n", indent, path, glue_ref(g, CK_BSTEP, e));
        break;
    case CK_FREE:
        emit(g, "%sif (p->%s) {\n%s    %s(p->%s);\n%s    bhop_box_free((void **)&p->%s);\n%s}\n", indent, path,
             indent, glue_ref(g, CK_FREE, e), path, indent, path, indent);
        break;
    case CK_RET:
        break;                      /* never copied: owned (7.1) */
    default:
        emit(g, "%sif (p->%s)\n%s    %s(p->%s%s);\n", indent, path, indent, glue_ref(g, kind, e), path,
             kind == CK_SHTR ? ", v" : "");
        break;
    }
}

/* The parts of the value at p, by glue of `kind`: drop destroys them in
 * reverse order (7.4), retain (KRF_RETAIN) and the leak report's walk
 * (CK_SHTR) visit them in order. */
static void emit_glue_parts(Cgen *g, TypeId t, CgKind kind)
{
    Compiler *c = g->c;
    bool rev = kind == CK_DROP;
    bool visit = kind == CK_SHTR;
    uint32_t e;
    if (kind == CK_SHTR && !kind_glue(g, kind, t))
        return;
    switch (type_kind(c, t)) {
    case TY_STRUCT: {
        DeclId dd = type_decl(c, t);
        const Decl *d = decl_get(c, dd);
        if (visit && kir_trace_container(c, t) == KTRACE_LIST) {
            /* A `List`'s elements, through its buffer. */
            if ((e = kind_glue(g, kind, type_elem(c, decl_field(c, dd, 0)->type))))
                emit(g, "    { uint64_t i;\n    for (i = 0; i < p->f_%s; i++)\n        %s(&p->f_%s[i]%s); }\n",
                     field_name(g, dd, 1), glue_ref(g, kind, e), field_name(g, dd, 0), visit ? ", v" : "");
            break;
        }
        if (visit && kir_trace_container(g->c, t) == KTRACE_MAP) {
            /* A `Map`'s table, through its pointer, when it has one. */
            if ((e = kind_glue(g, kind, type_elem(c, decl_field(c, dd, 0)->type))))
                emit(g, "    if (p->f_%s)\n        %s(p->f_%s%s);\n", field_name(g, dd, 0), glue_ref(g, kind, e),
                     field_name(g, dd, 0), visit ? ", v" : "");
            break;
        }
        for (uint32_t k = 0; k < d->count; k++) {
            uint32_t i = rev ? d->count - 1 - k : k;
            if ((e = kind_glue(g, kind, decl_field(c, dd, i)->type)))
                emit_part_call(g, "    ", kind, e, cat(g, "f_", field_name(g, dd, i), "", ""));
        }
        break;
    }
    case TY_PAYLOAD: {
        DeclId pd = (DeclId)type_get(c, t)->a;
        uint32_t v = (uint32_t)type_get(c, t)->n;
        Variant *var = decl_variant(c, pd, v);
        for (uint32_t k = 0; k < var->field_count; k++) {
            uint32_t i = rev ? var->field_count - 1 - k : k;
            if ((e = kind_glue(g, kind, c->prog->fields.items[var->first_field + i].type)))
                (c->prog->fields.items[var->first_field + i].indirect ? emit_box_part_call : emit_part_call)(
                    g, "    ", kind, e, cat(g, "f_", pfield_name(g, pd, v, i), "", ""));
        }
        break;
    }
    case TY_ENUM: {
        DeclId dd = type_decl(c, t);
        const Decl *d = decl_get(c, dd);
        emit(g, "    switch (p->tag) {\n");
        for (uint32_t v = 0; v < d->count; v++) {
            Variant *var = decl_variant(c, dd, v);
            if (!var->payload)
                continue;
            emit(g, "    case %u:\n", v);
            for (uint32_t k = 0; k < var->field_count; k++) {
                uint32_t i = rev ? var->field_count - 1 - k : k;
                if ((e = kind_glue(g, kind, c->prog->fields.items[var->first_field + i].type)))
                    (c->prog->fields.items[var->first_field + i].indirect ? emit_box_part_call : emit_part_call)(
                        g, "        ", kind, e, cat(g, "u.v_", variant_name(g, dd, v), ".f_", pfield_name(g, dd, v, i)));
            }
            emit(g, "        break;\n");
        }
        emit(g, "    default:\n        break;\n    }\n");
        break;
    }
    case TY_ARRAY:
        if ((e = kind_glue(g, kind, type_elem(c, t)))) {
            const char *fn = glue_ref(g, kind, e);
            if (rev)
                emit(g, "    { size_t i;\n    for (i = %" PRIu64 "; i-- > 0;)\n        %s(&p->a[i]); }\n",
                     (uint64_t)type_get(c, t)->n, fn);
            else
                emit(g, "    { size_t i;\n    for (i = 0; i < %" PRIu64 "; i++)\n        %s(&p->a[i]%s); }\n",
                     (uint64_t)type_get(c, t)->n, fn, visit ? ", v" : "");
        }
        break;
    case TY_TUPLE: {
        uint32_t n = type_list_len(c, t);
        for (uint32_t k = 0; k < n; k++) {
            uint32_t i = rev ? n - 1 - k : k;
            if ((e = kind_glue(g, kind, type_list(c, t)[i]))) {
                char name[16];
                snprintf(name, sizeof name, "e%u", i);
                emit_part_call(g, "    ", kind, e, name);
            }
        }
        break;
    }
    case TY_OPTIONAL:
        if ((e = kind_glue(g, kind, type_elem(c, t)))) {
            emit(g, "    if (p->has)\n");
            emit_part_call(g, "        ", kind, e, "value");
        }
        break;
    case TY_ERRUNION: {
        uint32_t ev = kind_glue(g, kind, type_elem(c, t)), ee = kind_glue(g, kind, type_err(c, t));
        if (type_error_boxed(c, type_err(c, t))) {
            /* Held out of line (DESIGN.md 5.6). A sendable value's block
             * is shared by the union's copies and released as an
             * `Error`'s heap copy is. A value that is not sendable has a
             * block of its own, copied with the union, so that it is a
             * part of it as an inline value is: freed through the
             * pointer. */
            bool own = !type_sendable(c, type_err(c, t));
            if (kind == CK_DROP)
                emit(g, "    if (p->err)\n        bhop_errbox_drop((void **)&p->error);\n");
            else if (kind == CK_FREE)
                emit(g, "    if (p->err)\n        bhop_errbox_%s((void **)&p->error);\n", own ? "free" : "reap");
            else if (kind == CK_RET && own)
                emit(g, "    if (p->err)\n        bhop_errbox_clone((void **)&p->error);\n");
            else if (kind == CK_RET)
                emit(g, "    if (p->err)\n        bhop_errbox_retain(p->error);\n");
            else if (ee && visit)
                emit(g, "    if (p->err && p->error)\n        %s(p->error%s);\n", glue_ref(g, kind, ee),
                     visit ? ", v" : "");
        } else if (ee) {
            emit(g, "    if (p->err)\n");
            emit_part_call(g, "        ", kind, ee, "error");
        }
        if (ev) {
            emit(g, "    if (!p->err)\n");
            emit_part_call(g, "        ", kind, ev, "value");
        }
        break;
    }
    case TY_ANYERROR:
        if (kind == CK_DROP)
            emit(g, "    bhop_error_drop(p);\n");
        else if (kind == CK_FREE)
            emit(g, "    bhop_error_reap(p);\n");
        else if (kind == CK_RET)
            emit(g, "    bhop_error_retain(p);\n");
        break;
    case TY_ONCE_FN: case TY_SHARED: {
        const char *what = type_kind(c, t) == TY_ONCE_FN ? "p->env"
                           : !type_shared_indirect(c, t) ? "*p"
                           : type_kind(c, type_elem(c, t)) == TY_DYN ? "p->data" : "p->env";
        /* Free glue releases a handle as drop glue does: bhop_ref_release
         * reaps while bhop_reaping is set. */
        if (visit)
            emit(g, "    bhop_trace_ref(v, %s);\n", what);
        else
            emit(g, "    bhop_ref_%s(%s);\n", kind == CK_DROP || kind == CK_FREE ? "release" : "retain", what);
        break;
    }
    case TY_STR:
        if (!visit)
            emit(g, "    bhop_str_%s(p);\n", kind == CK_DROP || kind == CK_FREE ? "release" : "retain");
        break;
    default:
        break;
    }
}

/* kfree_<h>: free glue (DESIGN.md 7.6), the destruction of the value at p
 * without any `drop`, for the reclamation of a stopped task: its parts
 * by free glue, references released by bhop_ref_reap. The prelude's types
 * whose own `drop` frees what they hold are freed here directly: a
 * `List`'s elements and buffer, and the runtime's records of `Task`,
 * runtime-managed task records. */
static void emit_free_glue(Cgen *g, TypeId t)
{
    Compiler *c = g->c;
    if (type_kind(c, t) == TY_STRUCT) {
        DeclId dd = type_decl(c, t);
        const Decl *d = decl_get(c, dd);
        DeclId gd = d->generic;
        if (gd && gd == c->prog->list_decl && d->count >= 2
            && type_kind(c, decl_field(c, dd, 0)->type) == TY_BUF) {
            uint32_t e = part_glue(g, type_elem(c, decl_field(c, dd, 0)->type));
            if (e)
                emit(g, "    { uint64_t i;\n    for (i = p->f_%s; i-- > 0;)\n        %s(&p->f_%s[i]); }\n",
                     field_name(g, dd, 1), glue_ref(g, CK_FREE, e), field_name(g, dd, 0));
            emit(g, "    bhop_buf_free(p->f_%s);\n", field_name(g, dd, 0));
            return;
        }
        if (kir_trace_container(g->c, t) == KTRACE_MAP) {
            uint32_t e = part_glue(g, type_elem(c, decl_field(c, dd, 0)->type));
            emit(g, "    if (p->f_%s) {\n", field_name(g, dd, 0));
            if (e)
                emit(g, "        %s(p->f_%s);\n", glue_ref(g, CK_FREE, e), field_name(g, dd, 0));
            emit(g, "        bhop_buf_free(p->f_%s);\n    }\n", field_name(g, dd, 0));
            return;
        }
        const char *fn = !gd ? NULL
                         : gd == c->prog->task_decl ? "bhop_task_reap"
                         : NULL;
        if (fn) {
            emit(g, "    %s(p->f_%s);\n", fn, field_name(g, dd, 0));
            return;
        }
    }
    emit_glue_parts(g, t, CK_FREE);
    emit(g, "    (void)p;\n");
}

/* Whether the drop glue of id's type is its free glue while bhop_reaping
 * is set: no `drop` of its own or of its parts, nothing the prelude frees
 * in its `drop` or the runtime reaps apart (`Error`). Handles and
 * strings are released the same way in both. */
static bool parts_free_pure(Cgen *g, TypeId t);

static bool free_pure(Cgen *g, uint32_t id)
{
    if (!id)
        return true;
    if (!g->fpure) {
        g->fpure = arena_alloc(&g->c->arena, g->kp->drops.len + 1);
        memset(g->fpure, 0, g->kp->drops.len + 1);
    }
    if (g->fpure[id])
        return g->fpure[id] != 2;
    g->fpure[id] = 3;
    bool pure = !g->kp->drops.items[id].inst && parts_free_pure(g, repr(g, g->kp->drops.items[id].type));
    g->fpure[id] = pure ? 1 : 2;
    return pure;
}

static bool parts_free_pure(Cgen *g, TypeId t)
{
    Compiler *c = g->c;
    switch (type_kind(c, t)) {
    case TY_STRUCT: {
        DeclId dd = type_decl(c, t);
        const Decl *d = decl_get(c, dd);
        if (d->generic && (d->generic == c->prog->list_decl || d->generic == c->prog->map_decl
                           || d->generic == c->prog->task_decl))
            return false;
        for (uint32_t i = 0; i < d->count; i++)
            if (!free_pure(g, part_glue(g, decl_field(c, dd, i)->type)))
                return false;
        return true;
    }
    case TY_PAYLOAD: {
        Variant *var = decl_variant(c, (DeclId)type_get(c, t)->a, (uint32_t)type_get(c, t)->n);
        for (uint32_t i = 0; i < var->field_count; i++)
            if (!free_pure(g, part_glue(g, c->prog->fields.items[var->first_field + i].type)))
                return false;
        return true;
    }
    case TY_ENUM: {
        DeclId dd = type_decl(c, t);
        const Decl *d = decl_get(c, dd);
        for (uint32_t v = 0; v < d->count; v++) {
            Variant *var = decl_variant(c, dd, v);
            if (!var->payload)
                continue;
            for (uint32_t i = 0; i < var->field_count; i++)
                if (!free_pure(g, part_glue(g, c->prog->fields.items[var->first_field + i].type)))
                    return false;
        }
        return true;
    }
    case TY_ARRAY: case TY_OPTIONAL:
        return free_pure(g, part_glue(g, type_elem(c, t)));
    case TY_TUPLE: {
        uint32_t n = type_list_len(c, t);
        for (uint32_t i = 0; i < n; i++)
            if (!free_pure(g, part_glue(g, type_list(c, t)[i])))
                return false;
        return true;
    }
    case TY_ERRUNION:
        /* An error held out of line is released by bhop_errbox_reap. */
        return free_pure(g, part_glue(g, type_elem(c, t)))
               && !type_error_boxed(c, type_err(c, t)) && free_pure(g, part_glue(g, type_err(c, t)));
    case TY_ONCE_FN: case TY_SHARED: case TY_STR:
        return true;
    default:
        return false;
    }
}

static bool shtr_needed(Cgen *g, uint32_t id)
{
    g->trace_query.c = g->c;
    g->trace_query.kp = g->kp;
    return kir_trace_needed(&g->trace_query, id);
}

/* kstep_<h>: the `step` glue of an object type (bhop_type.step, 7.4). */
static void emit_step_glue(Cgen *g, TypeId t)
{
    Compiler *c = g->c;
    switch (type_kind(c, t)) {
    case TY_STRUCT: {
        DeclId dd = type_decl(c, t);
        emit_step_fields(g, "", dd, 0, decl_get(c, dd)->count);
        break;
    }
    case TY_PAYLOAD: {
        Variant *var = decl_variant(c, (DeclId)type_get(c, t)->a, (uint32_t)type_get(c, t)->n);
        emit_step_fields(g, "", 0, var->first_field, var->field_count);
        break;
    }
    default: {      /* TY_ENUM */
        DeclId dd = type_decl(c, t);
        emit(g, "    switch (p->tag) {\n");
        for (uint32_t v = 0; v < decl_get(c, dd)->count; v++) {
            Variant *var = decl_variant(c, dd, v);
            if (!var->payload)
                continue;
            emit(g, "    case %u:\n", v);
            emit_step_fields(g, cat(g, "u.v_", variant_name(g, dd, v), ".", ""), 0, var->first_field,
                             var->field_count);
            emit(g, "        break;\n");
        }
        emit(g, "    default:\n        break;\n    }\n");
        break;
    }
    }
}

/* Whether a value of type t holds a box in its own storage (4.4): an
 * indirect field of an enum in it, not behind a pointer. Memoized. */
static bool holds_box(Cgen *g, TypeId t, int depth)
{
    Compiler *c = g->c;
    t = repr(g, t);
    uint32_t m;
    if (u32map_get(&g->hb_memo, t, &m))
        return m == 2;
    if (depth > 64)
        return false;
    bool r = false;
    switch (type_kind(c, t)) {
    case TY_STRUCT: {
        DeclId d = type_decl(c, t);
        for (uint32_t i = 0; i < decl_get(c, d)->count && !r; i++)
            r = holds_box(g, decl_field(c, d, i)->type, depth + 1);
        break;
    }
    case TY_PAYLOAD: case TY_ENUM: {
        DeclId d = (DeclId)type_get(c, t)->a;
        if (type_kind(c, t) == TY_ENUM && decl_get(c, d)->base)
            break;
        uint32_t v0 = type_kind(c, t) == TY_PAYLOAD ? (uint32_t)type_get(c, t)->n : 0;
        uint32_t v1 = type_kind(c, t) == TY_PAYLOAD ? v0 + 1 : decl_get(c, d)->count;
        for (uint32_t v = v0; v < v1 && !r; v++) {
            const Variant *var = decl_variant(c, d, v);
            for (uint32_t i = 0; i < var->field_count && !r; i++) {
                const Field *f = &c->prog->fields.items[var->first_field + i];
                r = f->indirect || holds_box(g, f->type, depth + 1);
            }
        }
        break;
    }
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, t) && !r; i++)
            r = holds_box(g, type_list(c, t)[i], depth + 1);
        break;
    case TY_OPTIONAL:
        r = holds_box(g, type_elem(c, t), depth + 1);
        break;
    default:
        break;
    }
    u32map_put(&c->arena, &g->hb_memo, t, r ? 2 : 1);
    return r;
}

static const char *num_str(Cgen *g, uint32_t n)
{
    char *s = arena_alloc(&g->c->arena, 12);
    snprintf(s, 12, "%u", n);
    return s;
}

static void emit_drop_call(Cgen *g, InstId inst, const char *arg, const char *indent)
{
    bool boundary = !enum_drop_hook(g, inst);
    if (boundary)
        emit(g, "%sbhop_cleanup_depth += BHOP_DROPPING;\n", indent);
    emit(g, "%s%s(%s%s);\n", indent, fn_ref(g, inst), arg, inst_tracks(g, inst) ? ", (bhop_callsite){0}" : "");
    if (boundary)
        emit(g, "%sbhop_cleanup_depth -= BHOP_DROPPING;\n", indent);
}

/* The steps of kbstep_<h> (bhop_rt.h) for the value of type t at C lvalue
 * `path`, present when C condition `guard` holds (or always when it is
 * empty), from step *k on: the steps of drop glue (7.4), the type's own
 * `drop` and then its parts, the last first, flattened through the
 * structs, payloads, enums, tuples and optionals that hold a box in their
 * own storage, so that each box is a step that returns it. Parts holding
 * no box are destroyed by their drop glue. */
static void emit_bstep(Cgen *g, TypeId t, const char *path, const char *guard, uint32_t *k, int depth)
{
    Compiler *c = g->c;
    t = repr(g, t);
    uint32_t e = part_glue(g, t);
    if (!e)
        return;
    const char *and = *guard ? " && " : "";
    if (depth > 32 || !holds_box(g, t, 0)) {
        emit(g, "    if (s <= %u%s%s)\n        %s(&%s);\n", (*k)++, and, guard, glue_ref(g, CK_DROP, e), path);
        return;
    }
    const KirDropGlue *dg = &g->kp->drops.items[e];
    if (dg->inst) {
        emit(g, "    if (s <= %u%s%s) {\n", (*k)++, and, guard);
        emit_drop_call(g, dg->inst, cat(g, "&", path, "", ""), "        ");
        emit(g, "    }\n");
    }
    switch (type_kind(c, t)) {
    case TY_STRUCT: {
        DeclId d = type_decl(c, t);
        for (uint32_t j = decl_get(c, d)->count; j-- > 0;)
            emit_bstep(g, decl_field(c, d, j)->type, cat(g, path, ".f_", field_name(g, d, j), ""), guard, k,
                       depth + 1);
        break;
    }
    case TY_PAYLOAD: case TY_ENUM: {
        DeclId d = (DeclId)type_get(c, t)->a;
        bool en = type_kind(c, t) == TY_ENUM;
        uint32_t v0 = en ? 0 : (uint32_t)type_get(c, t)->n;
        uint32_t v1 = en ? decl_get(c, d)->count : v0 + 1;
        for (uint32_t v = v0; v < v1; v++) {
            const Variant *var = decl_variant(c, d, v);
            if (!var->field_count)
                continue;
            const char *vg = en ? cat(g, guard, and, path, cat(g, ".tag == ", num_str(g, v), "", "")) : guard;
            const char *vand = *vg ? " && " : "";
            const char *vp = en ? cat(g, path, ".u.v_", variant_name(g, d, v), "") : path;
            for (uint32_t j = var->field_count; j-- > 0;) {
                const Field *f = &c->prog->fields.items[var->first_field + j];
                const char *fp = cat(g, vp, ".f_", pfield_name(g, d, v, j), "");
                uint32_t fe = part_glue(g, repr(g, f->type));
                if (f->indirect && fe) {
                    emit(g, "    if (s <= %u%s%s && %s) {\n        *child = %s;\n        *cstep = (void *)%s;\n"
                            "        %s = NULL;\n        return %u;\n    }\n",
                         *k, vand, vg, fp, fp, glue_ref(g, CK_BSTEP, fe), fp, *k + 1);
                    (*k)++;
                } else if (!f->indirect) {
                    emit_bstep(g, f->type, fp, vg, k, depth + 1);
                }
            }
        }
        break;
    }
    case TY_TUPLE:
        for (uint32_t j = type_list_len(c, t); j-- > 0;)
            emit_bstep(g, type_list(c, t)[j], cat(g, path, ".e", num_str(g, j), ""), guard, k, depth + 1);
        break;
    case TY_OPTIONAL:
        emit_bstep(g, type_elem(c, t), cat(g, path, ".value", "", ""), cat(g, guard, and, path, ".has"), k,
                   depth + 1);
        break;
    default:
        emit(g, "    if (s <= %u%s%s)\n        %s(&%s);\n", (*k)++, and, guard, glue_ref(g, CK_DROP, e), path);
        break;
    }
}

/* The head of glue `name` of kind k for type t, without `;` or body. */
static void emit_glue_head(Cgen *g, CgKind k, TypeId t, const char *sc, const char *name)
{
    switch (k) {
    case CK_DROP: case CK_RET: case CK_FREE: case CK_SHTR:
        emit(g, "%svoid %s(", sc, name);
        emit_ctype(g, t);
        emit(g, k == CK_SHTR ? " *p, bhop_visitor *v)" : " *p)");
        break;
    case CK_STEP:
        emit(g, "%suint32_t %s(void *vp, uint32_t s, void **child)", sc, name);
        break;
    case CK_BSTEP:
        emit(g, "%suint32_t %s(void *vp, uint32_t s, void **child, void **cstep)", sc, name);
        break;
    case CK_PARTS:
        emit(g, "%svoid %s(void *vp)", sc, name);
        break;
    default:        /* CK_OWN, CK_DROPV */
        emit(g, "%svoid %s(void *p)", sc, name);
        break;
    }
}

void gen_glue(Cgen *g, uint32_t idx)
{
    const CgPiece pc = g->rec->pieces.items[idx];
    CgKind k = (CgKind)pc.kind;
    bool owned = !hash_zero(pc.owner);
    uint32_t id = g->pid.items[idx];
    const KirDropGlue *dg = &g->kp->drops.items[id];
    TypeId t = repr(g, dg->type);
    bool inl = k == CK_DROP && inline_enum_drop(g, t);
    g->rec->pieces.items[idx].inl = inl;
    SecSave sv;
    if (!sec_open(g, &sv, idx))
        return;
    emit_glue_head(g, k, t, sc_decl(owned), pc.name);
    emit_sym(g, pc.name, type_role_sym(g, t, glue_role(k), cn_type(g->c, t)));
    emit(g, ";\n");
    sec_close(g, &sv, CG_PROTO);
    if (!g->define.items[idx] || !sec_open(g, &sv, idx))
        return;
    emit(g, "\n");
    const char *sc = sc_def(owned);
    emit_glue_head(g, k, t, inl ? cat(g, sc, "inline __attribute__((always_inline)) ", "", "") : sc, pc.name);
    emit(g, "\n{\n");
    switch (k) {
    case CK_DROP:
        emit(g, "    BHOP_DROP_GUARD(p);\n");
        /* The type's own `drop` (a `mut self` method takes the pointer),
         * then its parts. */
        /* Cleanup code, never cancelled (11.3); BHOP_DROPPING marks a
         * destruction in progress for a stop (DESIGN.md 7.6). */
        if (dg->inst)
            emit_drop_call(g, dg->inst, "p", "    ");
        emit_glue_parts(g, t, CK_DROP);
        break;
    case CK_FREE:
        emit_free_glue(g, t);
        break;
    case CK_FREEV:
        emit(g, "    %s(p);\n", glue_ref(g, CK_FREE, id));
        break;
    case CK_RET:
        emit_glue_parts(g, t, CK_RET);
        break;
    case CK_SHTR:
        emit_glue_parts(g, t, k);
        emit(g, "    (void)p;\n    (void)v;\n");
        break;
    case CK_OWN:
        emit(g, "    ");
        emit_ctype(g, t);
        emit(g, " *bhop_root = p;\n    BHOP_DROP_GUARD(bhop_root);\n    (void)bhop_root;\n");
        /* An object's own `drop`, which its destruction runs before its
         * parts' (7.4). */
        emit_drop_call(g, dg->inst, "p", "    ");
        break;
    case CK_PARTS:
        emit(g, "    ");
        emit_ctype(g, t);
        emit(g, " *p = vp;\n");
        emit_glue_parts(g, t, CK_DROP);
        emit(g, "    (void)p;\n");
        break;
    case CK_STEP:
        emit(g, "    ");
        emit_ctype(g, t);
        emit(g, " *p = vp;\n");
        emit_step_glue(g, t);
        emit(g, "    (void)s;\n    (void)child;\n    return BHOP_STEP_DONE;\n");
        break;
    case CK_BSTEP: {
        emit(g, "    ");
        emit_ctype(g, t);
        emit(g, " *p = vp;\n    BHOP_DROP_GUARD(p);\n");
        uint32_t n = 0;
        emit_bstep(g, t, "(*p)", "", &n, 0);
        emit(g, "    (void)p;\n    (void)s;\n    (void)child;\n    (void)cstep;\n    return BHOP_STEP_DONE;\n");
        break;
    }
    default:        /* CK_DROPV: as an Error holds it, for the value it copied (9.5) */
        emit(g, "    %s(p);\n", glue_ref(g, CK_DROP, id));
        break;
    }
    emit(g, "}\n");
    sec_close(g, &sv, CG_CODE);
}

/* ---- Type descriptors, formatters, tables ---------------------------------------- */

/* `kti_<h>`: the descriptor of objects of type vt (bhop_type, 7.4), drop
 * glue `drop` of it (0: none). */
const char *kti_ref(Cgen *g, TypeId vt, uint32_t drop)
{
    TypeId t = repr(g, vt);
    const char *name = hexname(g, "kti_", cn_type(g->c, t));
    bool owned = nominal(g, t);
    need_named(g, name, CK_KTI, t, drop, owned, owned ? cn_unit_type(g->c, t) : (Hash){ 0, 0 });
    return name;
}

void gen_kti(Cgen *g, uint32_t idx)
{
    const CgPiece pc = g->rec->pieces.items[idx];
    bool owned = !hash_zero(pc.owner);
    TypeId t = g->pid.items[idx];
    uint32_t id = g->paux.items[idx];
    SecSave sv;
    if (!sec_open(g, &sv, idx))
        return;
    emit(g, "%sconst bhop_type %s;\n", sc_decl(owned), pc.name);
    sec_close(g, &sv, CG_PROTO);
    if (!g->define.items[idx] || !sec_open(g, &sv, idx))
        return;
    emit(g, "\n%sconst bhop_type %s = { sizeof(", sc_def(owned), pc.name);
    emit_ctype(g, t);
    emit(g, "), _Alignof(");
    emit_ctype(g, t);
    emit(g, "), ");
    if (!id) {
        emit(g, "0, 0, 0, 0 };\n");
        sec_close(g, &sv, CG_CODE);
        return;
    }
    if (g->kp->drops.items[id].inst)
        emit(g, "%s, ", glue_ref(g, CK_OWN, id));
    else
        emit(g, "0, ");
    emit(g, "%s, ", glue_ref(g, CK_PARTS, id));
    if (has_step_glue(g, repr(g, g->kp->drops.items[id].type)))
        emit(g, "%s, ", glue_ref(g, CK_STEP, id));
    else
        emit(g, "0, ");
    /* The leak report's walk (test contract 2.5). */
    if (shtr_needed(g, id))
        emit(g, "(void (*)(void *, bhop_visitor *))%s };\n", glue_ref(g, CK_SHTR, id));
    else
        emit(g, "0 };\n");
    sec_close(g, &sv, CG_CODE);
}

/* `kfmt_<h>`: formatter id, named after the type it formats. */
const char *fmt_ref(Cgen *g, uint32_t id)
{
    const char *name = hexname(g, "kfmt_", cn_type(g->c, g->kp->formatters.items[id].type));
    need_named(g, name, CK_FMT, id, 0, false, (Hash){ 0, 0 });
    return name;
}

void gen_fmt(Cgen *g, uint32_t idx)
{
    const char *name = g->rec->pieces.items[idx].name;
    SecSave sv;
    if (!sec_open(g, &sv, idx))
        return;
    emit(g, "static void %s(void *self, bhop_fmt *f)", name);
    TypeId ft = g->kp->formatters.items[g->pid.items[idx]].type;
    emit_sym(g, name, type_role_sym(g, ft, "#format", cn_type(g->c, ft)));
    emit(g, ";\n");
    sec_close(g, &sv, CG_PROTO);
    if (!g->define.items[idx] || !sec_open(g, &sv, idx))
        return;
    emit_formatter(g, g->pid.items[idx], name);
    sec_close(g, &sv, CG_CODE);
}

