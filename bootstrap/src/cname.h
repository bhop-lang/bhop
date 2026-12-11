/* Stable names of declarations, types and instances (DESIGN.md 9.8).
 *
 * The C that cgen.c writes names its types, functions, globals and glue
 * after these hashes, never after a DeclId, TypeId or InstId of the run,
 * so that the C of one declaration is the same whichever other
 * declarations the program has, and the build cache can keep it
 * (DESIGN.md 9.8). A declaration's identity is its module's name and its
 * key in the module; a type's hash is its structure with declarations by
 * identity. The hashes are memoized on the context (Compiler.cname). */
#ifndef BHOPC_CNAME_H
#define BHOPC_CNAME_H

#include "hash.h"
#include "program.h"

/* How a constructed type's fields are read: a and n are a type, a
 * declaration or a raw number; the list holds types, except the modes
 * of a FN. */
enum { CNF_RAW, CNF_TYPE, CNF_DECL };
int type_a_mode(uint8_t kind);
int type_n_mode(uint8_t kind, uint8_t flags);
bool type_list_is_type(uint8_t kind, uint32_t i);

/* A declaration's key in its module: its name, `T.m` for a method, `T#m`
 * for a method derive.c generated, `(x)` for the hidden whole of a tuple
 * `let` whose first name is x; NULL for one with none. */
const char *cn_decl_key(Compiler *c, DeclId d);
/* The identity of a declaration: (module name, key), or for an
 * instantiation of a generic type its generic's and its arguments'. A
 * declaration from a C header is (header, name). */
Hash cn_decl(Compiler *c, DeclId d);
/* A type's structure, with declarations by identity. */
Hash cn_type(Compiler *c, TypeId t);
/* The identity of type t in an `Error` (runtime bhop_error_new): its
 * hash, past the runtime's reserved 0 (unknown) and 1 (a context). */
static inline uint64_t cn_error_tid(Compiler *c, TypeId t)
{
    uint64_t v = cn_type(c, t).lo;
    return v < 2 ? v + 2 : v;
}
/* An instance of function fn with these type arguments. */
Hash cn_inst(Compiler *c, DeclId fn, const TypeId *targs, uint32_t n);

/* The units of code generation (cgen.h), which own the code of
 * declarations and instances: a declaration's unit is the build log's
 * (the type's for a method derive.c made); an instance of a generic
 * function is a unit of its own, also one of a method derive.c made for a
 * generic type, and so is an instantiation of a generic type with its
 * definition and glue. */
Hash cn_unit_decl(Compiler *c, DeclId d);
Hash cn_unit_inst(Compiler *c, DeclId fn, const TypeId *targs, uint32_t n);
/* The unit owning a nominal type's code (struct, enum, union, payload);
 * zero for any other type, whose code every user copies. */
Hash cn_unit_type(Compiler *c, TypeId t);

/* 16 hex digits of h, the part of it that C names use. */
void cn_hex(Hash h, char out[17]);

/* ---- Symbols (test-contract 1, "Debugging and profiling"; DESIGN.md 6.1) ---- */

/* Module m's name in symbols: its import path, the root's name
 * (Compiler.root_sym) for the root, `std/builtin` for the predeclared
 * declarations. A byte of a path that symbols use as punctuation (`.`,
 * `[`, `]`, `,`, `#`, `%`, space, a quote, a backslash, control bytes)
 * is written `%XX`, so that a module's name never reads as part of
 * another's symbol. */
const char *cn_module_sym(Compiler *c, ModuleId m);
/* Type t as symbols spell it: as BunnyHopper writes it, with each declared
 * type after its module (`main.Point`, `std/prelude.List[i32]`); the
 * predeclared types bare. Sets *ambiguous when the spelling may stand
 * for more than one type (a constant expression, a name cut short). */
const char *cn_type_sym(Compiler *c, TypeId t, bool *ambiguous);
/* A BunnyHopper name as part of a C identifier: its ASCII letters, digits
 * and `_`, the rest as `_`, at most `max` bytes. Appended to buf. */
void cn_ident_part(const char *name, size_t max, char *buf, size_t cap);

#endif
