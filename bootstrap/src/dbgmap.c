/* .bhop columns in the line table (dbgmap.h; bootstrap/DESIGN.md 6.1). */
#define _POSIX_C_SOURCE 200809L
#include "dbgmap.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* Read one complete line, including its newline if present. A zero length
 * ends iteration. Allocation and read errors also clear the caller's ok. */
static size_t read_line(FILE *in, char **buf, size_t *cap, bool *ok)
{
#ifndef _WIN32
    ssize_t n = getline(buf, cap, in);
    if (n < 0) {
        if (ferror(in))
            *ok = false;
        return 0;
    }
    return (size_t)n;
#else
    size_t n = 0;
    int ch;
    while ((ch = getc(in)) != EOF) {
        if (*cap - n < 2) {
            if (*cap > SIZE_MAX / 2) {
                *ok = false;
                return 0;
            }
            size_t next = *cap ? *cap * 2 : 256;
            char *grown = realloc(*buf, next);
            if (!grown) {
                *ok = false;
                return 0;
            }
            *buf = grown;
            *cap = next;
        }
        (*buf)[n++] = (char)ch;
        if (ch == '\n')
            break;
    }
    if (ferror(in)) {
        *ok = false;
        return 0;
    }
    if (n)
        (*buf)[n] = 0;
    return n;
#endif
}

/* ---- The map ---------------------------------------------------------------- */

static bool dm_grow(void **p, uint32_t *cap, uint32_t need, size_t size)
{
    if (need <= *cap)
        return true;
    uint32_t nc = *cap ? *cap : 1024;
    while (nc < need) {
        if (nc > UINT32_MAX / 2)
            return false;
        nc *= 2;
    }
    void *q = realloc(*p, (size_t)nc * size);
    if (!q)
        return false;
    *p = q;
    *cap = nc;
    return true;
}

/* Adds the next C line, at .bhop line kline. */
static bool dm_line(DbgMap *m, uint32_t kline)
{
    uint32_t cap = m->cap;
    if (m->n + 2 > m->cap) {
        if (!dm_grow((void **)&m->kline, &cap, m->n + 2, sizeof *m->kline))
            return false;
        uint32_t cap2 = m->cap;
        if (!dm_grow((void **)&m->segat, &cap2, m->n + 2, sizeof *m->segat))
            return false;
        m->cap = cap < cap2 ? cap : cap2;
    }
    m->kline[m->n] = kline;
    m->segat[m->n] = m->nseg;
    m->n++;
    m->segat[m->n] = m->nseg;
    return true;
}

/* Adds a segment to the last C line: from C column ccol on, .bhop column
 * kcol. */
static bool dm_seg(DbgMap *m, uint32_t ccol, uint32_t kcol)
{
    uint32_t at = m->segat[m->n - 1];
    if (m->nseg > at) {
        DmSeg *last = &m->seg[m->nseg - 1];
        if (last->ccol == ccol) {
            last->kcol = kcol;
            return true;
        }
        if (last->kcol == kcol)
            return true;
    } else if (!kcol) {
        return true;
    }
    if (!dm_grow((void **)&m->seg, &m->segcap, m->nseg + 1, sizeof *m->seg))
        return false;
    m->seg[m->nseg++] = (DmSeg){ ccol, kcol };
    m->segat[m->n] = m->nseg;
    return true;
}

/* ---- The symbols ------------------------------------------------------------- */

static bool sym_char(unsigned char ch)
{
    return isalnum(ch) || ch == '_' || ch == '.' || ch == '$';
}

static uint32_t sym_hash(const char *s, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++)
        h = (h ^ (unsigned char)s[i]) * 16777619u;
    return h;
}

/* The symbol of C identifier s[0..n), or NULL. */
static const char *syms_get(const DmSyms *t, const char *s, size_t n)
{
    if (!t->n)
        return NULL;
    uint32_t mask = t->nslot - 1;
    for (uint32_t i = sym_hash(s, n) & mask;; i = (i + 1) & mask) {
        uint32_t o = t->slot[i];
        if (!o)
            return NULL;
        const char *k = t->pool + o;
        /* strncmp stops at the stored key's NUL, so a shorter key is
         * never read past; an identifier holds no NUL. */
        if (!strncmp(k, s, n) && !k[n])
            return k + n + 1;
    }
}

static bool syms_put(DmSyms *t, const char *cn, size_t cl, const char *sym, size_t sl)
{
    if (syms_get(t, cn, cl))
        return true;
    if ((t->n + 1) * 2 > t->nslot) {
        if (t->nslot > UINT32_MAX / 4)
            return false;
        uint32_t ns = t->nslot ? t->nslot * 2 : 256;
        uint32_t *slot = calloc(ns, sizeof *slot);
        if (!slot)
            return false;
        for (uint32_t i = 0; i < t->nslot; i++) {
            uint32_t o = t->slot[i];
            if (!o)
                continue;
            uint32_t j = sym_hash(t->pool + o, strlen(t->pool + o)) & (ns - 1);
            while (slot[j])
                j = (j + 1) & (ns - 1);
            slot[j] = o;
        }
        free(t->slot);
        t->slot = slot;
        t->nslot = ns;
    }
    size_t at = t->npool ? t->npool : 1, need = at + cl + sl + 2;
    if (need > UINT32_MAX)
        return false;
    if (need > t->poolcap) {
        size_t nc = t->poolcap ? t->poolcap : 4096;
        while (nc < need)
            nc *= 2;
        char *p = realloc(t->pool, nc);
        if (!p)
            return false;
        t->pool = p;
        t->poolcap = nc;
    }
    memcpy(t->pool + at, cn, cl);
    t->pool[at + cl] = 0;
    memcpy(t->pool + at + cl + 1, sym, sl);
    t->pool[at + cl + 1 + sl] = 0;
    t->npool = need;
    uint32_t mask = t->nslot - 1, i = sym_hash(cn, cl) & mask;
    while (t->slot[i])
        i = (i + 1) & mask;
    t->slot[i] = (uint32_t)at;
    t->n++;
    return true;
}

