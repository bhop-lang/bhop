/* What incr.c and incr_unit.c share: the state of a run's cache and log
 * (DESIGN.md 9). */
#ifndef BHOPC_INCR_INTERNAL_H
#define BHOPC_INCR_INTERNAL_H

#include "incr.h"
#include "lexer.h"

/* Bumped whenever the format of an entry changes, so that entries of an
 * older layout are never read as the newer one. */
#define CACHE_FORMAT 26

/* A set of 128-bit hashes, open addressing; zero is the empty slot. */
typedef struct HashSet {
    Hash *slots;
    uint32_t cap, len;
} HashSet;

/* ---- Units of the declaration cache (incr_unit.c, incr_code.c) -------------------- */

/* How many records one key keeps, the newest first. */
#define UNIT_VARIANTS 8

/* Declaration classes. */
enum {
    DC_USER,                    /* has an identity; a dependency */
    DC_PRELUDE,                 /* predeclared: in the environment, no dependency */
    DC_NOID,                    /* no identity: a unit that reads it is not cached */
};

typedef struct Seed {
    DeclId fn;
    const TypeId *args;
    uint32_t n;
    uint32_t file;
    NodeId at;
} Seed;

typedef struct TInst {
    DeclId g;
    const TypeId *args;
    uint32_t n;
} TInst;

typedef struct RDiag {
    uint8_t sev, phase;         /* phase 1: found by lowering */
    const char *slug, *message;
    DeclId member;
    uint32_t rel, line, col;
    uint32_t len;               /* of its range (Diagnostic.end), or 0 */
} RDiag;

typedef struct Unit {
    const char *module, *name;
    Vec(DeclId) members;
    Hash key;
    bool fresh;                 /* checked in this run */
    /* Of a module loaded from its stub (incr_ghost.c): never checked or
     * lowered in this run; its key is its module summary's. */
    bool ghost;
    bool uncacheable;           /* its result is not stored */
    bool replayed;
    /* The record replayed (a cached unit). */
    bool r_lowered, r_errors;
    uint8_t *entry;             /* the cache entry, from malloc */
    size_t vpos, vlen;          /* the variant's bytes in it */
    Vec(RDiag) rdiags;
    Vec(Seed) rseeds;
    Vec(TInst) rtinsts;
    Vec(DeclId) rfailed;
    Vec(KernelEdge) rkedges;
    /* What a check in this run records. */
    Vec(DeclId) touched;
    Vec(Sym) universe;          /* predeclared names resolved */
    Vec(Seed) seeds;
    Vec(TInst) tinsts;
    Vec(DeclId) failed;
    Vec(KernelEdge) kedges;     /* of the kernel call graph (12.2) */
    /* A build: the code record of a cached unit (incr_code.c), its
     * payload within the entry (from malloc). */
    uint8_t *code_entry;
    size_t code_pos, code_len;
    /* The names of every module its members' files see (incr_unit.c). */
    Hash fullview;
    /* A build: the KIR kept of a cached unit with no code record
     * (incr_kir.c), its payload within the entry (from malloc). */
    uint8_t *kir_entry;
    size_t kir_pos, kir_len;
    /* Lowered in a run whose program has errors, reporting nothing. */
    bool quiet;
} Unit;

/* Hash -> value, open addressing on the hash. */
typedef struct HMap {
    Hash *keys;
    uint32_t *vals;
    uint32_t cap, len;
} HMap;

#define HMAP_AMBIGUOUS UINT32_MAX

