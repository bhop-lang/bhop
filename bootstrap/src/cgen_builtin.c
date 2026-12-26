/* C emission for std/math and prelude/stdlib builtin.pending() intrinsics. */
#include "cgen_internal.h"

/* std/math's functions (std.md 13), one C operation of the instance's
 * type T: false for another name. f16 and bf16 compute in double, which
 * holds them exactly: a square root rounded to double and then to the
 * narrow type is still correctly rounded (53 >= 2 * 11 + 2), and fma
 * rounds to odd first (bhop_fma_odd). */
static bool emit_math(Cgen *g, const KirStmt *st, const char *name, TypeId t)
{
    static const char *const unary[] = {
        "sqrt", "floor", "ceil", "trunc", "round",
        "sin", "cos", "tan", "asin", "acos", "atan",
        "sinh", "cosh", "tanh",
        "exp", "exp2", "log", "log2", "log10"
    };
    static const char *const binary[] = { "atan2", "pow", "hypot", "copysign" };
    bool half = is_half(t);
    const char *hn = half ? half_name(t) : "";
    const char *suf = t == TY_F32 ? "f" : "";
    if (!strcmp(name, "rsqrt")) {
        if (half)
            emit(g, "    _0 = bhop_f64_to_%s(1.0 / __builtin_sqrt(bhop_%s_to_f64(_1)));\n    return _0;\n", hn, hn);
        else
            emit(g, "    _0 = %s / __builtin_sqrt%s(_1);\n    return _0;\n", t == TY_F32 ? "1.0f" : "1.0", suf);
        return true;
    }
    for (size_t i = 0; i < sizeof unary / sizeof unary[0]; i++) {
        if (strcmp(name, unary[i]))
            continue;
        if (half)
            emit(g, "    _0 = bhop_f64_to_%s(%s(bhop_%s_to_f64(_1)));\n    return _0;\n", hn, name, hn);
        else if (i < 5)
            emit(g, "    _0 = __builtin_%s%s(_1);\n    return _0;\n", name, suf);
        else
            emit(g, "    _0 = %s%s(_1);\n    return _0;\n", name, suf);
        return true;
    }
    for (size_t i = 0; i < sizeof binary / sizeof binary[0]; i++) {
        if (strcmp(name, binary[i]))
            continue;
        if (half)
            emit(g, "    _0 = bhop_f64_to_%s(%s(bhop_%s_to_f64(_1), bhop_%s_to_f64(_2)));\n    return _0;\n",
                 hn, name, hn, hn);
        else
            emit(g, "    _0 = %s%s(_1, _2);\n    return _0;\n", name, suf);
        return true;
    }
    if (!strcmp(name, "fma")) {
        if (half)
            emit(g, "    _0 = bhop_f64_to_%s(bhop_fma_odd(bhop_%s_to_f64(_1), bhop_%s_to_f64(_2), bhop_%s_to_f64(_3)));\n"
                    "    return _0;\n", hn, hn, hn, hn);
        else
            emit(g, "    _0 = __builtin_fma%s(_1, _2, _3);\n    return _0;\n", suf);
        return true;
    }
    if (!strcmp(name, "abs")) {
        if (half)
            emit(g, "    _0 = (bhop_%s){ (uint16_t)(_1.bits & 0x7FFFu) };\n", hn);
        else if (type_is_float(t)) {
            /* BunnyHopper abs clears the sign bit, including a NaN's (std
             * 13.2). Do not rely on the host's NaN handling for C fabs:
             * GCC can fold fabs(0.0 / 0.0) to a negative NaN when a
             * scratch translation unit exposes both operations. Keep
             * the representation operation explicit, as for halves. */
            const char *bits = t == TY_F32 ? "uint32_t" : "uint64_t";
            const char *mask = t == TY_F32 ? "UINT32_C(0x7fffffff)" : "UINT64_C(0x7fffffffffffffff)";
            emit(g, "    %s bhop_bits;\n", bits);
            emit(g, "    memcpy(&bhop_bits, &_1, sizeof bhop_bits);\n");
            emit(g, "    bhop_bits &= %s;\n", mask);
            emit(g, "    memcpy(&_0, &bhop_bits, sizeof _0);\n");
        } else if (type_is_signed(t)) {
            /* A direct call checks the minimum at the call (lower.c,
             * abs_check); a call through a function value here, unless
             * this is a kernel-wrapping specialization (`aux != 0`). */
            if (!g->kp->instances.items[g->b->inst].aux) {
                emit(g, "    if (_1 == ");
                emit_min(g, t);
                emit_check(g, st->span, "integer-overflow", "arithmetic overflow");
                emit(g, "    _0 = _1 < 0 ? (__typeof__(_1))-_1 : _1;\n");
            } else {
                const char *u = uint_wide(t);
                emit(g, "    _0 = _1 < 0 ? (");
                emit_ctype(g, t);
                emit(g, ")(-(%s)_1) : _1;\n", u);
            }
        } else
            emit(g, "    _0 = _1;\n");
        emit(g, "    return _0;\n");
        return true;
    }
    if (!strcmp(name, "min") || !strcmp(name, "max")) {
        bool mn = name[1] == 'i';
        if (type_is_float(t)) {
            /* IEEE 754-2019 minimum and maximum: a NaN wins, and -0.0 is
             * below 0.0. */
            const char *a = "_1", *b = "_2";
            if (half) {
                emit(g, "    double bhop_a = bhop_%s_to_f64(_1), bhop_b = bhop_%s_to_f64(_2);\n", hn, hn);
                a = "bhop_a";
                b = "bhop_b";
            }
            emit(g, "    if (%s != %s)\n        return _1;\n    if (%s != %s)\n        return _2;\n", a, a, b, b);
            emit(g, "    if (%s == %s)\n        return %s__builtin_signbit(%s) ? _1 : _2;\n", a, b, mn ? "" : "!", a);
            emit(g, "    return %s %s %s ? _1 : _2;\n", a, mn ? "<" : ">", b);
        } else {
            emit(g, "    return _2 %s _1 ? _2 : _1;\n", mn ? "<" : ">");
        }
        return true;
    }
    if (!strncmp(name, "checked_", 8)) {
        const char *op = name + 8;
        if (strcmp(op, "add") && strcmp(op, "sub") && strcmp(op, "mul"))
            return false;
        emit(g, "    __builtin_memset(&_0, 0, sizeof _0);\n"
                "    _0.has = !__builtin_%s_overflow(_1, _2, &_0.value);\n"
                "    if (!_0.has)\n        _0.value = 0;\n    return _0;\n", op);
        return true;
    }
    if (!strcmp(name, "truncate")) {
        /* Modulo 2^N, as C converts to an unsigned type and gcc to a
         * signed one. */
        emit(g, "    _0 = (__typeof__(_0))_1;\n    return _0;\n");
        return true;
    }
    if (!strcmp(name, "try_as")) {
        /* Every direct call is written in place (lower.c, lower_try_as);
         * through a function value, not implemented. */
        emit(g, "    bhop_not_implemented();\n");
        return true;
    }
    return false;
}