/* A symbol mark's text, s[0..n) between DM_MARK and DM_MARK_END: `=`,
 * the C identifier, a space and the quoted symbol. */
static bool parse_sym(const char *s, size_t n, const char **cn, size_t *cl, const char **sym, size_t *sl)
{
    if (n < 5 || s[0] != '=')
        return false;
    const char *sp = memchr(s, ' ', n);
    if (!sp || sp == s + 1 || (size_t)(sp - s) + 3 > n || sp[1] != '"' || s[n - 1] != '"')
        return false;
    *cn = s + 1;
    *cl = (size_t)(sp - s) - 1;
    *sym = sp + 2;
    *sl = (size_t)(s + n - 1 - *sym);
    return true;
}

bool dm_collect_symbols(DbgMap *m, FILE *in, FILE *copy)
{
    char *line = NULL;
    size_t cap = 0;
    size_t len;
    bool ok = true;
    while (ok && (len = read_line(in, &line, &cap, &ok)) > 0) {
        const char *p = line, *end = line + len;
        while ((p = memchr(p, DM_MARK, (size_t)(end - p)))) {
            p++;
            const char *mark_end = memchr(p, DM_MARK_END, (size_t)(end - p));
            if (!mark_end)
                break;
            const char *cn, *sym;
            size_t cl, sl;
            if (parse_sym(p, (size_t)(mark_end - p), &cn, &cl, &sym, &sl)) {
                ok = syms_put(&m->syms, cn, cl, sym, sl);
                if (ok && copy) {
                    size_t n = (size_t)(mark_end - p) + 2;
                    ok = fwrite(p - 1, 1, n, copy) == n && fputc('\n', copy) != EOF;
                }
                if (!ok)
                    break;
            }
            p = mark_end + 1;
        }
    }
    free(line);
    return ok && !ferror(in);
}

bool dm_write_symbol_renames(const DbgMap *m, FILE *in, FILE *out)
{
    char *name = NULL, *previous = NULL;
    size_t cap = 0;
    size_t len;
    bool ok = true;
    while ((len = read_line(in, &name, &cap, &ok)) > 0) {
        if (name[len - 1] == '\n')
            name[--len] = 0;
        size_t base = strcspn(name, ".");
        const char *sym = syms_get(&m->syms, name, base);
        if (!sym || (previous && !strcmp(previous, name)))
            continue;
        free(previous);
        previous = malloc(len + 1);
        if (previous)
            memcpy(previous, name, len + 1);
        /* The response file preserves '#' in names like Vec#drop. */
        if (!previous || fprintf(out, "\"--redefine-sym=%s=%s%s\"\n", name, sym, name + base) < 0) {
            ok = false;
            break;
        }
    }
    free(previous);
    free(name);
    return ok && !ferror(in);
}

/* An asm label for symbol sym[0..n): BHOP_SYMQ when the assembler takes it
 * only quoted. */
static void put_label(FILE *out, const char *sym, size_t n)
{
    bool plain = n && !isdigit((unsigned char)sym[0]);
    for (size_t i = 0; i < n && plain; i++)
        plain = sym_char((unsigned char)sym[i]);
    fprintf(out, " %s(\"%.*s\")", plain ? "BHOP_SYM" : "BHOP_SYMQ", (int)n, sym);
}

void dm_free(DbgMap *m)
{
    free(m->syms.pool);
    free(m->syms.slot);
    free(m->kline);
    free(m->segat);
    free(m->seg);
    memset(m, 0, sizeof *m);
}

/* The index of ID id's C line in m, or UINT32_MAX when m has no .bhop line
 * for it. */
static uint32_t dm_find(const DbgMap *m, uint64_t id)
{
    if (id < DM_BASE || id - DM_BASE < m->first || id - DM_BASE - m->first >= m->n)
        return UINT32_MAX;
    uint32_t i = (uint32_t)(id - DM_BASE - m->first);
    return m->kline[i] ? i : UINT32_MAX;
}

/* The .bhop column of C column ccol of line i (dm_find); 0 for unknown. */
static uint32_t dm_col(const DbgMap *m, uint32_t i, uint64_t ccol)
{
    uint32_t lo = m->segat[i], hi = m->segat[i + 1];
    if (!ccol || lo == hi || ccol < m->seg[lo].ccol)
        return 0;
    while (hi - lo > 1) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (m->seg[mid].ccol <= ccol)
            lo = mid;
        else
            hi = mid;
    }
    return m->seg[lo].kcol;
}

/* ---- Writing the C ------------------------------------------------------------- */

typedef struct Mark {
    uint32_t col, eline, ecol;
} Mark;

/* Parses the numbers of a mark, s[0..n): a column, then optionally the
 * end's line and column. */
static bool parse_mark(const char *s, size_t n, Mark *k)
{
    uint32_t v[3] = { 0 }, nv = 0;
    size_t i = 0;
    while (i < n) {
        if (s[i] == ' ') {
            i++;
            continue;
        }
        if (!isdigit((unsigned char)s[i]) || nv == 3)
            return false;
        uint64_t x = 0;
        while (i < n && isdigit((unsigned char)s[i])) {
            x = x * 10 + (uint64_t)(s[i++] - '0');
            if (x > UINT32_MAX)
                return false;
        }
        v[nv++] = (uint32_t)x;
    }
    if (nv != 1 && nv != 3)
        return false;
    *k = (Mark){ v[0], v[1], v[2] };
    return true;
}

/* A mark as a comment: the span, in the file of `file` (quoted). */
static void put_comment(FILE *out, const char *file, uint32_t line, const Mark *k)
{
    fputs("/* ", out);
    if (file) {
        size_t n = strlen(file);
        const char *p = file + (n && file[0] == '"'), *e = file + n - (n > 1 && file[n - 1] == '"');
        for (; p < e; p++) {
            fputc(*p, out);
            if (*p == '*' && p + 1 < e && p[1] == '/')
                fputc(' ', out);
        }
        fputc(':', out);
    }
    fprintf(out, "%u:%u", line, k->col);
    if (k->eline)
        fprintf(out, "-%u:%u", k->eline, k->ecol);
    fputs(" */ ", out);
}