typedef struct UnitState {
    uint32_t ndecl;             /* declarations when planned */
    uint8_t *dclass;            /* by DeclId: DC_* */
    const char **dkey;          /* by DeclId: its key in its module, or NULL */
    const char **dmod;          /* by DeclId: its module's name */
    Hash *idh;                  /* by DeclId: hash of (module, key) */
    Hash *shallow, *deep;       /* by DeclId: check interfaces */
    /* by DeclId: the check interfaces another module reads (spec 10.3):
     * a type's summary in place of its private fields, its `pub` methods,
     * and whether it has a `drop`. */
    Hash *shallow_ext, *deep_ext;
    /* by DeclId: the deep interface its own unit's key covers. */
    Hash *deep_self;
    uint32_t *unit_of;          /* by DeclId: unit index + 1, or 0 */
    uint32_t *tstamp;           /* by DeclId: the unit that last touched it */
    HMap ids;                   /* idh -> DeclId */
    Unit *units;
    uint32_t nunits;
    /* Type hashes (type_ci), by TypeId. */
    Hash *th;
    uint8_t *th_ok;
    uint32_t th_cap;
    /* Edge collection for the deep interfaces. */
    uint32_t *type_stamp;       /* by TypeId */
    uint32_t type_stamp_cap;
    uint32_t *dstamp;           /* by DeclId */
    Vec(uint32_t) efrom, eto;
    Vec(uint32_t) drop_edges;   /* edges to a `drop`, left out of deep_ext */
    bool ext;                   /* hashing shallow_ext: no edges */
    /* While a body is checked. */
    uint32_t kedges0, cunimpl0;
    /* The first diagnostic (by seq) that lowering reported, or UINT32_MAX. */
    uint32_t lower_seq;
    bool lowering_ran;
    /* Files by path, for KIR kept (incr_kir.c). */
    HMap file_by_path;
    bool files_indexed;
    /* The fullview of the unit whose record is being found. */
    Hash cur_view;
    /* Modules not checked in this run (incr_ghost.c): by DeclId, whether
     * its module was loaded from its stubs; the declarations and units of
     * modules not loaded at all. */
    uint8_t *dstub;
    HMap gids;                  /* idh -> index in gdecls + 1 */
    struct GDecl *gdecls;
    uint32_t ngdecls, gdecl_cap;
    struct GUnit *gunits;
    uint32_t ngunits, gunit_cap;
    /* The dependencies of each loaded module on others (incr_ghost.c),
     * once computed: by ModuleId. */
    bool mdeps_done;
    Buf *mdeps;
    uint32_t *mndeps;
    Hash *msig;
    uint8_t *mok;
    /* Units whose record this run stored, by unit index. */
    uint8_t *stored;
} UnitState;

/* ---- Modules a run does not check (incr_ghost.c; DESIGN.md 9.7) ------------------- */

/* A declaration of a module that is not loaded: its interfaces. */
typedef struct GDecl {
    Hash deep, deep_ext;
    uint32_t unit;              /* index in gunits + 1, or 0 */
    uint32_t mod;               /* index in Incr.gm */
} GDecl;

typedef struct GUnit {
    const char *name;
    Hash key;
    uint32_t mod;
} GUnit;

/* Module states of a run. */
enum {
    GM_NEW,                     /* not looked at yet */
    GM_DIRTY,                   /* no summary for its files: loaded from source */
    GM_CAND,                    /* has a summary: a candidate for not checking */
    GM_MISSING,                 /* no such module directory, or no files */
};

/* How a module is loaded in an attempt (incr.h). */
#define GL_NONE INCR_LOAD_NONE
#define GL_FULL INCR_LOAD_FULL
#define GL_STUB INCR_LOAD_STUB

typedef struct GMod {
    char *name;                 /* the log's module name */
    char *dir;
    char **files;               /* its files, in path order */
    Hash *fhash;                /* their bytes' hashes */
    uint32_t nfiles;
    Hash mk;                    /* the key of its summaries */
    uint8_t state;              /* GM_* */
    bool promoted;              /* loaded from source in later attempts */
    bool stub_extra;            /* loaded at least from its stub in later attempts */
    uint8_t *entry;             /* its summary entry (from malloc), or NULL */
    size_t elen;
    bool expanded;              /* the modules its summary imports are found */
    /* Per attempt. */
    bool decided;               /* its load mode is decided: loaded */
    uint8_t loaded;             /* GL_* */
    bool valid;                 /* a variant is selected: vpos, vlen, sig */
    bool bad;                   /* no variant holds */
    bool wait;                  /* none holds, for want of another's summary */
    size_t vpos, vlen;
    Hash sig;
    uint8_t mark;               /* the depth-first search of incr_ghost_select */
} GMod;

/* Whether module g is left unchecked in this attempt, which leaves
 * modules unchecked (Incr.ghosts): loaded from its stubs or not at all,
 * with its summary standing in for it. */
static inline bool gm_ghost(const GMod *g)
{
    return g->state == GM_CAND && !g->promoted && (!g->decided || g->loaded != GL_FULL);
}

void *incr_xcalloc(size_t n, size_t size);
/* The identity hash of declaration (module, key). */
Hash incr_id_hash(const char *m, size_t ml, const char *k, size_t kl);
/* A loaded declaration by its identity, or 0. */
DeclId incr_find_decl(UnitState *s, const char *m, uint32_t ml, const char *k, uint32_t kl);

