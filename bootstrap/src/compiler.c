#include "compiler.h"
#include "bundle.h"
#include "platform.h"
#include "types.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

void compiler_init(Compiler *c)
{
    memset(c, 0, sizeof *c);
    interner_init(&c->names, &c->arena);
    types_init(c);
}

void source_line_col(Compiler *c, uint32_t file, uint32_t offset, uint32_t *line, uint32_t *col)
{
    SourceFile *f = c->files.items[file];
    if (!f->line_starts) {
        Vec(uint32_t) starts = { 0 };
        vec_push(&c->arena, &starts, 0);
        for (uint32_t i = 0; i < f->len; i++)
            if (f->text[i] == '\n')
                vec_push(&c->arena, &starts, i + 1);
        f->line_starts = starts.items;
        f->line_count = starts.len;
    }
    uint32_t lo = 0, hi = f->line_count;     /* the last start <= offset */
    while (hi - lo > 1) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (f->line_starts[mid] <= offset)
            lo = mid;
        else
            hi = mid;
    }
    *line = lo + 1;
    *col = offset - f->line_starts[lo] + 1;
}

SourceFile *compiler_load_file(Compiler *c, const char *path)
{
    const char *open_path = path;
    const char *ov_src = getenv("BHOPC_LSP_OVERLAY_SRC");
    const char *ov_tmp = getenv("BHOPC_LSP_OVERLAY_TMP");
    if (ov_src && ov_tmp && *ov_src && *ov_tmp) {
        char ra[4096], rb[4096];
        const char *pa = platform_real_path(path, ra, sizeof ra) ? ra : path;
        const char *pb = platform_real_path(ov_src, rb, sizeof rb) ? rb : ov_src;
        if (strcmp(pa, pb) == 0)
            open_path = ov_tmp;
    }
    FILE *f = platform_open_read(open_path);
    if (!f)
        return NULL;
    Vec(unsigned char) buf = { 0 };
    if (fseek(f, 0, SEEK_END) == 0) {
        long size = ftell(f);
        if (size > 0 && size < (long)(UINT32_MAX / 2))
            vec_reserve(&c->arena, &buf, (uint32_t)size + 1);
        rewind(f);
    }
    unsigned char chunk[65536];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, f)) > 0) {
        if ((uint64_t)buf.len + n >= UINT32_MAX - 1)
            fatal("%s: file too large", path);
        vec_reserve(&c->arena, &buf, buf.len + (uint32_t)n + 1);
        memcpy(buf.items + buf.len, chunk, n);
        buf.len += (uint32_t)n;
    }
    bool failed = ferror(f);
    fclose(f);
    if (failed)
        return NULL;
    vec_push(&c->arena, &buf, 0);

    SourceFile *sf = arena_alloc(&c->arena, sizeof *sf);
    sf->id = c->files.len;
    sf->path = arena_strndup(&c->arena, path, strlen(path));
    sf->text = buf.items;
    sf->len = buf.len - 1;
    vec_push(&c->arena, &c->files, sf);
    struct Ast *none = NULL;
    vec_push(&c->arena, &c->asts, none);
    return sf;
}

SourceFile *compiler_add_text(Compiler *c, const char *path, const char *text)
{
    return compiler_add_bytes(c, path, text, (uint32_t)strlen(text));
}

SourceFile *compiler_add_bytes(Compiler *c, const char *path, const char *text, uint32_t len)
{
    SourceFile *sf = arena_alloc(&c->arena, sizeof *sf);
    memset(sf, 0, sizeof *sf);
    sf->id = c->files.len;
    sf->path = path;
    char *t = arena_alloc(&c->arena, (size_t)len + 1);
    memcpy(t, text, len);
    t[len] = 0;
    sf->text = (const unsigned char *)t;
    sf->len = len;
    vec_push(&c->arena, &c->files, sf);
    struct Ast *none = NULL;
    vec_push(&c->arena, &c->asts, none);
    return sf;
}