bool dm_convert(FILE *in, FILE *out, DmMode mode, DbgMap *m)
{
    char *buf = NULL, *file = NULL;
    size_t cap = 0;
    size_t got;
    bool ok = true, started = false, ids = mode == DM_IDS, names = ids || mode == DM_NAMES;
    uint64_t phys = 0;              /* C lines written */
    uint32_t knext = 0;             /* the .bhop line of the next line read */
    uint32_t klast = 0;             /* of the last line of text */
    uint32_t kcol = 0;
    Mark pend = { 0 };
    bool pending = false;
    if (names)
        memset(m, 0, sizeof *m);
    while (ok && (got = read_line(in, &buf, &cap, &ok)) > 0) {
        size_t len = (size_t)got, body = len - (buf[len - 1] == '\n');
        if (body > 6 && !memcmp(buf, "#line ", 6) && isdigit((unsigned char)buf[6])) {
            char *e;
            unsigned long long n = strtoull(buf + 6, &e, 10);
            size_t rl = (size_t)(buf + body - e);
            const char *q = memchr(e, '"', rl);
            bool newfile = false;
            if (q) {
                size_t fl = (size_t)(buf + body - q);
                if (!file || strlen(file) != fl || memcmp(file, q, fl)) {
                    free(file);
                    file = malloc(fl + 1);
                    if (!file) {
                        ok = false;
                        break;
                    }
                    memcpy(file, q, fl);
                    file[fl] = 0;
                    newfile = true;
                }
            }
            if (newfile || n != klast)
                kcol = 0;
            pending = false;
            phys++;
            if (ids) {
                uint64_t id = DM_BASE + phys + 1;
                if (id > INT32_MAX || n > UINT32_MAX || !n) {
                    ok = false;
                    break;
                }
                fprintf(out, "#line %u", (unsigned)id);
                fwrite(e, 1, rl, out);
                fputc('\n', out);
                if (started)
                    ok = dm_line(m, 0);
                else
                    m->first = (uint32_t)phys + 1;
            } else {
                fwrite(buf, 1, len, out);
            }
            started = true;
            knext = (uint32_t)n;
            continue;
        }
        if (body > 5 && !memcmp(buf, "#col ", 5) && parse_mark(buf + 5, body - 5, &pend)) {
            pending = true;
            continue;
        }
        /* A line of text. */
        uint32_t ccol = 1;
        phys++;
        if (ids && started) {
            ok = dm_line(m, knext);
            if (ok && kcol)
                ok = dm_seg(m, 1, kcol);
        }
        if (pending) {
            pending = false;
            kcol = pend.col;
            if (ids && started && ok)
                ok = dm_seg(m, 1, kcol);
            else if (mode == DM_COMMENTS && started)
                put_comment(out, file, knext, &pend);
        }
        size_t i = 0;
        while (ok && i < body) {
            size_t j = i;
            while (j < body && buf[j] != DM_JOIN && buf[j] != DM_MARK)
                j++;
            fwrite(buf + i, 1, j - i, out);
            ccol += (uint32_t)(j - i);
            i = j;
            if (i == body)
                break;
            if (buf[i] == DM_JOIN) {
                i++;
                if (!ids) {
                    fputc(' ', out);
                    ccol++;
                    continue;
                }
                fputc('\n', out);
                ccol = 1;
                phys++;
                if (started) {
                    ok = dm_line(m, knext);
                    if (ok && kcol)
                        ok = dm_seg(m, 1, kcol);
                }
                continue;
            }
            const char *end = memchr(buf + i, DM_MARK_END, body - i);
            const char *cn, *sym;
            size_t cl, sl;
            if (end && buf[i + 1] == '='
                && parse_sym(buf + i + 1, (size_t)(end - buf) - i - 1, &cn, &cl, &sym, &sl)) {
                /* A symbol: no C text with the map or when stripped, else an asm label. */
                i = (size_t)(end - buf) + 1;
                if (names)
                    ok = syms_put(&m->syms, cn, cl, sym, sl);
                else if (mode != DM_STRIP)
                    put_label(out, sym, sl);
                continue;
            }
            Mark k;
            if (!end || !parse_mark(buf + i + 1, (size_t)(end - buf) - i - 1, &k)) {
                /* Not a mark: written as it is. */
                fputc(buf[i++], out);
                ccol++;
                continue;
            }
            i = (size_t)(end - buf) + 1;
            kcol = k.col;
            if (ids && started)
                ok = dm_seg(m, ccol, kcol);
            else if (mode == DM_COMMENTS && started)
                put_comment(out, file, knext, &k);
        }
        if (len > body)
            fputc('\n', out);
        if (started) {
            klast = knext;
            knext++;
        }
    }
    free(buf);
    free(file);
    if (ferror(in) || ferror(out))
        ok = false;
    if (!ok && names)
        dm_free(m);
    return ok;
}

/* ---- Rewriting the assembly ----------------------------------------------------- */

enum { SEC_OTHER, SEC_INFO, SEC_ABBREV };
enum { K_DECL, K_CALL };
#define ACOL_UNSET UINT32_MAX
#define ACOL_MIXED (UINT32_MAX - 1)

typedef struct Rw {
    const DbgMap *m;
    FILE *out;
    bool gcc, macho;
    int sec;
    bool info_seen;
    /* The DIE being read: its abbreviation's code, and the ID or line of
     * its DW_AT_decl_line and DW_AT_call_line. */
    uint64_t die_code;
    uint64_t die_line[2];
    bool die_has[2];
    /* gcc: per abbreviation code, the .bhop column of its implicit
     * DW_AT_decl_column and DW_AT_call_column (ACOL_UNSET for none seen,
     * ACOL_MIXED when its DIEs differ). */
    uint32_t *acol;
    uint32_t nacol;
    /* .debug_abbrev: the code of the abbreviation being read; the line or
     * column attribute just read (kind * 2 + is column), -1 for none; and
     * whether its form is DW_FORM_implicit_const, whose value is next. */
    uint64_t ab_code;
    int ab_attr;
    bool ab_implicit;
} Rw;