/* Types in records: a table of entries, each referring to declarations
 * by identity and to earlier entries (incr_unit.c). */
typedef struct Enc {
    Compiler *c;
    UnitState *s;
    Buf b;                      /* the entries */
    uint32_t n;
    U32Map memo;                /* TypeId -> reference */
    bool bad;
} Enc;

typedef struct Dec {
    Compiler *c;
    UnitState *s;
    TypeId *tab;
    uint32_t n;
    bool bad;
} Dec;

/* A reference to a type: a leaf's own id, or TY_FIRST_CONSTRUCTED plus
 * the index of its entry. */
uint32_t incr_enc_type(Enc *e, TypeId t);
/* A declaration by its identity (a generic type's instance by its
 * generic and arguments), and back; 0 is none. */
void incr_enc_decl(Enc *e, Buf *out, DeclId d);
DeclId incr_dec_decl(Dec *d, Rd *r);
/* KIR kept (incr_kir.c): the key of unit's, whether a unit can keep
 * it, and its bodies decoded into kp. */
Hash incr_kir_key(Hash unit_key);
bool incr_kir_unit(Compiler *c, const Unit *u);
bool incr_kir_decode(Compiler *c, struct KirProgram *kp, const uint8_t *p, size_t len);
/* Reads a table written by incr_enc_type (its count, then its entries). */
bool incr_dec_types(Dec *d, Rd *r);
TypeId incr_dec_ref(Dec *d, uint32_t r);
void incr_hmap_put(HMap *m, Hash k, uint32_t v);
/* The value, 0 if absent, HMAP_AMBIGUOUS for a key put with two values. */
uint32_t incr_hmap_get(const HMap *m, Hash k);
void incr_hmap_free(HMap *m);

struct Incr {
    IncrOptions o;
    bool has_cache;
    Cache cache;
    BuildLog log;
    /* The keys of the environment of a run (9.2): of this command, and of
     * `check` with the same options, which a successful build also
     * answers. */
    Hash key, key_check;
    Hash self;                  /* the compiler's executable */
    /* The world (9.4): every file read and directory listed, in order. */
    Buf world;
    bool world_ok;              /* false: something read is not in it */
    /* The token memo's key, as files are parsed. */
    Hasher tokens;
    bool tokens_ok;
    /* The tokens of each file, by SourceFile id (in the arena). */
    TokenList *toks;
    uint32_t ntoks;
    /* What the run printed, for the memos. */
    Buf diag_text;
    bool memo_hit;              /* the result came from a memo: store nothing */
    HashSet logged;             /* the units logged, at most once each */
    /* The cache of declaration checks (incr_unit.c), once planned. */
    struct UnitState *us;
    /* Modules (incr_ghost.c): found before any file is parsed, kept
     * across the attempts of a run. */
    bool ghosts;                /* modules may go unchecked in this run */
    GMod *gm;
    uint32_t ngm, gm_cap;
    HMap gm_by_name;            /* hash of the name -> index + 1 */
    Hash prelude_files;         /* std/prelude's files */
    bool is_program;
    Buf world0;                 /* the world entries of the search */
    bool world0_set;            /* world0 is taken: later searches add to it */
    uint32_t attempt;
    bool restart;               /* the attempt ends: run again */
    bool restart_full;          /* ... with every module loaded from source */
    bool ghost_seeded;          /* instances were checked for unchecked modules */
    bool world_ok0;
    char *std_dir, *root_dir;
    bool need_text;             /* write every translation unit's text */
    bool kir_off;               /* KIR kept is not used (incr_kir.c) */
    /* Instances and generic types an attempt's code needed with no record
     * and did not check (incr_demanded): seeds for the next attempts, in
     * the form of put_seed's, each once (dseen: by unit id). */
    Buf dseeds;
    uint32_t ndseeds;
    HashSet dseen;
};

/* incr_ghost.c, for incr_unit.c and incr_code.c. */
GMod *incr_gm_find(struct Incr *in, const char *name);
/* incr_plan: by DeclId, which declarations are of modules loaded from
 * stubs; false when no module is left unchecked. */
bool incr_ghost_begin(Compiler *c, UnitState *s);
/* Selects a summary variant of each unchecked module whose dependencies
 * hold, given the interfaces of the loaded modules; for one loaded from
 * stubs, one whose interfaces are those computed. False when one has
 * none (bad). */