/* The body of a function of the prelude, std/time or std/sync whose
 * source is `builtin.pending()`, `bhop_x:<Type>.<name>` (DESIGN.md 7.2):
 * parameters _1.., result _0, as emit_body declares them. */
void emit_intrinsic(Cgen *g, const KirStmt *st, const char *name)
{
    Compiler *c = g->c;
    const KirBody *b = g->b;
    const KirInstance *in = &g->kp->instances.items[b->inst];
    TypeId t = in->ntargs ? in->targs[0] : TY_VOID;
    const char *rt = field_name(g, c->prog->task_decl, 0);  /* `rt` */
    /* The receiver's record: the receiver is passed by pointer when the
     * result borrows from it (lower_param_by_ref). */
    char self_rt[64];
    snprintf(self_rt, sizeof self_rt, lower_param_by_ref(c, in->fn, 0) ? "_1->f_%s" : "_1.f_%s", rt);
    const char *dot = strchr(name, '.');
#define IS(s) (!strcmp(name, s))
    if (IS("Task.join")) {
        if (is_void(g, t)) {
            emit(g, "    bhop_task_join(%s, NULL);\n    return;\n", self_rt);
        } else {
            emit(g, "    bhop_task_join(%s, &_0);\n    return _0;\n", self_rt);
        }
    } else if (IS("Task.join_op")) {
        emit(g, "    bhop_op_init((bhop_op *)&_0, 3, %s, 0);\n    return _0;\n", self_rt);
    } else if (IS("Task.drop")) {
        emit(g, "    bhop_task_drop(_1->f_%s);\n    return;\n", rt);
    } else if (IS("Scope.cancel")) {
        emit(g, "    bhop_task_scope_cancel(%s);\n    return;\n", self_rt);
    } else if (IS("Scope.is_cancelled")) {
        emit(g, "    _0 = bhop_task_scope_is_cancelled(%s);\n    return _0;\n", self_rt);
    } else if (IS("Scope.first_error")) {
        if (type_opt_niche(c, b->locals.items[0].type)) {
            unsupported(g, name);
            return;
        }
        emit(g, "    _0.has = bhop_task_scope_first_error(%s, &_0.value);\n    return _0;\n", self_rt);
    } else if (IS("after")) {
        emit(g, "    bhop_op_init((bhop_op *)&_0, 4, 0, (int64_t)_1);\n    return _0;\n");
    } else if (dot && !strncmp(name, "Err.", 4)) {
        /* The members of `Error` (spec 9.5, std/prelude's error.bhop). */
        const char *e = lower_param_by_ref(c, in->fn, 0) ? "_1" : "&_1";
        TypeId r0 = type_fn_ret(c, decl_get(c, in->fn)->type);
        if (IS("Err.downcast")) {
            TypeId ot = type_subst(c, r0, in->fn, in->targs, in->ntargs);
            if (type_opt_niche(c, type_underlying(c, ot)))
                emit(g, "    _0 = bhop_error_downcast(%s, UINT64_C(%" PRIu64 "));\n    return _0;\n", e,
                     cn_error_tid(c, t));
            else
                emit(g, "    _0.value = bhop_error_downcast(%s, UINT64_C(%" PRIu64 "));\n"
                        "    _0.has = _0.value != 0;\n    return _0;\n", e, cn_error_tid(c, t));
        } else if (IS("Err.context")) {
            emit(g, "    _0 = bhop_error_context(%s, _2);\n    return _0;\n", e);
        } else if (IS("Err.cause")) {
            emit(g, "    __builtin_memset(&_0, 0, sizeof _0);\n    _0.has = bhop_error_cause(%s, &_0.value);\n"
                    "    return _0;\n", e);
        } else {
            unsupported(g, name);
        }
    } else if (IS("allocations")) {
        /* std/testing (std.md 11). */
        emit(g, "    _0 = bhop_allocations();\n    return _0;\n");
    } else if (IS("error_downcast_ptr")) {
        /* std/prelude's Err.downcast (9.5): the original's address. */
        const char *e = lower_param_by_ref(c, in->fn, 0) ? "_1" : "&_1";
        TypeId ot = type_subst(c, type_fn_ret(c, decl_get(c, in->fn)->type), in->fn, in->targs, in->ntargs);
        if (type_opt_niche(c, type_underlying(c, ot)))
            emit(g, "    _0 = bhop_error_downcast(%s, UINT64_C(%" PRIu64 "));\n    return _0;\n", e, cn_error_tid(c, t));
        else
            emit(g, "    _0.value = bhop_error_downcast(%s, UINT64_C(%" PRIu64 "));\n"
                    "    _0.has = _0.value != 0;\n    return _0;\n", e, cn_error_tid(c, t));
    } else if (IS("error_trace_id")) {
        emit(g, "    _0 = (%s)->trace;\n    return _0;\n", lower_param_by_ref(c, in->fn, 0) ? "_1" : "&_1");
    } else if (IS("error_trace_step")) {
        emit(g, "    __builtin_memset(&_0, 0, sizeof _0);\n"
                "    _0.e0 = bhop_error_trace_step(_1, &_0.e2, &_0.e3, &_0.e4, &_0.e1);\n    return _0;\n");
    } else if (IS("stream_read") || IS("stream_write")) {
        /* std/io's standard streams (DESIGN.md 7.14). */
        emit(g, "    _0 = bhop_%s(_1, _2.ptr, _2.len);\n    return _0;\n", name);
    } else if (IS("stream_flush")) {
        emit(g, "    _0 = bhop_stream_flush(_1);\n    return _0;\n");
    } else if (IS("slice_swap")) {
        /* std/sort's swap of two elements, moved bitwise (DESIGN.md
         * 7.14). */
        if (!is_void(g, t)) {
            emit(g, "    {\n        ");
            emit_ctype(g, t);
            emit(g, " bhop_t = _1.ptr[_2];\n        _1.ptr[_2] = _1.ptr[_3];\n        _1.ptr[_3] = bhop_t;\n    }\n");
        }
        emit(g, "    return;\n");
    } else if (IS("unique_id")) {
        emit(g, "    _0 = bhop_unique_id();\n    return _0;\n");
    } else if (IS("wall_ns")) {
        /* std/time's wall clock (DESIGN.md 7.7). */
        emit(g, "    _0 = bhop_wall_ns();\n    return _0;\n");
    } else if (IS("parse_decimal")) {
        /* The prelude's parse_float (DESIGN.md 5.6). */
        emit(g, "    _0 = bhop_parse_decimal(_1.ptr, _1.len, _2);\n    return _0;\n");
    } else if (IS("os_error_kind")) {
        emit(g, "    _0 = (uint8_t)bhop_io_kind(_1);\n    return _0;\n");
    } else if (IS("os_message")) {
        emit(g, "    _0 = bhop_os_message(_1);\n    return _0;\n");
    } else if (IS("stdout_flush")) {
        emit(g, "    bhop_io_flush();\n    return;\n");
    } else if (IS("has")) {
        emit(g, "    extern uint64_t bhop_cpu_has_feature(uint64_t);\n"
                "    _0 = bhop_cpu_has_feature((uint64_t)_1) != 0;\n    return _0;\n");
    } else if (IS("has_sha256") || IS("has_sha512") || IS("has_x86_sha")) {
        emit(g, "    _0 = 0;\n    return _0;\n");
    } else if (IS("sha256h") || IS("sha256h2") || IS("sha256su0") || IS("sha256su1") ||
               IS("sha512h") || IS("sha512h2") || IS("sha512su0") || IS("sha512su1") ||
               IS("ext_u64x2") ||
               IS("x86_sha256rnds2") || IS("x86_sha256msg1") ||
               IS("x86_sha256msg2") || IS("x86_palignr4")) {
        emit(g, "    __builtin_memset(&_0, 0, sizeof _0);\n    return _0;\n");
    } else if (emit_math(g, st, name, repr(g, t))) {
    } else {
        unsupported(g, name);
    }
#undef IS
}