static const char *skip_ws(const char *p, const char *e)
{
    while (p < e && (*p == ' ' || *p == '\t'))
        p++;
    return p;
}

static bool word_is(const char *p, const char *e, const char *w)
{
    size_t n = strlen(w);
    return (size_t)(e - p) >= n && !memcmp(p, w, n)
           && (p + n == e || !(isalnum((unsigned char)p[n]) || p[n] == '_' || p[n] == '.'));
}

/* Parses an unsigned number (decimal or 0x hex) at p; the end in *end. */
static bool parse_num(const char *p, const char *e, uint64_t *v, const char **end)
{
    uint64_t x = 0;
    const char *q = p;
    if (e - q > 2 && q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) {
        q += 2;
        const char *s = q;
        while (q < e && isxdigit((unsigned char)*q)) {
            if (x >> 60)
                return false;
            x = x * 16 + (uint64_t)(isdigit((unsigned char)*q) ? *q - '0' : (tolower((unsigned char)*q) - 'a' + 10));
            q++;
        }
        if (q == s)
            return false;
    } else {
        const char *s = q;
        while (q < e && isdigit((unsigned char)*q)) {
            if (x > UINT64_MAX / 10 - 10)
                return false;
            x = x * 10 + (uint64_t)(*q++ - '0');
        }
        if (q == s)
            return false;
    }
    *v = x;
    *end = q;
    return true;
}

/* Which line or column attribute the text at p names: kind * 2 + is
 * column, or -1. */
static int line_attr(const char *p, const char *e)
{
    if (p < e && *p == '(')
        p++;
    static const char *const names[4] = { "DW_AT_decl_line", "DW_AT_decl_column", "DW_AT_call_line",
                                          "DW_AT_call_column" };
    for (int i = 0; i < 4; i++) {
        size_t n = strlen(names[i]);
        if ((size_t)(e - p) >= n && !memcmp(p, names[i], n)
            && (p + n == e || !(isalnum((unsigned char)p[n]) || p[n] == '_')))
            return i;
    }
    return -1;
}

/* The comment of a line, after its first `#` outside quotes (a renamed
 * symbol may hold one), or NULL. Only Mach-O also uses `;` as a comment;
 * GNU assembly uses it to separate statements. */
static const char *comment_of(const char *p, const char *e, bool macho)
{
    for (const char *q = p; q < e; q++) {
        if (*q == '"') {
            for (q++; q < e && *q != '"'; q++)
                if (*q == '\\' && q + 1 < e)
                    q++;
            if (q == e)
                return NULL;
        } else if (*q == '#' || (macho && *q == ';')) {
            return skip_ws(q + 1, e);
        }
    }
    return NULL;
}

/* This pass maps one data directive per line. GNU `;` starts another
 * statement, not a DWARF attribute comment: use the compiler fallback
 * rather than attach a later statement's comment to the first value. */
static bool gnu_statements(const char *p, const char *e)
{
    for (; p < e; p++) {
        if (*p == '"') {
            for (p++; p < e && *p != '"'; p++)
                if (*p == '\\' && p + 1 < e)
                    p++;
            if (p == e)
                return false;
        } else if (*p == '#') {
            return false;
        } else if (*p == ';') {
            return true;
        }
    }
    return false;
}

/* The .bhop line of a line attribute's value v (an ID, or a line of a file
 * that is not .bhop), or false for an ID m does not know. */
static bool map_line(const Rw *w, uint64_t v, uint64_t *k)
{
    if (v < DM_BASE) {
        *k = v;
        return true;
    }
    uint32_t i = dm_find(w->m, v);
    if (i == UINT32_MAX)
        return false;
    *k = w->m->kline[i];
    return true;
}

/* The .bhop column of column v of the DIE's line of `kind`: 0 when the
 * line is not known to be of the program's .bhop files. */
static uint64_t map_col(const Rw *w, int kind, uint64_t v)
{
    if (!w->die_has[kind] || w->die_line[kind] < DM_BASE)
        return w->die_has[kind] ? v : 0;
    uint32_t i = dm_find(w->m, w->die_line[kind]);
    return i == UINT32_MAX ? 0 : dm_col(w->m, i, v);
}

static bool acol_note(Rw *w, uint64_t code, int kind, uint32_t col)
{
    if (code > (1u << 20))
        return false;
    uint32_t need = (uint32_t)code * 2 + 2;
    if (need > w->nacol) {
        uint32_t *a = realloc(w->acol, need * sizeof *a);
        if (!a)
            return false;
        for (uint32_t i = w->nacol; i < need; i++)
            a[i] = ACOL_UNSET;
        w->acol = a;
        w->nacol = need;
    }
    uint32_t *s = &w->acol[code * 2 + (uint64_t)kind];
    if (*s == ACOL_UNSET)
        *s = col;
    else if (*s != col)
        *s = ACOL_MIXED;
    return true;
}

/* `.loc file line [column] [options]`. */
static bool rw_loc(Rw *w, const char *s, const char *p, const char *e)
{
    const char *q = skip_ws(p + 4, e), *qe;
    uint64_t file, line, col = 0;
    if (!parse_num(q, e, &file, &qe))
        return false;
    q = skip_ws(qe, e);
    if (!parse_num(q, e, &line, &qe))
        return false;
    if (line < DM_BASE) {
        fwrite(s, 1, (size_t)(e - s), w->out);
        fputc('\n', w->out);
        return true;
    }
    uint32_t i = dm_find(w->m, line);
    if (i == UINT32_MAX)
        return false;
    q = skip_ws(qe, e);
    bool has_col = q < e && isdigit((unsigned char)*q);
    if (has_col && !parse_num(q, e, &col, &qe))
        return false;
    const char *rest = has_col ? qe : q;
    if (rest > e)
        return false;
    const char *h = memchr(rest, '#', (size_t)(e - rest));
    const char *re = h ? h : e;
    while (re > rest && (re[-1] == ' ' || re[-1] == '\t'))
        re--;
    fprintf(w->out, "\t.loc %llu %u", (unsigned long long)file, w->m->kline[i]);
    if (has_col)
        fprintf(w->out, " %u", dm_col(w->m, i, col));
    if (re > rest) {
        if (*rest != ' ' && *rest != '\t')
            fputc(' ', w->out);
        fwrite(rest, 1, (size_t)(re - rest), w->out);
    }
    fputc('\n', w->out);
    return true;
}