static bool is_space(unsigned char ch)
{
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';     /* 2.1 */
}

/* end, cut at the end of the file and before white space that ends the
 * range; offset when nothing is left. */
static uint32_t range_trim(Compiler *c, uint32_t file, uint32_t offset, uint32_t end)
{
    if (file >= c->files.len || end <= offset)
        return offset;
    const SourceFile *f = c->files.items[file];
    if (end > f->len)
        end = f->len;
    while (end > offset && is_space(f->text[end - 1]))
        end--;
    return end > offset ? end : offset;
}

uint32_t span_head_end(Compiler *c, uint32_t file, uint32_t start, uint32_t end)
{
    if (file >= c->files.len || end <= start)
        return start;
    const SourceFile *f = c->files.items[file];
    if (end > f->len)
        end = f->len;
    const unsigned char *t = f->text;
    uint32_t nl = start;
    while (nl < end && t[nl] != '\n')
        nl++;
    if (nl == end)
        return end;
    /* The first line, without a comment that ends it. */
    unsigned char quote = 0;
    for (uint32_t i = start; i < nl; i++) {
        if (quote) {
            if (t[i] == '\\')
                i++;
            else if (t[i] == quote)
                quote = 0;
        } else if (t[i] == '"' || t[i] == '\'') {
            quote = t[i];
        } else if (i > start && t[i] == '/' && i + 1 < nl && (t[i + 1] == '/' || t[i + 1] == '*')) {
            nl = i;
            break;
        }
    }
    uint32_t e = range_trim(c, file, start, nl);
    if (e > start + 1 && t[e - 1] == '{')
        e = range_trim(c, file, start, e - 1);
    return e;
}

bool source_range(Compiler *c, uint32_t file, uint32_t offset, uint32_t end, uint32_t line, uint32_t col,
                  uint32_t *end_line, uint32_t *end_col)
{
    if (file >= c->files.len || end <= offset || end > c->files.items[file]->len)
        return false;
    uint32_t l, k;
    source_line_col(c, file, offset, &l, &k);
    if (l != line || k != col)
        return false;
    source_line_col(c, file, end, end_line, end_col);
    return true;
}

void compiler_unimplemented(Compiler *c, const char *slug, uint32_t file, uint32_t offset, uint32_t end,
                            uint32_t line, uint32_t col, const char *fmt, ...)
{
    c->unimplemented++;
    if (c->quiet_unimplemented) {
        if (c->generic_trial && c->unimplemented == c->trial_base + 1) {
            /* The construct that drops a generic body's trial: the last
             * to take the count here, as a quiet pass inside the trial
             * that put the count back may have before it. */
            va_list ap;
            va_start(ap, fmt);
            vsnprintf(c->trial_miss.what, sizeof c->trial_miss.what, fmt, ap);
            va_end(ap);
            c->trial_miss.set = true;
            c->trial_miss.file = file;
            c->trial_miss.offset = offset;
            c->trial_miss.end = end;
            c->trial_miss.line = line;
            c->trial_miss.col = col;
        }
        return;
    }
    while (c->unimplemented_at.len <= file)
        vec_push(&c->arena, &c->unimplemented_at, ((U32Map){ 0 }));
    if (!u32map_put(&c->arena, &c->unimplemented_at.items[file], offset + 1, 1))
        return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    uint32_t el = 0, ec = 0;
    end = range_trim(c, file, offset, end);
    if (!source_range(c, file, offset, end, line, col, &el, &ec))
        el = ec = 0;
    tool_fail_at(slug, c->files.items[file]->path, line, col, el, ec, "%s", buf);
}