bool incr_ghost_choose(Compiler *c, UnitState *s);
/* Logs the interfaces of the modules incr_iface_deferred left out. */
void incr_log_ifaces(Compiler *c, UnitState *s);
/* Ends the attempt, loading the modules whose summaries do not hold
 * from their source in the next. */
void incr_ghost_promote_bad(Compiler *c);
/* The keys of the units of modules loaded from stubs. False when one is
 * missing (the attempt then ends). */
bool incr_ghost_units(Compiler *c, UnitState *s);
/* After incr_plan decides which units it checks: the instances the
 * unchecked modules use that must be checked again. */
void incr_ghost_seeds(Compiler *c, UnitState *s);
/* incr_code.c: the unit `owner`, described by desc (a "cudesc"), has no
 * record, so the next attempt checks it as a seed and loads what it needs
 * (9.11). False when desc cannot be read. */
bool incr_demanded(Compiler *c, Hash owner, const uint8_t *desc, size_t len, bool fn);
/* incr_units_finish: stores the summaries and stubs of the modules
 * checked without diagnostics. */
void incr_ghost_store(Compiler *c, UnitState *s, const uint32_t *dg, const uint32_t *dstart);
/* The dependencies of module m on other modules (computed once): false
 * when they cannot be named in another run. */
bool incr_module_deps(Compiler *c, ModuleId m, Hash *sig);
/* The key of the unit of declaration (module, key), loaded or not. */
bool incr_unit_key_of(Compiler *c, const char *m, uint32_t ml, const char *k, uint32_t kl, Hash *key);
/* The key of the record of a module's code (incr_code.c). */
Hash incr_cdecl_key(const GMod *g, Hash sig, Hash env);
/* Ends the attempt: module `name` is loaded from source in the next. */
void incr_promote(Compiler *c, const char *name);
/* Frees what incr_ghost.c keeps across attempts. */
void incr_ghost_free(struct Incr *in);
/* incr_unit.c: the record of a unit of a module loaded from stubs, found
 * when needed. */
bool incr_ghost_record(Compiler *c, Unit *u);
/* incr_code.c: the declarations type t names (see there). */
typedef Vec(DeclId) DeclList;
void incr_type_decls(Compiler *c, TypeId t, U32Map *seen, DeclList *out, int depth);

bool incr_hs_add(HashSet *s, Hash h);
void incr_hash_cstr(Hasher *h, const char *s);
/* Logs an event once per run: a unit named by its event, module, decl,
 * file and args. */
void incr_log_unit(Compiler *c, const char *event, const char *module, const char *decl,
                   const char *file, const char *const *args, uint32_t nargs, bool with_args);
/* The name a declaration is logged under (7.2): `T.m` for a method, the
 * type's name for one the compiler generated for a type (derive.c); its
 * module through *module. NULL for a declaration with no name of its own. */
const char *incr_decl_log_name(Compiler *c, DeclId d, ModuleId *module, DeclId *named);

/* The dependencies of unit ui, encoded as a record holds them (module,
 * key, deep interface), appended to deps and counted in *ndeps: those it
 * read when checked in this run, or its record's. False when they cannot
 * be named in another run. */
bool incr_unit_deps(Compiler *c, uint32_t ui, Buf *deps, uint32_t *ndeps);
/* The interface of d that a unit of `module` depends on: deep, or
 * deep_ext from another module. */
Hash incr_dep_hash(UnitState *s, DeclId d, const char *module);
/* Entries of variants: each variant starts with its signature (16 bytes)
 * and its dependencies. The first variant of entry (kind, key) whose
 * dependencies hold: the entry (from malloc) and the rest of the variant
 * at *pos, *len; NULL if none. */
uint8_t *incr_find_variant(Compiler *c, const char *kind, Hash key, const char *module, size_t *pos, size_t *len);
/* Stores variant rec as the newest of entry (kind, key), keeping older
 * ones with other signatures (at most UNIT_VARIANTS). */
void incr_store_variant(Compiler *c, const char *kind, Hash key, const Buf *rec);

/* incr_code.c: finds the code record of a unit with code whose check
 * record holds; false when it has none. */
bool incr_code_find(Compiler *c, Unit *u);
/* incr.c: logs `codegen` of declaration d, an instance with targs. */
void incr_log_codegen(Compiler *c, DeclId d, const TypeId *targs, uint32_t ntargs);

/* incr_unit.c: stores the records of the declarations checked in this run
 * (when `store`) and frees the state. */
void incr_units_finish(Compiler *c, bool store);

#endif