/* The largest value of a data directive's size, or 0 for a LEB128 one. */
static uint64_t data_limit(const char *p, const char *e)
{
    if (word_is(p, e, ".byte"))
        return 0xff;
    if (word_is(p, e, ".value") || word_is(p, e, ".short") || word_is(p, e, ".2byte") || word_is(p, e, ".half")
        || word_is(p, e, ".hword"))
        return 0xffff;
    if (word_is(p, e, ".long") || word_is(p, e, ".4byte") || word_is(p, e, ".int") || word_is(p, e, ".word"))
        return 0xffffffff;
    if (word_is(p, e, ".quad") || word_is(p, e, ".8byte"))
        return UINT64_MAX;
    return 0;
}

static size_t dir_len(const char *p, const char *e)
{
    const char *q = p;
    while (q < e && *q != ' ' && *q != '\t')
        q++;
    return (size_t)(q - p);
}

/* A line of .debug_info. */
static bool rw_info(Rw *w, const char *s, const char *p, const char *e)
{
    const char *c = comment_of(p, e, w->macho);
    if (!c)
        goto copy;
    if (*p == '#') {
        /* gcc -dA: an attribute whose value is in its abbreviation
         * (DW_FORM_implicit_const), `# DW_AT_decl_line (0x186a4)`. */
        int a = line_attr(c, e);
        if (a < 0)
            goto copy;
        const char *v = memchr(c, '(', (size_t)(e - c));
        uint64_t x;
        const char *ve;
        if (!v || !parse_num(v + 1, e, &x, &ve))
            return false;
        int kind = a >> 1;
        if (!(a & 1)) {
            w->die_line[kind] = x;
            w->die_has[kind] = true;
        } else if (w->gcc && !acol_note(w, w->die_code, kind, (uint32_t)map_col(w, kind, x))) {
            return false;
        }
        goto copy;
    }
    if (*p != '.')
        goto copy;
    bool leb = word_is(p, e, ".uleb128") || word_is(p, e, ".sleb128");
    uint64_t lim = data_limit(p, e);
    if (!leb && !lim)
        goto copy;
    const char *q = skip_ws(p + dir_len(p, e), e), *qe;
    uint64_t v;
    bool num = parse_num(q, e, &v, &qe);
    /* The start of a DIE: gcc `(DIE (0x2d1) DW_TAG_...`, clang
     * `Abbrev [5] 0x2a:0x13 DW_TAG_...`. */
    if (strstr(c, "(DIE (") || !strncmp(c, "Abbrev [", 8)) {
        if (!num)
            return false;
        w->die_code = v;
        w->die_has[0] = w->die_has[1] = false;
        goto copy;
    }
    int a = line_attr(c, e);
    if (a < 0)
        goto copy;
    if (!num || leb)
        return false;
    int kind = a >> 1;
    uint64_t k;
    if (!(a & 1)) {
        if (!map_line(w, v, &k) || k > lim)
            return false;
        w->die_line[kind] = v;
        w->die_has[kind] = true;
    } else {
        k = map_col(w, kind, v);
        if (k > lim)
            k = 0;
    }
    fwrite(s, 1, (size_t)(q - s), w->out);
    fprintf(w->out, "%llu", (unsigned long long)k);
    fwrite(qe, 1, (size_t)(e - qe), w->out);
    fputc('\n', w->out);
    return true;
copy:
    fwrite(s, 1, (size_t)(e - s), w->out);
    fputc('\n', w->out);
    return true;
}

/* A line of .debug_abbrev. */
static bool rw_abbrev(Rw *w, const char *s, const char *p, const char *e)
{
    const char *c = *p == '.' ? comment_of(p, e, w->macho) : NULL;
    bool leb = word_is(p, e, ".uleb128"), sleb = word_is(p, e, ".sleb128");
    if (w->ab_implicit) {
        /* The value of a line or column attribute's implicit_const. */
        int a = w->ab_attr;
        w->ab_implicit = false;
        w->ab_attr = -1;
        const char *q = skip_ws(p + dir_len(p, e), e), *qe;
        uint64_t v, k;
        if (!sleb || !parse_num(q, e, &v, &qe))
            return false;
        if (!(a & 1)) {
            if (!map_line(w, v, &k))
                return false;
        } else {
            uint64_t i = w->ab_code * 2 + (uint64_t)(a >> 1);
            k = w->gcc && w->info_seen && i < w->nacol && w->acol[i] < ACOL_MIXED ? w->acol[i] : 0;
        }
        fwrite(s, 1, (size_t)(q - s), w->out);
        fprintf(w->out, "%llu", (unsigned long long)k);
        fwrite(qe, 1, (size_t)(e - qe), w->out);
        fputc('\n', w->out);
        return true;
    }
    if (c) {
        const char *cc = *c == '(' ? c + 1 : c;
        if (!strncmp(cc, "abbrev code", 11) || !strncmp(cc, "Abbreviation Code", 17)) {
            const char *q = skip_ws(p + dir_len(p, e), e), *qe;
            if (!parse_num(q, e, &w->ab_code, &qe))
                return false;
        } else if (!strncmp(cc, "DW_AT_", 6)) {
            w->ab_attr = line_attr(c, e);
        } else if (!strncmp(cc, "DW_FORM_implicit_const", 22)) {
            if (w->ab_attr >= 0)
                w->ab_implicit = true;
        } else if (!strncmp(cc, "DW_FORM_", 8)) {
            w->ab_attr = -1;
        }
    }
    (void)leb;
    fwrite(s, 1, (size_t)(e - s), w->out);
    fputc('\n', w->out);
    return true;
}

