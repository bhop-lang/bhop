#include "info_scan.h"
#include "base.h"
#include "platform.h"
#include <ctype.h>
#include <string.h>

typedef struct StrBuf {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;

static void sb_reserve(StrBuf *sb, size_t extra)
{
    if (sb->len + extra + 1 <= sb->cap)
        return;
    size_t ncap = sb->cap ? sb->cap * 2 : 128;
    while (ncap < sb->len + extra + 1)
        ncap *= 2;
    char *nd = realloc(sb->data, ncap);
    if (!nd)
        fatal("out of memory scanning documentation");
    sb->data = nd;
    sb->cap = ncap;
}

static void sb_putc(StrBuf *sb, char c)
{
    sb_reserve(sb, 1);
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
}

static void sb_append_n(StrBuf *sb, const char *s, size_t n)
{
    if (n == 0)
        return;
    sb_reserve(sb, n);
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_append(StrBuf *sb, const char *s)
{
    sb_append_n(sb, s, strlen(s));
}

static void sb_trim_end(StrBuf *sb)
{
    while (sb->len > 0 && isspace((unsigned char)sb->data[sb->len - 1]))
        sb->data[--sb->len] = '\0';
}

static void sb_clear(StrBuf *sb)
{
    sb->len = 0;
    if (sb->data)
        sb->data[0] = '\0';
}

static void sb_free(StrBuf *sb)
{
    free(sb->data);
    sb->data = NULL;
    sb->len = sb->cap = 0;
}

void local_push(LocalDocs *ld, const char *mod, const char *name,
                const char *kind, const char *sig, const char *doc)
{
    if (ld->len == ld->cap) {
        size_t ncap = ld->cap ? ld->cap * 2 : 64;
        BhopDocEntry *ni = realloc(ld->items, ncap * sizeof *ni);
        if (!ni)
            fatal("out of memory scanning documentation");
        ld->items = ni;
        ld->cap = ncap;
    }
    BhopDocEntry *e = &ld->items[ld->len++];
    e->module = heap_strndup(mod, strlen(mod));
    e->name = heap_strndup(name, strlen(name));
    e->kind = heap_strndup(kind, strlen(kind));
    e->signature = heap_strndup(sig, strlen(sig));
    e->doc = heap_strndup(doc, strlen(doc));
}

void local_free(LocalDocs *ld)
{
    for (size_t i = 0; i < ld->len; i++) {
        free((char *)ld->items[i].module);
        free((char *)ld->items[i].name);
        free((char *)ld->items[i].kind);
        free((char *)ld->items[i].signature);
        free((char *)ld->items[i].doc);
    }
    free(ld->items);
}

const char *info_skip_ws(const char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

static bool match_word(const char **p, const char *word)
{
    size_t len = strlen(word);
    if (strncmp(*p, word, len) == 0 && ((*p)[len] == ' ' || (*p)[len] == '\t')) {
        *p = info_skip_ws(*p + len);
        return true;
    }
    return false;
}

static bool parse_pub_decl(const char *line, char *kind_out, size_t kcap,
                           char *name_out, size_t ncap)
{
    const char *p = info_skip_ws(line);
    /* Skip leading attributes like @inline or @track_caller. */
    while (*p == '@') {
        p++;
        while (isalnum((unsigned char)*p) || *p == '_') p++;
        if (*p == '(') {
            int depth = 1;
            p++;
            while (*p && depth > 0) {
                if (*p == '(') depth++;
                else if (*p == ')') depth--;
                p++;
            }
        }
        p = info_skip_ws(p);
    }
    if (!match_word(&p, "pub"))
        return false;
    for (;;) {
        if (match_word(&p, "pure") || match_word(&p, "hermetic") ||
            match_word(&p, "unsafe") || match_word(&p, "extern") ||
            match_word(&p, "kernel")) {
            continue;
        }
        if (strncmp(p, "kernel?", 7) == 0) {
            p = info_skip_ws(p + 7);
            continue;
        }
        break;
    }
    static const char *const kinds[] = { "fn", "struct", "enum", "interface", "type", "const" };
    const char *kind = NULL;
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        if (match_word(&p, kinds[i])) {
            kind = kinds[i];
            break;
        }
    }
    if (!kind)
        return false;

    /* Extract identifier, stripping generic `[...]` from receiver type (e.g. `List[T].push` -> `List.push`). */
    size_t ni = 0;
    while (*p && (isalnum((unsigned char)*p) || *p == '_' || *p == '.' || *p == '[')) {
        if (*p == '[') {
            int depth = 1;
            p++;
            while (*p && depth > 0) {
                if (*p == '[') depth++;
                else if (*p == ']') depth--;
                p++;
            }
            continue;
        }
        if (ni + 1 < ncap)
            name_out[ni++] = *p;
        p++;
    }
    if (ni == 0)
        return false;
    name_out[ni] = '\0';
    snprintf(kind_out, kcap, "%s", kind);
    return true;
}

/* Advance `p` past a string or char literal starting at `*p`. */
static const char *skip_literal(const char *p)
{
    char q = *p++;
    while (*p && *p != q) {
        if (*p == '\\' && p[1])
            p += 2;
        else
            p++;
    }
    if (*p == q)
        p++;
    return p;
}

/* Scan [s, end) for `@suggest_for("a", "b", ...)` and append alias names
 * (comma-separated) to `out`. */
static void collect_suggest_for_aliases(const char *s, const char *end, StrBuf *out)
{
    const char *p = s;
    while (p < end) {
        if (*p == '/' && p + 1 < end && p[1] == '/')
            break;
        if (*p == '"' || *p == '\'') {
            const char *q = skip_literal(p);
            p = q < end ? q : end;
            continue;
        }
        if ((size_t)(end - p) >= 13 && strncmp(p, "@suggest_for", 12) == 0 &&
            !(isalnum((unsigned char)p[12]) || p[12] == '_')) {
            p += 12;
            while (p < end && (*p == ' ' || *p == '\t'))
                p++;
            if (p < end && *p == '(') {
                p++;
                int depth = 1;
                while (p < end && depth > 0) {
                    if (*p == '"') {
                        const char *q = skip_literal(p);
                        if (q <= end && q >= p + 2) {
                            const char *astart = p + 1;
                            size_t alen = (size_t)((q - 1) - astart);
                            if (alen > 0) {
                                if (out->len > 0)
                                    sb_append(out, ", ");
                                sb_append_n(out, astart, alen);
                            }
                        }
                        p = q < end ? q : end;
                        continue;
                    }
                    if (*p == '(') depth++;
                    else if (*p == ')') depth--;
                    p++;
                }
                continue;
            }
        }
        p++;
    }
}

/* Extract a clean single-line signature from `start` up to `{` or `;` at
 * paren/bracket depth 0. Returns a pointer to the stopping `{` or `;` (or end). */
static const char *extract_signature(const char *start, const char *kind, StrBuf *out)
{
    sb_clear(out);
    int parens = 0, brackets = 0;
    bool prev_space = false;
    bool is_const_or_type = (strcmp(kind, "const") == 0 || strcmp(kind, "type") == 0);
    const char *p = start;

    while (*p) {
        if (parens == 0 && brackets == 0 && strncmp(p, "@suggest_for", 12) == 0 &&
            !(isalnum((unsigned char)p[12]) || p[12] == '_')) {
            const char *q = p + 12;
            while (*q == ' ' || *q == '\t')
                q++;
            if (*q == '(') {
                q++;
                int depth = 1;
                while (*q && depth > 0) {
                    if (*q == '"' || *q == '\'') {
                        q = skip_literal(q);
                        continue;
                    }
                    if (*q == '(') depth++;
                    else if (*q == ')') depth--;
                    q++;
                }
                while (*q == ' ' || *q == '\t')
                    q++;
                p = q;
                continue;
            }
        }
        if (*p == '/' && p[1] == '/') {
            while (*p && *p != '\n')
                p++;
            continue;
        }
        if (*p == '"' || *p == '\'') {
            const char *q = skip_literal(p);
            sb_append_n(out, p, (size_t)(q - p));
            prev_space = false;
            p = q;
            continue;
        }
        if (parens == 0 && brackets == 0) {
            if (!is_const_or_type && *p == '{')
                break;
            if (*p == ';')
                break;
            if (is_const_or_type && *p == '\n')
                break;
        }
        if (*p == '(') parens++;
        else if (*p == ')' && parens > 0) parens--;
        else if (*p == '[') brackets++;
        else if (*p == ']' && brackets > 0) brackets--;

        if (isspace((unsigned char)*p)) {
            if (!prev_space && out->len > 0) {
                sb_putc(out, ' ');
                prev_space = true;
            }
        } else {
            sb_putc(out, *p);
            prev_space = false;
        }
        p++;
    }
    sb_trim_end(out);
    return p;
}

/* Find matching `}` for the `{` at `open_brace`, returning a pointer to `}`
 * (or NULL if unbalanced). */
static const char *find_matching_brace(const char *open_brace)
{
    if (!open_brace || *open_brace != '{')
        return NULL;
    int depth = 1;
    const char *p = open_brace + 1;
    while (*p && depth > 0) {
        if (*p == '/' && p[1] == '/') {
            while (*p && *p != '\n')
                p++;
            continue;
        }
        if (*p == '"' || *p == '\'') {
            p = skip_literal(p);
            continue;
        }
        if (*p == '{') depth++;
        else if (*p == '}') {
            depth--;
            if (depth == 0)
                return p;
        }
        p++;
    }
    return NULL;
}

/* Extract public fields (struct), variants (enum), or method signatures (interface)
 * from the body `{ ... }` between `open_brace + 1` and `close_brace`. */
static void extract_type_body(const char *kind, const char *open_brace,
                              const char *close_brace, StrBuf *out)
{
    sb_clear(out);
    bool is_struct = (strcmp(kind, "struct") == 0);
    bool is_enum = (strcmp(kind, "enum") == 0);
    bool is_iface = (strcmp(kind, "interface") == 0);
    if (!is_struct && !is_enum && !is_iface)
        return;

    const char *inner = open_brace + 1;
    /* Single-line body: e.g. `pub enum Foo { A; B; }` or `pub struct S { pub x: i32; }`. */
    const char *nl = memchr(inner, '\n', (size_t)(close_brace - inner));
    if (!nl) {
        while (inner < close_brace && isspace((unsigned char)*inner))
            inner++;
        const char *end = close_brace;
        while (end > inner && isspace((unsigned char)end[-1]))
            end--;
        if (end <= inner)
            return;
        if (is_struct) {
            /* Split by `;` and keep only `pub ` fields. */
            const char *cur = inner;
            while (cur < end) {
                while (cur < end && isspace((unsigned char)*cur)) cur++;
                const char *semi = memchr(cur, ';', (size_t)(end - cur));
                const char *item_end = semi ? semi + 1 : end;
                if ((size_t)(item_end - cur) > 4 && strncmp(cur, "pub ", 4) == 0) {
                    if (out->len > 0) sb_putc(out, '\n');
                    sb_append(out, "  ");
                    sb_append_n(out, cur, (size_t)(item_end - cur));
                }
                cur = item_end;
            }
        } else {
            sb_append(out, "  ");
            sb_append_n(out, inner, (size_t)(end - inner));
        }
        return;
    }

    /* Multi-line body: walk line by line tracking nested brace depth. */
    int depth = 1;
    const char *p = inner;
    while (p < close_brace && out->len < 4000) {
        const char *lend = memchr(p, '\n', (size_t)(close_brace - p));
        if (!lend)
            lend = close_brace;
        const char *s = p;
        while (s < lend && (*s == ' ' || *s == '\t'))
            s++;
        const char *e = lend;
        while (e > s && isspace((unsigned char)e[-1]))
            e--;

        int line_start_depth = depth;
        /* Update brace depth across this line (ignoring strings and // comments). */
        for (const char *c = s; c < e; ) {
            if (*c == '/' && c + 1 < e && c[1] == '/')
                break;
            if (*c == '"' || *c == '\'') {
                const char *q = skip_literal(c);
                c = q < e ? q : e;
                continue;
            }
            if (*c == '{') depth++;
            else if (*c == '}' && depth > 0) depth--;
            c++;
        }

        size_t len = (size_t)(e - s);
        bool is_comment = (len >= 2 && s[0] == '/' && s[1] == '/');
        if (len > 0 && !is_comment) {
            if (is_struct) {
                if (line_start_depth == 1 && len > 4 && strncmp(s, "pub ", 4) == 0) {
                    if (out->len > 0) sb_putc(out, '\n');
                    sb_append(out, "  ");
                    sb_append_n(out, s, len);
                }
            } else {
                /* Enum variants (including nested payload fields) and interface methods. */
                if (out->len > 0) sb_putc(out, '\n');
                for (int ind = 0; ind < line_start_depth; ind++)
                    sb_append(out, "  ");
                sb_append_n(out, s, len);
            }
        }

        p = (lend < close_brace) ? lend + 1 : close_brace;
    }
}

/* Rewrite internal prelude builtin aliases (`Str.`, `Err.`, `CStr.`, `Bytes.`)
 * to the user-facing names (`str.`, `Error.`, `cstr.`, `bytes.`). */
static void normalize_prelude_alias(const char *mod_name, char *name, size_t ncap, StrBuf *sig)
{
    if (strcmp(mod_name, "std/prelude") != 0)
        return;
    static const struct { const char *from; const char *to; } map[] = {
        { "Str.", "str." },
        { "Err.", "Error." },
        { "CStr.", "cstr." },
        { "Bytes.", "bytes." },
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++) {
        size_t flen = strlen(map[i].from);
        size_t tlen = strlen(map[i].to);
        if (strncmp(name, map[i].from, flen) == 0) {
            size_t rest = strlen(name + flen);
            if (tlen + rest + 1 <= ncap) {
                memmove(name + tlen, name + flen, rest + 1);
                memcpy(name, map[i].to, tlen);
            }
            /* Also replace the first occurrence in the signature. */
            if (sig->data) {
                char *pos = strstr(sig->data, map[i].from);
                if (pos) {
                    size_t off = (size_t)(pos - sig->data);
                    StrBuf tmp = { 0 };
                    sb_append_n(&tmp, sig->data, off);
                    sb_append(&tmp, map[i].to);
                    sb_append(&tmp, pos + flen);
                    sb_free(sig);
                    *sig = tmp;
                }
            }
            return;
        }
    }
}

bool scan_kee_file(LocalDocs *ld, const char *mod_name, const char *path)
{
    uint64_t size;
    FILE *f = platform_open_regular(path, &size);
    if (!f) return false;
    if (size >= SIZE_MAX) fatal("source file too large: %s", path);
    char *source = malloc((size_t)size + 1);
    char *name = malloc((size_t)size + 256);
    if (!source || !name) fatal("out of memory scanning %s", path);
    bool ok = fread(source, 1, (size_t)size, f) == size;
    fclose(f);
    source[ok ? size : 0] = '\0';

    StrBuf comment = { 0 };
    StrBuf aliases = { 0 };
    StrBuf sig = { 0 };
    StrBuf body = { 0 };
    StrBuf full_doc = { 0 };

    const char *p = source;
    while (*p) {
        const char *nl = strchr(p, '\n');
        const char *lend = nl ? nl : p + strlen(p);
        const char *next = nl ? nl + 1 : lend;

        const char *s = p;
        while (s < lend && (*s == ' ' || *s == '\t'))
            s++;
        const char *e = lend;
        while (e > s && isspace((unsigned char)e[-1]))
            e--;

        /* Copy single line into a small stack/heap view for parse_pub_decl. */
        size_t llen = (size_t)(e - s);
        if (llen >= 3 && strncmp(s, "///", 3) == 0) {
            const char *text = s + 3;
            while (text < e && (*text == ' ' || *text == '\t'))
                text++;
            if (comment.len > 0)
                sb_putc(&comment, '\n');
            sb_append_n(&comment, text, (size_t)(e - text));
            p = next;
            continue;
        }

        char kind[32];
        /* Temporarily extract line for parse_pub_decl. */
        StrBuf line_tmp = { 0 };
        sb_append_n(&line_tmp, s, llen);
        bool is_decl = (llen > 0 && parse_pub_decl(line_tmp.data, kind, sizeof kind, name, (size_t)size + 256));
        sb_free(&line_tmp);

        if (is_decl) {
            collect_suggest_for_aliases(s, e, &aliases);
            const char *stop = extract_signature(s, kind, &sig);
            normalize_prelude_alias(mod_name, name, (size_t)size + 256, &sig);

            sb_clear(&full_doc);
            if (comment.len > 0)
                sb_append_n(&full_doc, comment.data, comment.len);

            const char *advance_to = next;
            if ((strcmp(kind, "struct") == 0 || strcmp(kind, "enum") == 0 || strcmp(kind, "interface") == 0) &&
                *stop == '{') {
                const char *close = find_matching_brace(stop);
                if (close) {
                    if (strcmp(kind, "enum") == 0 || strcmp(kind, "struct") == 0) {
                        collect_suggest_for_aliases(stop + 1, close, &aliases);
                    }
                    extract_type_body(kind, stop, close, &body);
                    if (body.len > 0) {
                        const char *hdr = strcmp(kind, "struct") == 0 ? "Fields:\n"
                                        : strcmp(kind, "enum") == 0 ? "Variants:\n"
                                        : "Interface methods:\n";
                        if (full_doc.len > 0)
                            sb_append(&full_doc, "\n\n");
                        else
                            sb_putc(&full_doc, '\n'); /* marker: no summary doc line */
                        sb_append(&full_doc, hdr);
                        sb_append_n(&full_doc, body.data, body.len);
                    }
                    const char *after_close = strchr(close, '\n');
                    advance_to = after_close ? after_close + 1 : close + 1;
                }
            } else if (strcmp(kind, "fn") == 0 && stop > next) {
                const char *after_stop = strchr(stop, '\n');
                advance_to = after_stop ? after_stop + 1 : stop;
            }

            if (aliases.len > 0) {
                if (full_doc.len > 0)
                    sb_append(&full_doc, "\n\n");
                else
                    sb_putc(&full_doc, '\n');
                sb_append(&full_doc, "Aliases: ");
                sb_append_n(&full_doc, aliases.data, aliases.len);
            }

            local_push(ld, mod_name, name, kind, sig.data ? sig.data : "", full_doc.data ? full_doc.data : "");
            sb_clear(&comment);
            sb_clear(&aliases);
            p = advance_to;
            continue;
        }

        if (llen > 0 && s[0] == '@') {
            collect_suggest_for_aliases(s, e, &aliases);
        }
        if (!(llen >= 2 && s[0] == '/' && s[1] == '/') &&
            !(llen > 0 && s[0] == '@' && !(llen >= 5 && strncmp(s, "@when", 5) == 0))) {
            sb_clear(&comment);
            sb_clear(&aliases);
        }
        p = next;
    }

    sb_free(&comment);
    sb_free(&aliases);
    sb_free(&sig);
    sb_free(&body);
    sb_free(&full_doc);
    free(source);
    free(name);
    return ok;
}