void diag_report(Compiler *c, Severity sev, const char *slug, uint32_t file,
                 uint32_t offset, uint32_t end, uint32_t line, uint32_t col, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (file < c->files.len && c->files.items[file]->generated) {
        /* Generated code that does not check is a limitation of the
         * compiler, not an error of the program (test contract 1). Its
         * file is the compiler's, not a source: the location is in the
         * message only. */
        if (sev == SEV_ERROR) {
            c->unimplemented++;
            const char *path = c->files.items[file]->path;
            if (tool_json)
                tool_fail("not-implemented", "not implemented yet: generated code: %s:%u:%u: error[%s]: %s", path,
                          line, col, slug, buf);
            else
                tool_fail_at("not-implemented", path, line, col, 0, 0, "not implemented yet: generated code: %s[%s]: %s",
                             "error", slug, buf);
        }
        return;
    }
    Diagnostic d = {
        .severity = sev, .slug = slug, .file = file, .offset = offset,
        .end = range_trim(c, file, offset, end),
        .line = line, .col = col,
        .message = arena_strndup(&c->arena, buf, strlen(buf)),
        .seq = c->diags.len, .unit = c->cur_unit,
    };
    vec_push(&c->arena, &c->diags, d);
    if (sev == SEV_ERROR)
        c->error_count++;
}

void diag_settle_held(Compiler *c)
{
    /* Without errors lowering runs, and diag_settle_held_late settles. */
    if (!c->error_count)
        return;
    uint32_t n = 0;
    bool keep = true;
    /* An error the checker reported itself at the same place is not
     * repeated: the errors by offset, the last of each. */
    U32Map at = { 0 };
    if (keep) {
        for (uint32_t i = 0; i < c->diags.len; i++)
            if (c->diags.items[i].severity == SEV_ERROR)
                u32map_put(&c->arena, &at, c->diags.items[i].offset + 1, i);
        for (uint32_t i = 0; i < c->diags.len; i++) {
            Diagnostic *d = &c->diags.items[i];
            uint32_t j;
            if (d->severity == SEV_HELD && u32map_get(&at, d->offset + 1, &j) && c->diags.items[j].file == d->file
                && !strcmp(c->diags.items[j].slug, d->slug))
                d->slug = NULL;
        }
    }
    for (uint32_t i = 0; i < c->diags.len; i++) {
        Diagnostic d = c->diags.items[i];
        if (d.severity == SEV_HELD) {
            if (!keep || !d.slug)
                continue;
            d.severity = SEV_ERROR;
            c->error_count++;
        }
        c->diags.items[n++] = d;
    }
    c->diags.len = n;
}

void diag_settle_held_late(Compiler *c)
{
    /* An error that a later phase reported on the same line with the same
     * slug is not repeated. */
    uint32_t n = 0;
    for (uint32_t i = 0; i < c->diags.len; i++) {
        Diagnostic d = c->diags.items[i];
        if (d.severity == SEV_HELD) {
            bool dup = false;
            for (uint32_t j = 0; j < c->diags.len && !dup; j++) {
                const Diagnostic *e = &c->diags.items[j];
                dup = e->severity == SEV_ERROR && e->file == d.file && e->line == d.line && !strcmp(e->slug, d.slug);
            }
            if (dup)
                continue;
            d.severity = SEV_ERROR;
            c->error_count++;
        }
        c->diags.items[n++] = d;
    }
    c->diags.len = n;
}

static int diag_order(const void *pa, const void *pb)
{
    const Diagnostic *a = pa, *b = pb;
    if (a->file != b->file)
        return a->file < b->file ? -1 : 1;
    if (a->offset != b->offset)
        return a->offset < b->offset ? -1 : 1;
    return a->seq < b->seq ? -1 : a->seq > b->seq;
}

void diags_print(Compiler *c)
{
    diags_write(c, stderr);
}

/* Whether diagnostic d names the error type in a type it prints. */
static bool diag_cascades(const Diagnostic *d)
{
    return strstr(d->message, "<error>") != NULL;
}