/* `.section name...`: the section's kind. */
static int section_kind(const char *p, const char *e)
{
    const char *q = skip_ws(p, e);
    /* Mach-O names DWARF sections as __DWARF,__debug_info,.... */
    if ((size_t)(e - q) >= 8 && !memcmp(q, "__DWARF,", 8))
        q = skip_ws(q + 8, e);
    const char *n = q;
    while (q < e && *q != ',' && *q != ' ' && *q != '\t')
        q++;
    size_t len = (size_t)(q - n);
    if ((len == 11 && !memcmp(n, ".debug_info", 11))
        || (len == 12 && !memcmp(n, "__debug_info", 12)))
        return SEC_INFO;
    if ((len == 13 && !memcmp(n, ".debug_abbrev", 13))
        || (len == 14 && !memcmp(n, "__debug_abbrev", 14)))
        return SEC_ABBREV;
    return SEC_OTHER;
}

/* A line being renamed: the text written to *o so far, up to s + done. */
typedef struct Ren {
    const char *s;
    size_t done, len;
    char **o;
    size_t *ocap;
} Ren;

/* Writes the text before `from`, then sym[0..sl) and suffix[0..fl), in
 * quotes when quote is set, in place of the text up to `to`. */
static bool ren_put(Ren *r, const char *from, const char *to, const char *sym, size_t sl, const char *sfx, size_t fl,
                    bool quote, bool prefix)
{
    size_t pre = (size_t)(from - (r->s + r->done)), need = r->len + pre + sl + fl + 3;
    if (need > *r->ocap) {
        size_t nc = *r->ocap ? *r->ocap : 256;
        while (nc < need)
            nc *= 2;
        char *q = realloc(*r->o, nc);
        if (!q)
            return false;
        *r->o = q;
        *r->ocap = nc;
    }
    char *q = *r->o + r->len;
    memcpy(q, r->s + r->done, pre);
    q += pre;
    if (quote)
        *q++ = '"';
    if (prefix)
        *q++ = '_';
    memcpy(q, sym, sl);
    q += sl;
    memcpy(q, sfx, fl);
    q += fl;
    if (quote)
        *q++ = '"';
    r->len = (size_t)(q - *r->o);
    r->done = (size_t)(to - r->s);
    return true;
}

/* Line s[0..n) with each C identifier of t renamed to its symbol, into
 * *o (*olen bytes): 1, or 0 when it names none, -1 when out of memory.
 * An identifier starts a token of symbol bytes outside quotes, and the
 * rest of the token is a clone's suffix, which the symbol keeps
 * (`kf_<h>_mark.isra.0`); the symbol is quoted when the assembler takes it
 * only so. Only tokens that start with `k`, as the C name of every
 * function of the program does, are looked up. In .debug_str (dstr), a
 * string that is a C identifier, a function's DW_AT_name, is its symbol
 * too, so that a debugger and a profiler name inlined frames so. */
static int rename_line(const DmSyms *t, const char *s, size_t n, bool dstr, bool macho, char **o, size_t *ocap, size_t *olen)
{
    Ren r = { s, 0, 0, o, ocap };
    const char *e = s + n, *nq = memchr(s, '"', n);
    for (const char *p = s; p < e;) {
        /* The next `k` or quote, by memchr. */
        if (nq && nq < p)
            nq = memchr(p, '"', (size_t)(e - p));
        const char *k = memchr(p, 'k', (size_t)((nq ? nq : e) - p));
        if (!k)
            k = nq;
        if (!k)
            break;
        if (*k == '"') {
            const char *q = k + 1;
            while (q < e && *q != '"')
                q += *q == '\\' ? 2 : 1;
            p = q + 1;
            if (!dstr || q >= e)
                continue;
            const char *sym = syms_get(t, k + 1, (size_t)(q - k - 1));
            if (sym && !ren_put(&r, k + 1, q, sym, strlen(sym), "", 0, false, false))
                return -1;
            continue;
        }
        p = k + 1;
        /* Mach-O prefixes C symbols with an underscore, which must be
         * retained inside any quotes around the replacement. Debug
         * strings, unlike assembler symbols, have no such prefix. */
        const char *start = macho && k > s && k[-1] == '_' ? k - 1 : k;
        const char *token = start;
        /* In x86 AT&T assembly a leading '$' marks an immediate operand.
         * An embedded '$' still belongs to its symbol. */
        if (token > s && token[-1] == '$')
            token--;
        if (token > s && sym_char((unsigned char)token[-1]))
            continue;
        const char *ie = k + 1;
        while (ie < e && (isalnum((unsigned char)*ie) || *ie == '_'))
            ie++;
        p = ie;
        const char *sym = syms_get(t, k, (size_t)(ie - k));
        if (!sym)
            continue;
        const char *te = ie;
        while (te < e && sym_char((unsigned char)*te))
            te++;
        p = te;
        size_t sl = strlen(sym);
        bool plain = !isdigit((unsigned char)sym[0]);
        for (size_t i = 0; i < sl && plain; i++)
            plain = sym_char((unsigned char)sym[i]);
        if (!ren_put(&r, start, te, sym, sl, ie, (size_t)(te - ie), !plain, start != k))
            return -1;
    }
    if (!r.done)
        return 0;
    if (!ren_put(&r, e, e, "", 0, "", 0, false, false))
        return -1;
    *olen = r.len;
    return 1;
}

bool dm_rewrite_lto_debug(const DbgMap *m, FILE *in, FILE *out)
{
    char *line = NULL, *rewritten = NULL;
    size_t cap = 0, rcap = 0, rlen;
    size_t len;
    bool ok = true, strings = false;
    while ((len = read_line(in, &line, &cap, &ok)) > 0) {
        const char *end = line + len, *p = skip_ws(line, end);
        if (word_is(p, end, ".section")) {
            const char *name = skip_ws(p + 8, end);
            strings = word_is(name, end, ".gnu.debuglto_.debug_str") || word_is(name, end, ".debug_str");
        } else if (word_is(p, end, ".text") || word_is(p, end, ".data"))
            strings = false;
        int r = strings && (word_is(p, end, ".string") || word_is(p, end, ".asciz"))
            ? rename_line(&m->syms, line, (size_t)len, true, false, &rewritten, &rcap, &rlen) : 0;
        if (r < 0 || (r ? fwrite(rewritten, 1, rlen, out) != rlen : fputs(line, out) < 0)) {
            ok = false;
            break;
        }
    }
    free(line);
    free(rewritten);
    return ok && !ferror(in);
}

/* Apple clang writes absolute DWARF5 string offsets. Derive their
 * relocation from the actual .asciz bytes, not clang's informational
 * `string offset=` comments. Refuse unknown directives/escapes instead of
 * guessing a string's size and silently corrupting every later offset. */
typedef struct StrShift { uint64_t offset, replacement; } StrShift;

static bool macho_section(const char *p, const char *e, const char *name)
{
    p = skip_ws(p, e);
    if ((size_t)(e - p) < 8 || memcmp(p, "__DWARF,", 8))
        return false;
    return word_is(skip_ws(p + 8, e), e, name);
}

static bool asm_empty(const char *p, const char *e)
{
    p = skip_ws(p, e);
    return p == e || *p == '#' || *p == ';';
}

/* Decoded byte length, including the terminating NUL, and closing quote.
 * These are assembler escapes, not C's variable-width hex escapes. */
static bool asciz_size(const char *p, const char *e, uint64_t *size, const char **quote)
{
    if (p == e || *p++ != '"')
        return false;
    uint64_t n = 1;
    while (p < e && *p != '"') {
        if (*p++ == '\\') {
            if (p == e)
                return false;
            if (*p >= '0' && *p <= '7') {
                unsigned v = 0, digits = 0;
                while (p < e && *p >= '0' && *p <= '7' && digits++ < 3)
                    v = v * 8 + (unsigned)(*p++ - '0');
                if (v > 255)
                    return false;
            } else {
                if (!strchr("\\\"bfnrt", *p++))
                    return false;
            }
        }
        if (++n > UINT32_MAX)
            return false;
    }
    if (p == e || !asm_empty(p + 1, e))
        return false;
    *size = n;
    *quote = p;
    return true;
}

static bool string_shifts(const DmSyms *syms, FILE *in, StrShift **shifts, size_t *nshift)
{
    char *buf = NULL;
    size_t cap = 0, allocated = 0;
    size_t n;
    uint64_t offset = 0, replacement = 0;
    bool strings = false, ok = true;
    while ((n = read_line(in, &buf, &cap, &ok)) > 0) {
        const char *e = buf + n - (buf[n - 1] == '\n'), *p = skip_ws(buf, e);
        if (word_is(p, e, ".section")) {
            strings = macho_section(p + 8, e, "__debug_str");
            continue;
        }
        if (!strings || asm_empty(p, e))
            continue;
        /* clang's labels occupy their own lines. */
        const char *label = p;
        while (label < e && sym_char((unsigned char)*label))
            label++;
        if (label > p && label < e && *label == ':' && asm_empty(label + 1, e))
            continue;
        if (!word_is(p, e, ".asciz")) {
            ok = false;
            break;
        }
        p = skip_ws(p + 6, e);
        uint64_t size;
        const char *q;
        if (!asciz_size(p, e, &size, &q)) {
            ok = false;
            break;
        }
        const char *sym = syms_get(syms, p + 1, (size_t)(q - p - 1));
        uint64_t newsize = sym ? strlen(sym) + 1 : size;
        if (offset + size > UINT32_MAX || replacement + newsize > UINT32_MAX) {
            ok = false;
            break;
        }
        if (*nshift == allocated) {
            size_t next = allocated ? allocated * 2 : 32;
            StrShift *new_shifts = realloc(*shifts, next * sizeof **shifts);
            if (!new_shifts) {
                ok = false;
                break;
            }
            *shifts = new_shifts;
            allocated = next;
        }
        (*shifts)[(*nshift)++] = (StrShift){ offset, replacement };
        offset += size;
        replacement += newsize;
    }
    free(buf);
    if (ferror(in) || fseek(in, 0, SEEK_SET) != 0)
        ok = false;
    return ok;
}

/* Parse the DWARF32 v5 table by its actual header, not by whether an
 * entry happens to have a comment. Unsupported versions, expressions or
 * table layouts cause the caller to fall back to unrewritten C. */
typedef struct StrOffsets {
    unsigned header;
    uint64_t entries, seen;
    bool started;
} StrOffsets;

static bool rw_str_offset(StrOffsets *t, const StrShift *shifts, size_t nshift,
                          const char *s, const char *p, const char *e, FILE *out)
{
    if (asm_empty(p, e))
        goto copy;
    const char *label = p;
    while (label < e && sym_char((unsigned char)*label))
        label++;
    if (label > p && label < e && *label == ':' && asm_empty(label + 1, e))
        goto copy;
    bool islong = word_is(p, e, ".long");
    if (!(t->header == 1 || t->header == 2 ? word_is(p, e, ".short") : islong))
        return false;
    const char *q = skip_ws(p + (islong ? 5 : 6), e), *end;
    uint64_t value;
    if (!parse_num(q, e, &value, &end) || !asm_empty(end, e))
        return false;
    if (t->header == 0) {
        if (value < 4 || value >= 0xfffffff0 || (value - 4) % 4)
            return false;
        t->entries = (value - 4) / 4;
        t->started = true;
        t->header++;
    } else if (t->header < 3) {
        if (value != (t->header == 1 ? 5 : 0))
            return false;
        t->header++;
    } else {
        if (t->seen++ >= t->entries)
            return false;
        size_t lo = 0, hi = nshift;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (shifts[mid].offset < value)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo == nshift || shifts[lo].offset != value)
            return false;
        fwrite(s, 1, (size_t)(q - s), out);
        fprintf(out, "%llu", (unsigned long long)shifts[lo].replacement);
        fwrite(end, 1, (size_t)(e - end), out);
        fputc('\n', out);
        return true;
    }