void diags_write(Compiler *c, FILE *out)
{
    /* qsort's pointer must be non-null even for zero elements, and an empty
       Vec has a null items pointer. */
    if (c->diags.len > 1)
        qsort(c->diags.items, c->diags.len, sizeof *c->diags.items, diag_order);
    /* A diagnostic that names the error type (`<error>`, the type of an
     * expression that had an error) follows from an earlier error: it is
     * left out when an error without it is reported. Decided on the whole
     * set, so the output is the same whatever order the diagnostics were
     * made in, from the build cache or not. */
    bool first = false;
    for (uint32_t i = 0; i < c->diags.len && !first; i++)
        first = c->diags.items[i].severity == SEV_ERROR && !diag_cascades(&c->diags.items[i]);
    /* A diagnostic is its severity, slug, file and line: one reported
     * twice there, as two parts of one written type on one line are, is
     * printed once (diagnostics.md). The order puts a line's together. */
    char hints[3][256];
    size_t hint_count = 0;
    uint32_t line_from = 0;
    for (uint32_t i = 0; i < c->diags.len; i++) {
        const Diagnostic *d = &c->diags.items[i];
        if (first && diag_cascades(d))
            continue;
        if (i == 0 || c->diags.items[line_from].file != d->file || c->diags.items[line_from].line != d->line)
            line_from = i;
        bool dup = false;
        for (uint32_t j = line_from; j < i && !dup; j++) {
            const Diagnostic *e = &c->diags.items[j];
            dup = !(first && diag_cascades(e)) && e->severity == d->severity && !strcmp(e->slug, d->slug);
        }
        if (dup)
            continue;
        const char *sev = d->severity == SEV_ERROR ? "error" : "warning";
        const char *path = c->files.items[d->file]->path;
        if (c->json_diagnostics) {
            fprintf(out, "{\"severity\": \"%s\", \"slug\": \"%s\", \"file\": ", sev, d->slug);
            json_string(out, path);
            fprintf(out, ", \"line\": %u, \"col\": %u, ", d->line, d->col);
            uint32_t el, ec;
            if (source_range(c, d->file, d->offset, d->end, d->line, d->col, &el, &ec))
                fprintf(out, "\"end_line\": %u, \"end_col\": %u, ", el, ec);
            fputs("\"message\": ", out);
            json_string(out, d->message);
            fputs("}\n", out);
        } else if (c->xcode_diagnostics) {
            char *rp = platform_real_path_alloc(path);
            fprintf(out, "%s:%u:%u: %s: %s [%s]\n", rp ? rp : path, d->line, d->col, sev,
                    d->message, d->slug);
            free(rp);
        } else {
            fprintf(out, "%s:%u:%u: %s[%s]: %s\n", path, d->line, d->col, sev,
                    d->slug, d->message);
            if (d->severity == SEV_ERROR && hint_count < 3) {
                char tmp[240], line[256];
                const char *h = NULL;
                const char *imp = bhop_import_hint(d->slug, d->message, tmp, sizeof tmp);
                const char *cmd = imp ? NULL : bhop_info_hint(d->slug, d->message, tmp, sizeof tmp);
                if (imp) {
                    snprintf(line, sizeof line, "add '%s'", imp);
                    h = line;
                } else if (cmd) {
                    snprintf(line, sizeof line, "run '%s'", cmd);
                    h = line;
                }
                if (h) {
                    bool seen = false;
                    for (size_t k = 0; k < hint_count; k++) {
                        if (strcmp(hints[k], h) == 0) {
                            seen = true;
                            break;
                        }
                    }
                    if (!seen) {
                        snprintf(hints[hint_count], sizeof hints[hint_count], "%s", h);
                        hint_count++;
                    }
                }
            }
        }
    }
    if (!c->json_diagnostics) {
        for (size_t k = 0; k < hint_count; k++)
            fprintf(out, "hint: %s\n", hints[k]);
    }
    fflush(out);
}

static uintptr_t stack_floor;      /* stack_deep below this; 0: never */

void stack_init(const void *top, size_t size)
{
    uintptr_t t = (uintptr_t)top;
    stack_floor = t > size / 2 ? t - size / 2 : 0;
}

bool stack_deep(void)
{
    return (uintptr_t)__builtin_frame_address(0) < stack_floor;
}