copy:
    fwrite(s, 1, (size_t)(e - s), out);
    fputc('\n', out);
    return true;
}

bool dm_rewrite_asm(const DbgMap *m, FILE *in, FILE *out, bool gcc, bool lines, bool macho)
{
    Rw w = { .m = m, .out = out, .gcc = gcc, .macho = macho, .ab_attr = -1 };
    char *buf = NULL, *rbuf = NULL;
    size_t cap = 0, rcap = 0, rlen;
    size_t got;
    bool ok = true, dstr = false, str_offsets = false;
    /* The sections that `.pushsection` left, which `.popsection` goes
     * back to (the stack checks of bhop_rt.h place their slow paths so). */
    struct {
        int sec;
        bool dstr, str_offsets;
    } stack[8];
    uint32_t depth = 0;
    StrShift *shifts = NULL;
    size_t nshift = 0;
    StrOffsets offsets = {0};
    if (macho && m->syms.n)
        ok = string_shifts(&m->syms, in, &shifts, &nshift);
    while (ok && (got = read_line(in, &buf, &cap, &ok)) > 0) {
        size_t len = (size_t)got;
        const char *s = buf, *e = buf + len - (buf[len - 1] == '\n');
        const char *p = skip_ws(s, e);
        if (lines && !macho && gnu_statements(p, e)) {
            ok = false;
            break;
        }
        if (p < e && *p == '.') {
            /* Whether the line is in .debug_str. A section this does not
             * follow is taken as another: its strings keep their C
             * names. */
            if (word_is(p, e, ".section")) {
                const char *q = skip_ws(p + 8, e);
                str_offsets = macho && macho_section(q, e, "__debug_str_offs");
                if ((size_t)(e - q) >= 8 && !memcmp(q, "__DWARF,", 8)) {
                    q = skip_ws(q + 8, e);
                    dstr = word_is(q, e, "__debug_str");
                } else
                    dstr = (size_t)(e - q) >= 10 && !memcmp(q, ".debug_str", 10)
                       && (q + 10 == e || q[10] == ',' || q[10] == ' ' || q[10] == '\t');
            } else if (word_is(p, e, ".pushsection")) {
                if (depth == sizeof stack / sizeof *stack) {
                    ok = false;
                    break;
                }
                stack[depth].sec = w.sec;
                stack[depth].dstr = dstr;
                stack[depth++].str_offsets = str_offsets;
                w.sec = section_kind(p + 12, e);
                const char *q = skip_ws(p + 12, e);
                dstr = (size_t)(e - q) >= 10 && !memcmp(q, ".debug_str", 10)
                       && (q + 10 == e || q[10] == ',' || q[10] == ' ' || q[10] == '\t');
                str_offsets = false;
            } else if (word_is(p, e, ".popsection")) {
                if (!depth) {
                    ok = false;
                    break;
                }
                depth--;
                w.sec = stack[depth].sec;
                dstr = stack[depth].dstr;
                str_offsets = stack[depth].str_offsets;
            } else if (word_is(p, e, ".text") || word_is(p, e, ".data") || word_is(p, e, ".bss")
                       || word_is(p, e, ".previous") || word_is(p, e, ".subsection")) {
                dstr = str_offsets = false;
            }
        }
        if (str_offsets && m->syms.n && !word_is(p, e, ".section")) {
            ok = rw_str_offset(&offsets, shifts, nshift, s, p, e, out);
            continue;
        }
        int r = m->syms.n ? rename_line(&m->syms, s, (size_t)(e - s), dstr, macho, &rbuf, &rcap, &rlen) : 0;
        if (r < 0) {
            ok = false;
            break;
        }
        if (r) {
            s = rbuf;
            e = rbuf + rlen;
            p = skip_ws(s, e);
        }
        if (!lines) {
            fwrite(s, 1, (size_t)(e - s), out);
            fputc('\n', out);
            continue;
        }
        if (p < e && *p == '.') {
            if (word_is(p, e, ".loc")) {
                ok = rw_loc(&w, s, p, e);
                continue;
            }
            if (word_is(p, e, ".section")) {
                w.sec = section_kind(p + 8, e);
                if (w.sec == SEC_INFO)
                    w.info_seen = true;
            } else if (word_is(p, e, ".text") || word_is(p, e, ".data") || word_is(p, e, ".bss")) {
                w.sec = SEC_OTHER;
            } else if (word_is(p, e, ".previous") || word_is(p, e, ".subsection")
                       || word_is(p, e, ".loc_mark_labels")) {
                /* Sections this pass does not follow. */
                ok = false;
                break;
            } else if (word_is(p, e, ".file")) {
                /* clang's MD5 of each file: dropped from all, since
                 * the assembler takes them for all files or none. */
                const char *md = NULL;
                for (const char *q = p; q + 4 < e; q++)
                    if (!memcmp(q, " md5 ", 5) || !memcmp(q, "\tmd5 ", 5)) {
                        md = q;
                        break;
                    }
                if (md) {
                    const char *q = skip_ws(md + 5, e);
                    while (q < e && *q != ' ' && *q != '\t')
                        q++;
                    fwrite(s, 1, (size_t)(md - s), w.out);
                    fwrite(q, 1, (size_t)(e - q), w.out);
                    fputc('\n', w.out);
                    continue;
                }
            }
        }
        if (w.sec == SEC_INFO)
            ok = rw_info(&w, s, p, e);
        else if (w.sec == SEC_ABBREV)
            ok = rw_abbrev(&w, s, p, e);
        else {
            fwrite(s, 1, (size_t)(e - s), out);
            fputc('\n', out);
        }
    }
    free(buf);
    free(rbuf);
    free(w.acol);
    free(shifts);
    if ((nshift && !offsets.started)
        || (offsets.started && (offsets.header != 3 || offsets.seen != offsets.entries))
        || w.ab_implicit || ferror(in) || ferror(out))
        ok = false;
    return ok;
}
