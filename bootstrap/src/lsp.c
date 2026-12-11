#define _POSIX_C_SOURCE 200809L
#include "base.h"
#include "bundle.h"
#include "fmt.h"
#include "info_scan.h"
#include "platform.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

/* ---- Open document store ------------------------------------------------ */

typedef struct LspDoc {
    char *uri;
    char *path;
    char *text;
    size_t len;
} LspDoc;

typedef struct LspState {
    LspDoc *docs;
    size_t len;
    size_t cap;
    char self_exe[4096];
    bool shutdown;
} LspState;

static void lsp_doc_set(LspState *st, const char *uri, const char *path,
                        const char *text, size_t len)
{
    for (size_t i = 0; i < st->len; i++) {
        if (strcmp(st->docs[i].uri, uri) == 0) {
            free(st->docs[i].text);
            st->docs[i].text = heap_strndup(text, len);
            st->docs[i].len = len;
            return;
        }
    }
    if (st->len == st->cap) {
        size_t ncap = st->cap ? st->cap * 2 : 8;
        LspDoc *nd = realloc(st->docs, ncap * sizeof *nd);
        if (!nd)
            fatal("out of memory in lsp");
        st->docs = nd;
        st->cap = ncap;
    }
    LspDoc *d = &st->docs[st->len++];
    d->uri = heap_strndup(uri, strlen(uri));
    d->path = heap_strndup(path, strlen(path));
    d->text = heap_strndup(text, len);
    d->len = len;
}

static LspDoc *lsp_doc_find(LspState *st, const char *uri)
{
    for (size_t i = 0; i < st->len; i++) {
        if (strcmp(st->docs[i].uri, uri) == 0)
            return &st->docs[i];
    }
    return NULL;
}

static void lsp_doc_remove(LspState *st, const char *uri)
{
    for (size_t i = 0; i < st->len; i++) {
        if (strcmp(st->docs[i].uri, uri) == 0) {
            free(st->docs[i].uri);
            free(st->docs[i].path);
            free(st->docs[i].text);
            st->docs[i] = st->docs[--st->len];
            return;
        }
    }
}

static void lsp_state_free(LspState *st)
{
    for (size_t i = 0; i < st->len; i++) {
        free(st->docs[i].uri);
        free(st->docs[i].path);
        free(st->docs[i].text);
    }
    free(st->docs);
}

/* ---- Minimal JSON helpers ----------------------------------------------- */

static const char *j_skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    return p;
}

static const char *j_skip_string(const char *p)
{
    if (*p != '"')
        return p;
    p++;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1])
            p += 2;
        else
            p++;
    }
    return *p == '"' ? p + 1 : p;
}

static const char *j_skip_value(const char *p)
{
    p = j_skip_ws(p);
    if (*p == '"')
        return j_skip_string(p);
    if (*p == '{' || *p == '[') {
        char open = *p, close = open == '{' ? '}' : ']';
        int depth = 1;
        p++;
        while (*p && depth > 0) {
            if (*p == '"') {
                p = j_skip_string(p);
                continue;
            }
            if (*p == open) depth++;
            else if (*p == close) depth--;
            p++;
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p))
        p++;
    return p;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Decode a JSON string literal starting at `p` (pointing at '"') into malloc'd UTF-8. */
static char *j_decode_string(const char *p, size_t *out_len)
{
    if (*p != '"')
        return NULL;
    p++;
    size_t cap = 64, len = 0;
    char *out = malloc(cap);
    if (!out)
        fatal("out of memory in lsp");
    while (*p && *p != '"') {
        if (len + 8 >= cap) {
            cap *= 2;
            char *no = realloc(out, cap);
            if (!no) fatal("out of memory in lsp");
            out = no;
        }
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case '"':  out[len++] = '"';  p++; break;
            case '\\': out[len++] = '\\'; p++; break;
            case '/':  out[len++] = '/';  p++; break;
            case 'b':  out[len++] = '\b'; p++; break;
            case 'f':  out[len++] = '\f'; p++; break;
            case 'n':  out[len++] = '\n'; p++; break;
            case 'r':  out[len++] = '\r'; p++; break;
            case 't':  out[len++] = '\t'; p++; break;
            case 'u': {
                p++;
                unsigned cp = 0;
                bool ok = true;
                for (int i = 0; i < 4; i++) {
                    int h = p[i] ? hex_val(p[i]) : -1;
                    if (h < 0) { ok = false; break; }
                    cp = (cp << 4) | (unsigned)h;
                }
                if (ok) {
                    p += 4;
                    if (cp < 0x80) {
                        out[len++] = (char)cp;
                    } else if (cp < 0x800) {
                        out[len++] = (char)(0xC0 | (cp >> 6));
                        out[len++] = (char)(0x80 | (cp & 0x3F));
                    } else {
                        out[len++] = (char)(0xE0 | (cp >> 12));
                        out[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        out[len++] = (char)(0x80 | (cp & 0x3F));
                    }
                }
                break;
            }
            default:
                out[len++] = *p++;
                break;
            }
        } else {
            out[len++] = *p++;
        }
    }
    out[len] = '\0';
    if (out_len)
        *out_len = len;
    return out;
}

/* Find a top-level field `key` inside JSON object `obj` (pointing at '{').
 * Returns pointer to the value start, or NULL. */
static const char *j_obj_get(const char *obj, const char *key)
{
    const char *p = j_skip_ws(obj);
    if (*p != '{')
        return NULL;
    p++;
    size_t klen = strlen(key);
    while (*p) {
        p = j_skip_ws(p);
        if (*p == '}')
            return NULL;
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p != '"')
            return NULL;
        const char *kstart = p + 1;
        const char *kend = j_skip_string(p);
        size_t n = (kend > kstart) ? (size_t)(kend - kstart - 1) : 0;
        p = j_skip_ws(kend);
        if (*p != ':')
            return NULL;
        p = j_skip_ws(p + 1);
        if (n == klen && strncmp(kstart, key, klen) == 0)
            return p;
        p = j_skip_value(p);
    }
    return NULL;
}

static char *j_obj_str(const char *obj, const char *key, size_t *out_len)
{
    const char *v = j_obj_get(obj, key);
    if (!v || *v != '"')
        return NULL;
    return j_decode_string(v, out_len);
}

static bool j_obj_int(const char *obj, const char *key, long *out)
{
    const char *v = j_obj_get(obj, key);
    if (!v)
        return false;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (end == v)
        return false;
    *out = n;
    return true;
}

/* Extract raw JSON token for top-level `"id"` (number or quoted string). */
static bool j_obj_raw_id(const char *obj, char *buf, size_t cap)
{
    const char *v = j_obj_get(obj, "id");
    if (!v)
        return false;
    const char *end = j_skip_value(v);
    size_t len = (size_t)(end - v);
    if (len == 0 || len + 1 > cap)
        return false;
    memcpy(buf, v, len);
    buf[len] = '\0';
    return true;
}

/* ---- URI <-> filesystem path -------------------------------------------- */

static bool uri_to_path(const char *uri, char *out, size_t cap)
{
    const char *p = uri;
    if (strncmp(p, "file://", 7) == 0)
        p += 7;
    if (strncmp(p, "localhost", 9) == 0 && p[9] == '/')
        p += 9;
#ifdef _WIN32
    if (p[0] == '/' && isalpha((unsigned char)p[1]) && (p[2] == ':' || (p[2] == '%' && (p[3] == '3' && (p[4] == 'A' || p[4] == 'a')))))
        p++;
#endif
    size_t n = 0;
    while (*p && n + 1 < cap) {
        if (*p == '%' && p[1] && p[2]) {
            int h1 = hex_val(p[1]), h2 = hex_val(p[2]);
            if (h1 >= 0 && h2 >= 0) {
                out[n++] = (char)((h1 << 4) | h2);
                p += 3;
                continue;
            }
        }
        out[n++] = *p++;
    }
    out[n] = '\0';
    return n > 0;
}

/* ---- LSP framing -------------------------------------------------------- */

static char *lsp_read_message(void)
{
    size_t content_length = 0;
    char line[512];
    bool got_header = false;
    while (fgets(line, sizeof line, stdin)) {
        got_header = true;
        if (strcmp(line, "\r\n") == 0 || strcmp(line, "\n") == 0)
            break;
        if (strncmp(line, "Content-Length:", 15) == 0 ||
            strncmp(line, "content-length:", 15) == 0) {
            content_length = (size_t)strtoull(line + 15, NULL, 10);
        }
    }
    if (!got_header || content_length == 0 || content_length > 64 * 1024 * 1024)
        return NULL;
    char *body = malloc(content_length + 1);
    if (!body)
        fatal("out of memory in lsp");
    if (fread(body, 1, content_length, stdin) != content_length) {
        free(body);
        return NULL;
    }
    body[content_length] = '\0';
    return body;
}

static void lsp_send_raw(const char *json, size_t len)
{
    fprintf(stdout, "Content-Length: %zu\r\n\r\n", len);
    fwrite(json, 1, len, stdout);
    fflush(stdout);
}

static void lsp_send_result(const char *id_raw, const char *result_json)
{
    char *body = NULL;
    size_t len = 0;
    FILE *f = platform_capture_open(&body, &len);
    if (!f) fatal("out of memory in lsp");
    fprintf(f, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":%s}", id_raw, result_json);
    if (!platform_capture_finish(f, &body, &len)) fatal("out of memory in lsp");
    lsp_send_raw(body, len);
    free(body);
}

static void lsp_send_error(const char *id_raw, int code, const char *msg)
{
    char *body = NULL;
    size_t len = 0;
    FILE *f = platform_capture_open(&body, &len);
    if (!f) fatal("out of memory in lsp");
    fprintf(f, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":%d,\"message\":", id_raw, code);
    json_string(f, msg);
    fputs("}}", f);
    if (!platform_capture_finish(f, &body, &len)) fatal("out of memory in lsp");
    lsp_send_raw(body, len);
    free(body);
}

/* ---- Diagnostics via `bhopc check --diagnostics=json` ------------------- */

static void lsp_set_env(const char *name, const char *val)
{
#ifdef _WIN32
    _putenv_s(name, val ? val : "");
#else
    if (val)
        setenv(name, val, 1);
    else
        unsetenv(name);
#endif
}

static bool paths_same(const char *a, const char *b)
{
    if (strcmp(a, b) == 0)
        return true;
    char ra[4096], rb[4096];
    const char *pa = platform_real_path(a, ra, sizeof ra) ? ra : a;
    const char *pb = platform_real_path(b, rb, sizeof rb) ? rb : b;
    return strcmp(pa, pb) == 0;
}

static void lsp_publish_empty(const char *uri)
{
    char *body = NULL;
    size_t len = 0;
    FILE *f = platform_capture_open(&body, &len);
    if (!f) fatal("out of memory in lsp");
    fputs("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":", f);
    json_string(f, uri);
    fputs(",\"diagnostics\":[]}}", f);
    if (!platform_capture_finish(f, &body, &len)) fatal("out of memory in lsp");
    lsp_send_raw(body, len);
    free(body);
}

static bool file_has_pub_main(const char *path)
{
    uint64_t sz;
    FILE *f = platform_open_regular(path, &sz);
    if (!f) return false;
    if (sz > 512 * 1024) sz = 512 * 1024;
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return false; }
    size_t nr = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[nr] = '\0';
    bool found = strstr(buf, "pub fn main(") != NULL || strstr(buf, "pub fn main (") != NULL;
    free(buf);
    return found;
}

static bool ends_with_str(const char *s, const char *suf)
{
    size_t sl = strlen(s), su = strlen(suf);
    return sl >= su && strcmp(s + sl - su, suf) == 0;
}

/* Choose whether to check `file_path` alone or its enclosing module directory
 * (for multi-file modules with sibling `.bhop` files and at most one `main`). */
static void choose_check_target(const char *file_path, char *out, size_t cap)
{
    snprintf(out, cap, "%s", file_path);
    if (ends_with_str(file_path, "_test.bhop"))
        return;
    const char *sep = platform_last_separator(file_path);
    if (!sep)
        return;
    char dir[4096];
    size_t dlen = (size_t)(sep - file_path);
    if (dlen == 0 || dlen >= sizeof dir)
        return;
    memcpy(dir, file_path, dlen);
    dir[dlen] = '\0';

    PlatformDir *d = platform_dir_open(dir);
    if (!d)
        return;
    uint32_t bhop_count = 0;
    uint32_t main_count = 0;
    const char *entry;
    while ((entry = platform_dir_read(d)) != NULL) {
        if (!ends_with_str(entry, ".bhop") || ends_with_str(entry, "_test.bhop"))
            continue;
        bhop_count++;
        if (bhop_count > 64) {
            main_count = 2; /* too large / scratch dir */
            break;
        }
        char full[4352];
        snprintf(full, sizeof full, "%s/%s", dir, entry);
        if (file_has_pub_main(full)) {
            main_count++;
            if (main_count > 1)
                break;
        }
    }
    platform_dir_close(d);
    if (bhop_count >= 2 && main_count <= 1)
        snprintf(out, cap, "%s", dir);
}

static void lsp_check_and_publish(LspState *st, const char *uri, const char *file_path)
{
    LspDoc *doc = lsp_doc_find(st, uri);
    char tmp_path[4200];
    bool has_overlay = false;
    if (doc && doc->text) {
        char tdir[4096];
        if (platform_temp_dir(tdir, sizeof tdir)) {
            snprintf(tmp_path, sizeof tmp_path, "%s/bhop_lsp_%lu.bhop", tdir, platform_process_id());
            if (platform_write_atomic(tmp_path, doc->text, doc->len, NULL, 0, PLATFORM_WRITE_DATA)) {
                lsp_set_env("BHOPC_LSP_OVERLAY_SRC", file_path);
                lsp_set_env("BHOPC_LSP_OVERLAY_TMP", tmp_path);
                has_overlay = true;
            }
        }
    }

    char target[4096];
    choose_check_target(file_path, target, sizeof target);

    char *argv[6];
    int n = 0;
    argv[n++] = st->self_exe;
    argv[n++] = "check";
    argv[n++] = target;
    argv[n++] = "--diagnostics=json";
    argv[n] = NULL;

    size_t cap = 256 * 1024;
    char *diag_out = malloc(cap);
    if (!diag_out)
        fatal("out of memory in lsp");
    diag_out[0] = '\0';
    platform_run_capture_stderr(argv, diag_out, cap);

    if (has_overlay) {
        lsp_set_env("BHOPC_LSP_OVERLAY_SRC", NULL);
        lsp_set_env("BHOPC_LSP_OVERLAY_TMP", NULL);
        platform_unlink_file(tmp_path);
    }

    char *body = NULL;
    size_t len = 0;
    FILE *f = platform_capture_open(&body, &len);
    if (!f) fatal("out of memory in lsp");
    fputs("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":", f);
    json_string(f, uri);
    fputs(",\"diagnostics\":[", f);

    bool first = true;
    char *p = diag_out;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        const char *line = j_skip_ws(p);
        if (*line == '{') {
            char *dfile = j_obj_str(line, "file", NULL);
            if (dfile && paths_same(dfile, file_path)) {
                char *sev_s = j_obj_str(line, "severity", NULL);
                char *slug = j_obj_str(line, "slug", NULL);
                char *msg = j_obj_str(line, "message", NULL);
                long sl = 1, sc = 1, el = 0, ec = 0;
                j_obj_int(line, "line", &sl);
                j_obj_int(line, "col", &sc);
                if (!j_obj_int(line, "end_line", &el)) el = sl;
                if (!j_obj_int(line, "end_col", &ec)) ec = sc + 1;
                if (sl < 1) sl = 1;
                if (sc < 1) sc = 1;
                if (el < sl) el = sl;
                if (ec < 1) ec = sc;
                int lsp_sev = (sev_s && strcmp(sev_s, "warning") == 0) ? 2 : 1;

                if (!first) fputc(',', f);
                first = false;
                fprintf(f, "{\"range\":{\"start\":{\"line\":%ld,\"character\":%ld},"
                           "\"end\":{\"line\":%ld,\"character\":%ld}},"
                           "\"severity\":%d,\"source\":\"bhopc\",\"code\":",
                        sl - 1, sc - 1, el - 1, ec - 1, lsp_sev);
                json_string(f, slug ? slug : "error");
                fputs(",\"message\":", f);
                json_string(f, msg ? msg : "");
                fputc('}', f);
                free(sev_s);
                free(slug);
                free(msg);
            }
            free(dfile);
        }
        if (!nl) break;
        p = nl + 1;
    }

    fputs("]}}", f);
    free(diag_out);
    if (!platform_capture_finish(f, &body, &len)) fatal("out of memory in lsp");
    lsp_send_raw(body, len);
    free(body);
}

/* ---- Formatting (`textDocument/formatting`) ----------------------------- */

static void lsp_handle_formatting(LspState *st, const char *id_raw, const char *params)
{
    const char *td = j_obj_get(params, "textDocument");
    char *uri = td ? j_obj_str(td, "uri", NULL) : NULL;
    if (!uri) {
        lsp_send_result(id_raw, "[]");
        return;
    }
    LspDoc *doc = lsp_doc_find(st, uri);
    char *disk_text = NULL;
    const char *text = NULL;
    size_t len = 0;
    char path[4096];
    if (doc) {
        text = doc->text;
        len = doc->len;
        snprintf(path, sizeof path, "%s", doc->path);
    } else if (uri_to_path(uri, path, sizeof path)) {
        uint64_t sz;
        FILE *f = platform_open_regular(path, &sz);
        if (f && sz < UINT32_MAX) {
            disk_text = malloc((size_t)sz + 1);
            if (disk_text && fread(disk_text, 1, (size_t)sz, f) == sz) {
                disk_text[sz] = '\0';
                text = disk_text;
                len = (size_t)sz;
            }
            fclose(f);
        } else if (f) {
            fclose(f);
        }
    }
    free(uri);

    if (!text) {
        free(disk_text);
        lsp_send_result(id_raw, "[]");
        return;
    }

    size_t flen = 0;
    char *formatted = fmt_source(path, (const unsigned char *)text, (uint32_t)len, &flen);
    if (!formatted || (flen == len && memcmp(formatted, text, flen) == 0)) {
        free(formatted);
        free(disk_text);
        lsp_send_result(id_raw, "[]");
        return;
    }

    /* Compute end (line, character) of original document. */
    size_t end_line = 0, end_char = 0;
    for (size_t i = 0; i < len; i++) {
        if (text[i] == '\n') {
            end_line++;
            end_char = 0;
        } else {
            end_char++;
        }
    }

    char *res = NULL;
    size_t rlen = 0;
    FILE *f = platform_capture_open(&res, &rlen);
    if (!f) fatal("out of memory in lsp");
    fprintf(f, "[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
               "\"end\":{\"line\":%zu,\"character\":%zu}},\"newText\":",
            end_line, end_char);
    json_string(f, formatted);
    fputs("}]", f);
    if (!platform_capture_finish(f, &res, &rlen)) fatal("out of memory in lsp");
    lsp_send_result(id_raw, res);

    free(res);
    free(formatted);
    free(disk_text);
}

/* ---- Hover (`textDocument/hover`) --------------------------------------- */

static bool is_ident_char(char c)
{
    return isalnum((unsigned char)c) || c == '_';
}

static bool extract_word_at(const char *text, size_t len, long target_line, long target_col,
                            char *ident, size_t icap, char *qual, size_t qcap)
{
    long cur_line = 0;
    size_t i = 0;
    while (i < len && cur_line < target_line) {
        if (text[i++] == '\n')
            cur_line++;
    }
    if (cur_line != target_line)
        return false;
    size_t line_start = i;
    size_t line_end = line_start;
    while (line_end < len && text[line_end] != '\n')
        line_end++;
    size_t pos = line_start + (target_col > 0 ? (size_t)target_col : 0);
    if (pos > line_end)
        pos = line_end;
    if (pos == line_end && pos > line_start && is_ident_char(text[pos - 1]))
        pos--;
    if (pos >= line_end || !is_ident_char(text[pos]))
        return false;

    size_t start = pos, end = pos;
    while (start > line_start && is_ident_char(text[start - 1]))
        start--;
    while (end < line_end && is_ident_char(text[end]))
        end++;
    size_t wlen = end - start;
    if (wlen == 0 || wlen + 1 > icap)
        return false;
    memcpy(ident, text + start, wlen);
    ident[wlen] = '\0';

    qual[0] = '\0';
    if (start >= line_start + 2 && text[start - 1] == '.' && is_ident_char(text[start - 2])) {
        size_t qend = start - 1;
        size_t qstart = qend;
        while (qstart > line_start && is_ident_char(text[qstart - 1]))
            qstart--;
        size_t qlen = end - qstart;
        if (qlen + 1 <= qcap) {
            memcpy(qual, text + qstart, qlen);
            qual[qlen] = '\0';
        }
    }
    return true;
}

static const char *short_mod_name(const char *mod)
{
    const char *s = strrchr(mod, '/');
    return s ? s + 1 : mod;
}

static bool hover_entry_matches(const BhopDocEntry *e, const char *q)
{
    if (strcmp(e->kind, "guide") == 0 || strcmp(e->kind, "topic") == 0 ||
        strcmp(e->kind, "spec") == 0 || strcmp(e->kind, "tutorial") == 0)
        return false;
    if (strcmp(e->name, q) == 0)
        return true;
    char full[256];
    snprintf(full, sizeof full, "%s.%s", short_mod_name(e->module), e->name);
    return strcmp(full, q) == 0;
}

/* ---- Local declaration scanner (symbols, definition, local hover) ------- */

typedef struct LocalSym {
    char *name;
    char *sig;
    char *doc;
    char *file_path;
    int lsp_kind;  /* LSP SymbolKind */
    long line;     /* 0-based */
    long col;      /* 0-based */
    long end_col;  /* 0-based */
} LocalSym;

typedef struct LocalSymList {
    LocalSym *items;
    size_t len, cap;
} LocalSymList;

static void lsymlist_push(LocalSymList *ls, const char *name, const char *sig,
                          const char *doc, const char *file_path, int kind,
                          long line, long col, long end_col)
{
    if (ls->len == ls->cap) {
        size_t ncap = ls->cap ? ls->cap * 2 : 32;
        LocalSym *ni = realloc(ls->items, ncap * sizeof *ni);
        if (!ni) fatal("out of memory in lsp");
        ls->items = ni;
        ls->cap = ncap;
    }
    LocalSym *s = &ls->items[ls->len++];
    s->name = heap_strndup(name, strlen(name));
    s->sig = heap_strndup(sig, strlen(sig));
    s->doc = heap_strndup(doc ? doc : "", doc ? strlen(doc) : 0);
    s->file_path = heap_strndup(file_path ? file_path : "", file_path ? strlen(file_path) : 0);
    s->lsp_kind = kind;
    s->line = line;
    s->col = col;
    s->end_col = end_col;
}

static void lsymlist_free(LocalSymList *ls)
{
    for (size_t i = 0; i < ls->len; i++) {
        free(ls->items[i].name);
        free(ls->items[i].sig);
        free(ls->items[i].doc);
        free(ls->items[i].file_path);
    }
    free(ls->items);
}

static bool match_kw_space(const char **p, const char *kw)
{
    size_t klen = strlen(kw);
    if (strncmp(*p, kw, klen) == 0 && ((*p)[klen] == ' ' || (*p)[klen] == '\t')) {
        *p += klen;
        while (**p == ' ' || **p == '\t') (*p)++;
        return true;
    }
    return false;
}

static void scan_source_decls(LocalSymList *out, const char *file_path, const char *text)
{
    if (!text) return;
    char doc_buf[4096];
    size_t doc_len = 0;
    doc_buf[0] = '\0';

    long lnum = 0;
    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        const char *lend = nl ? nl : p + strlen(p);
        const char *next = nl ? nl + 1 : lend;

        const char *s = p;
        while (s < lend && (*s == ' ' || *s == '\t')) s++;
        const char *e = lend;
        while (e > s && isspace((unsigned char)e[-1])) e--;
        size_t llen = (size_t)(e - s);

        if (llen >= 3 && strncmp(s, "///", 3) == 0) {
            const char *t = s + 3;
            while (t < e && (*t == ' ' || *t == '\t')) t++;
            size_t tlen = (size_t)(e - t);
            if (doc_len + tlen + 2 < sizeof doc_buf) {
                if (doc_len > 0) doc_buf[doc_len++] = '\n';
                memcpy(doc_buf + doc_len, t, tlen);
                doc_len += tlen;
                doc_buf[doc_len] = '\0';
            }
            p = next;
            lnum++;
            continue;
        }

        /* Only consider top-level declarations (column 0). */
        if (s == p && llen > 0) {
            char line_copy[1024];
            size_t clen = llen < sizeof line_copy - 1 ? llen : sizeof line_copy - 1;
            memcpy(line_copy, s, clen);
            line_copy[clen] = '\0';

            const char *q = line_copy;
            while (*q == '@') {
                q++;
                while (isalnum((unsigned char)*q) || *q == '_') q++;
                if (*q == '(') {
                    int d = 1; q++;
                    while (*q && d > 0) { if (*q == '(') d++; else if (*q == ')') d--; q++; }
                }
                while (*q == ' ' || *q == '\t') q++;
            }
            while (match_kw_space(&q, "pub") || match_kw_space(&q, "pure") ||
                   match_kw_space(&q, "hermetic") || match_kw_space(&q, "unsafe") ||
                   match_kw_space(&q, "extern") || match_kw_space(&q, "kernel") ||
                   match_kw_space(&q, "kernel?")) {
            }

            int skind = 0;
            if (match_kw_space(&q, "fn")) skind = 12;
            else if (match_kw_space(&q, "struct")) skind = 23;
            else if (match_kw_space(&q, "enum")) skind = 10;
            else if (match_kw_space(&q, "interface")) skind = 11;
            else if (match_kw_space(&q, "type")) skind = 26;
            else if (match_kw_space(&q, "const")) skind = 14;

            if (skind != 0) {
                const char *nstart = q;
                char name[256];
                size_t ni = 0;
                while (*q && (isalnum((unsigned char)*q) || *q == '_' || *q == '.' || *q == '[')) {
                    if (*q == '[') {
                        int d = 1; q++;
                        while (*q && d > 0) { if (*q == '[') d++; else if (*q == ']') d--; q++; }
                        continue;
                    }
                    if (ni + 1 < sizeof name) name[ni++] = *q;
                    q++;
                }
                name[ni] = '\0';
                if (ni > 0) {
                    if (skind == 12 && strchr(name, '.'))
                        skind = 6; /* Method */
                    /* Trim trailing `{` from signature. */
                    char *brace = strchr(line_copy, '{');
                    if (brace) {
                        *brace = '\0';
                        while (brace > line_copy && isspace((unsigned char)brace[-1]))
                            *--brace = '\0';
                    }
                    long col = (long)(nstart - line_copy);
                    long end_col = (long)(q - line_copy);
                    lsymlist_push(out, name, line_copy, doc_buf, file_path, skind, lnum, col, end_col);
                    doc_len = 0;
                    doc_buf[0] = '\0';
                    p = next;
                    lnum++;
                    continue;
                }
            }
        }

        if (!(llen >= 2 && s[0] == '/' && s[1] == '/') && !(llen > 0 && s[0] == '@')) {
            doc_len = 0;
            doc_buf[0] = '\0';
        }
        p = next;
        lnum++;
    }
}

static void scan_sibling_decls(LocalSymList *out, const char *file_path)
{
    const char *sep = platform_last_separator(file_path);
    if (!sep) return;
    char dir[4096];
    size_t dlen = (size_t)(sep - file_path);
    if (dlen == 0 || dlen >= sizeof dir) return;
    memcpy(dir, file_path, dlen);
    dir[dlen] = '\0';

    PlatformDir *d = platform_dir_open(dir);
    if (!d) return;
    const char *entry;
    uint32_t scanned = 0;
    while ((entry = platform_dir_read(d)) != NULL && scanned < 64) {
        if (!ends_with_str(entry, ".bhop"))
            continue;
        char full[4352];
        snprintf(full, sizeof full, "%s/%s", dir, entry);
        if (paths_same(full, file_path))
            continue;
        uint64_t sz;
        FILE *f = platform_open_regular(full, &sz);
        if (!f || sz > 512 * 1024) {
            if (f) fclose(f);
            continue;
        }
        char *buf = malloc((size_t)sz + 1);
        if (buf && fread(buf, 1, (size_t)sz, f) == sz) {
            buf[sz] = '\0';
            scan_source_decls(out, full, buf);
            scanned++;
        }
        free(buf);
        fclose(f);
    }
    platform_dir_close(d);
}

static void path_to_uri(const char *path, char *out, size_t cap)
{
    char realp[4096];
    const char *p = platform_real_path(path, realp, sizeof realp) ? realp : path;
#ifdef _WIN32
    snprintf(out, cap, "file:///%s", p);
    for (char *c = out; *c; c++) if (*c == '\\') *c = '/';
#else
    snprintf(out, cap, "file://%s", p);
#endif
}

static void lsp_handle_document_symbol(LspState *st, const char *id_raw, const char *params)
{
    const char *td = j_obj_get(params, "textDocument");
    char *uri = td ? j_obj_str(td, "uri", NULL) : NULL;
    LspDoc *doc = uri ? lsp_doc_find(st, uri) : NULL;
    free(uri);
    if (!doc) {
        lsp_send_result(id_raw, "[]");
        return;
    }

    LocalSymList ls = { 0 };
    scan_source_decls(&ls, doc->path, doc->text);

    char *res = NULL;
    size_t rlen = 0;
    FILE *f = platform_capture_open(&res, &rlen);
    if (!f) fatal("out of memory in lsp");
    fputc('[', f);
    for (size_t i = 0; i < ls.len; i++) {
        const LocalSym *s = &ls.items[i];
        if (i > 0) fputc(',', f);
        fputs("{\"name\":", f);
        json_string(f, s->name);
        fprintf(f, ",\"kind\":%d,\"range\":{\"start\":{\"line\":%ld,\"character\":0},"
                   "\"end\":{\"line\":%ld,\"character\":%ld}},"
                   "\"selectionRange\":{\"start\":{\"line\":%ld,\"character\":%ld},"
                   "\"end\":{\"line\":%ld,\"character\":%ld}}}",
                s->lsp_kind, s->line, s->line, s->end_col,
                s->line, s->col, s->line, s->end_col);
    }
    fputc(']', f);
    if (!platform_capture_finish(f, &res, &rlen)) fatal("out of memory in lsp");
    lsp_send_result(id_raw, res);
    free(res);
    lsymlist_free(&ls);
}

static void lsp_handle_definition(LspState *st, const char *id_raw, const char *params)
{
    const char *td = j_obj_get(params, "textDocument");
    const char *pos = j_obj_get(params, "position");
    char *uri = td ? j_obj_str(td, "uri", NULL) : NULL;
    long line = 0, col = 0;
    if (!uri || !pos || !j_obj_int(pos, "line", &line) || !j_obj_int(pos, "character", &col)) {
        free(uri);
        lsp_send_result(id_raw, "null");
        return;
    }
    LspDoc *doc = lsp_doc_find(st, uri);
    free(uri);
    if (!doc) {
        lsp_send_result(id_raw, "null");
        return;
    }

    char ident[128], qual[256];
    if (!extract_word_at(doc->text, doc->len, line, col, ident, sizeof ident, qual, sizeof qual)) {
        lsp_send_result(id_raw, "null");
        return;
    }

    LocalSymList ls = { 0 };
    scan_source_decls(&ls, doc->path, doc->text);
    scan_sibling_decls(&ls, doc->path);

    const LocalSym *hit = NULL;
    if (qual[0]) {
        for (size_t i = 0; i < ls.len; i++) {
            if (strcmp(ls.items[i].name, qual) == 0) { hit = &ls.items[i]; break; }
        }
    }
    if (!hit) {
        for (size_t i = 0; i < ls.len; i++) {
            if (strcmp(ls.items[i].name, ident) == 0) { hit = &ls.items[i]; break; }
            const char *dot = strrchr(ls.items[i].name, '.');
            if (dot && strcmp(dot + 1, ident) == 0) { hit = &ls.items[i]; break; }
        }
    }
    if (!hit) {
        lsymlist_free(&ls);
        lsp_send_result(id_raw, "null");
        return;
    }

    char target_uri[4200];
    path_to_uri(hit->file_path, target_uri, sizeof target_uri);
    char *res = NULL;
    size_t rlen = 0;
    FILE *f = platform_capture_open(&res, &rlen);
    if (!f) fatal("out of memory in lsp");
    fputs("{\"uri\":", f);
    json_string(f, target_uri);
    fprintf(f, ",\"range\":{\"start\":{\"line\":%ld,\"character\":%ld},"
               "\"end\":{\"line\":%ld,\"character\":%ld}}}",
            hit->line, hit->col, hit->line, hit->end_col);
    if (!platform_capture_finish(f, &res, &rlen)) fatal("out of memory in lsp");
    lsp_send_result(id_raw, res);
    free(res);
    lsymlist_free(&ls);
}

static bool ci_prefix(const char *s, const char *pfx)
{
    while (*pfx) {
        if (!*s || tolower((unsigned char)*s) != tolower((unsigned char)*pfx))
            return false;
        s++; pfx++;
    }
    return true;
}

static void lsp_handle_completion(LspState *st, const char *id_raw, const char *params)
{
    const char *td = j_obj_get(params, "textDocument");
    const char *pos = j_obj_get(params, "position");
    char *uri = td ? j_obj_str(td, "uri", NULL) : NULL;
    long line = 0, col = 0;
    if (!uri || !pos || !j_obj_int(pos, "line", &line) || !j_obj_int(pos, "character", &col)) {
        free(uri);
        lsp_send_result(id_raw, "[]");
        return;
    }
    LspDoc *doc = lsp_doc_find(st, uri);
    free(uri);
    if (!doc) {
        lsp_send_result(id_raw, "[]");
        return;
    }

    /* Extract line text up to cursor. */
    long cur_line = 0;
    size_t i = 0;
    while (i < doc->len && cur_line < line) {
        if (doc->text[i++] == '\n') cur_line++;
    }
    if (cur_line != line) {
        lsp_send_result(id_raw, "[]");
        return;
    }
    size_t line_start = i;
    size_t line_end = line_start;
    while (line_end < doc->len && doc->text[line_end] != '\n') line_end++;
    size_t cursor = line_start + (col > 0 ? (size_t)col : 0);
    if (cursor > line_end) cursor = line_end;

    char prefix_line[512];
    size_t plen = cursor - line_start;
    if (plen >= sizeof prefix_line) plen = sizeof prefix_line - 1;
    memcpy(prefix_line, doc->text + line_start, plen);
    prefix_line[plen] = '\0';

    char *res = NULL;
    size_t rlen = 0;
    FILE *f = platform_capture_open(&res, &rlen);
    if (!f) fatal("out of memory in lsp");
    fputc('[', f);
    bool first = true;
    size_t emitted = 0;

    /* Case 1: import "..." completion */
    const char *imp = strstr(prefix_line, "import");
    const char *quote = imp ? strchr(imp, '"') : NULL;
    if (quote && !strchr(quote + 1, '"')) {
        const char *mpfx = quote + 1;
        for (size_t k = 0; k < bhop_doc_entry_count && emitted < 64; k++) {
            const char *m = bhop_doc_entries[k].module;
            if (strncmp(m, "std/", 4) != 0 && strncmp(m, "pkg/", 4) != 0)
                continue;
            if (!ci_prefix(m, mpfx))
                continue;
            bool seen = false;
            for (size_t j = 0; j < k; j++) {
                if (strcmp(bhop_doc_entries[j].module, m) == 0) { seen = true; break; }
            }
            if (seen) continue;
            if (!first) fputc(',', f);
            first = false;
            fputs("{\"label\":", f);
            json_string(f, m);
            fputs(",\"kind\":9}", f); /* Module */
            emitted++;
        }
    } else {
        /* Extract trailing identifier prefix and optional `qual.` before it. */
        size_t p = plen;
        while (p > 0 && is_ident_char(prefix_line[p - 1])) p--;
        const char *word_pfx = prefix_line + p;
        char qual[128] = { 0 };
        if (p >= 2 && prefix_line[p - 1] == '.' && is_ident_char(prefix_line[p - 2])) {
            size_t qe = p - 1, qs = qe;
            while (qs > 0 && is_ident_char(prefix_line[qs - 1])) qs--;
            size_t ql = qe - qs;
            if (ql < sizeof qual) {
                memcpy(qual, prefix_line + qs, ql);
                qual[ql] = '\0';
            }
        }

        if (qual[0]) {
            /* Member / module completion after `qual.` */
            for (size_t k = 0; k < bhop_doc_entry_count && emitted < 64; k++) {
                const BhopDocEntry *e = &bhop_doc_entries[k];
                if (strcmp(e->kind, "guide") == 0 || strcmp(e->kind, "topic") == 0 ||
                    strcmp(e->kind, "spec") == 0 || strcmp(e->kind, "tutorial") == 0)
                    continue;
                const char *cand = NULL;
                if (strcmp(short_mod_name(e->module), qual) == 0 && !strchr(e->name, '.')) {
                    cand = e->name;
                } else {
                    size_t ql = strlen(qual);
                    if (strncmp(e->name, qual, ql) == 0 && e->name[ql] == '.')
                        cand = e->name + ql + 1;
                }
                if (!cand || !ci_prefix(cand, word_pfx))
                    continue;
                int ckind = strcmp(e->kind, "fn") == 0 ? 2 : strcmp(e->kind, "struct") == 0 ? 22 :
                            strcmp(e->kind, "enum") == 0 ? 13 : strcmp(e->kind, "const") == 0 ? 21 : 7;
                if (!first) fputc(',', f);
                first = false;
                fputs("{\"label\":", f);
                json_string(f, cand);
                fprintf(f, ",\"kind\":%d,\"detail\":", ckind);
                json_string(f, e->signature);
                fputc('}', f);
                emitted++;
            }
        } else if (word_pfx[0]) {
            /* Local declarations + std/prelude types/functions */
            LocalSymList ls = { 0 };
            scan_source_decls(&ls, doc->path, doc->text);
            scan_sibling_decls(&ls, doc->path);
            for (size_t k = 0; k < ls.len && emitted < 48; k++) {
                if (strchr(ls.items[k].name, '.') || !ci_prefix(ls.items[k].name, word_pfx))
                    continue;
                if (!first) fputc(',', f);
                first = false;
                fputs("{\"label\":", f);
                json_string(f, ls.items[k].name);
                fputs(",\"kind\":3,\"detail\":", f);
                json_string(f, ls.items[k].sig);
                fputc('}', f);
                emitted++;
            }
            lsymlist_free(&ls);

            for (size_t k = 0; k < bhop_doc_entry_count && emitted < 64; k++) {
                const BhopDocEntry *e = &bhop_doc_entries[k];
                if (strcmp(e->module, "std/prelude") != 0 || strchr(e->name, '.'))
                    continue;
                if (!ci_prefix(e->name, word_pfx))
                    continue;
                if (!first) fputc(',', f);
                first = false;
                fputs("{\"label\":", f);
                json_string(f, e->name);
                fputs(",\"kind\":7,\"detail\":", f);
                json_string(f, e->signature);
                fputc('}', f);
                emitted++;
            }
        }
    }

    fputc(']', f);
    if (!platform_capture_finish(f, &res, &rlen)) fatal("out of memory in lsp");
    lsp_send_result(id_raw, res);
    free(res);
}

static void lsp_handle_hover(LspState *st, const char *id_raw, const char *params)
{
    const char *td = j_obj_get(params, "textDocument");
    const char *pos = j_obj_get(params, "position");
    char *uri = td ? j_obj_str(td, "uri", NULL) : NULL;
    long line = 0, col = 0;
    if (!uri || !pos || !j_obj_int(pos, "line", &line) || !j_obj_int(pos, "character", &col)) {
        free(uri);
        lsp_send_result(id_raw, "null");
        return;
    }
    LspDoc *doc = lsp_doc_find(st, uri);
    free(uri);
    if (!doc) {
        lsp_send_result(id_raw, "null");
        return;
    }

    char ident[128], qual[256];
    if (!extract_word_at(doc->text, doc->len, line, col, ident, sizeof ident, qual, sizeof qual)) {
        lsp_send_result(id_raw, "null");
        return;
    }

    /* 1. Check local + sibling module declarations first. */
    LocalSymList ls = { 0 };
    scan_source_decls(&ls, doc->path, doc->text);
    scan_sibling_decls(&ls, doc->path);
    const LocalSym *lhit = NULL;
    if (qual[0]) {
        for (size_t i = 0; i < ls.len; i++) {
            if (strcmp(ls.items[i].name, qual) == 0) { lhit = &ls.items[i]; break; }
        }
    }
    if (!lhit) {
        for (size_t i = 0; i < ls.len; i++) {
            if (strcmp(ls.items[i].name, ident) == 0) { lhit = &ls.items[i]; break; }
        }
    }
    if (lhit) {
        char *md = NULL;
        size_t mdlen = 0;
        FILE *mf = platform_capture_open(&md, &mdlen);
        if (!mf) fatal("out of memory in lsp");
        fprintf(mf, "```bhop\n%s\n```", lhit->sig);
        if (lhit->doc && *lhit->doc)
            fprintf(mf, "\n\n%s", lhit->doc);
        if (!platform_capture_finish(mf, &md, &mdlen)) fatal("out of memory in lsp");
        char *res = NULL;
        size_t rlen = 0;
        FILE *rf = platform_capture_open(&res, &rlen);
        if (!rf) fatal("out of memory in lsp");
        fputs("{\"contents\":{\"kind\":\"markdown\",\"value\":", rf);
        json_string(rf, md);
        fputs("}}", rf);
        if (!platform_capture_finish(rf, &res, &rlen)) fatal("out of memory in lsp");
        lsp_send_result(id_raw, res);
        free(md);
        free(res);
        lsymlist_free(&ls);
        return;
    }
    lsymlist_free(&ls);

    /* 2. Search bundled std and pkg docs (qualified first, then bare ident). */
    const BhopDocEntry *found = NULL;
    if (qual[0]) {
        for (size_t i = 0; i < bhop_doc_entry_count; i++) {
            if (hover_entry_matches(&bhop_doc_entries[i], qual)) {
                found = &bhop_doc_entries[i];
                break;
            }
        }
    }
    if (!found) {
        for (size_t i = 0; i < bhop_doc_entry_count; i++) {
            if (hover_entry_matches(&bhop_doc_entries[i], ident)) {
                found = &bhop_doc_entries[i];
                break;
            }
        }
    }
    if (!found) {
        lsp_send_result(id_raw, "null");
        return;
    }

    char *md = NULL;
    size_t mdlen = 0;
    FILE *mf = platform_capture_open(&md, &mdlen);
    if (!mf) fatal("out of memory in lsp");
    fprintf(mf, "```bhop\n[%s] %s\n```", found->module, found->signature);
    if (found->doc && *found->doc) {
        const char *d = found->doc[0] == '\n' ? found->doc + 1 : found->doc;
        fprintf(mf, "\n\n%s", d);
    }
    if (!platform_capture_finish(mf, &md, &mdlen)) fatal("out of memory in lsp");

    char *res = NULL;
    size_t rlen = 0;
    FILE *rf = platform_capture_open(&res, &rlen);
    if (!rf) fatal("out of memory in lsp");
    fputs("{\"contents\":{\"kind\":\"markdown\",\"value\":", rf);
    json_string(rf, md);
    fputs("}}", rf);
    if (!platform_capture_finish(rf, &res, &rlen)) fatal("out of memory in lsp");
    lsp_send_result(id_raw, res);

    free(md);
    free(res);
}

/* ---- Main LSP loop ------------------------------------------------------ */

int bhopc_lsp(int argc, char **argv)
{
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("usage: bhopc lsp\n"
                   "  Runs the BunnyHopper Language Server Protocol (LSP) server over stdio.\n"
                   "  Provides diagnostics (bhopc check), formatting (bhopc fmt), and hover docs.\n");
            return 0;
        }
        fprintf(stderr, "bhopc lsp: unknown option: %s\n", argv[i]);
        return 2;
    }

#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    LspState st = { 0 };
    if (!platform_executable_path(st.self_exe, sizeof st.self_exe))
        snprintf(st.self_exe, sizeof st.self_exe, "%s", argv[0] ? argv[0] : "bhopc");

    char *msg;
    while ((msg = lsp_read_message()) != NULL) {
        char *method = j_obj_str(msg, "method", NULL);
        char id_raw[128];
        bool has_id = j_obj_raw_id(msg, id_raw, sizeof id_raw);
        const char *params = j_obj_get(msg, "params");

        if (method && strcmp(method, "initialize") == 0) {
            lsp_send_result(
                has_id ? id_raw : "null",
                "{\"serverInfo\":{\"name\":\"bhopc\",\"version\":\"0.1.0\"},"
                "\"capabilities\":{"
                "\"textDocumentSync\":{\"openClose\":true,\"change\":1,\"save\":{\"includeText\":true}},"
                "\"documentFormattingProvider\":true,"
                "\"hoverProvider\":true,"
                "\"documentSymbolProvider\":true,"
                "\"definitionProvider\":true,"
                "\"completionProvider\":{\"triggerCharacters\":[\".\",\"\\\"\",\"/\"]}"
                "}}");
        } else if (method && strcmp(method, "shutdown") == 0) {
            st.shutdown = true;
            if (has_id)
                lsp_send_result(id_raw, "null");
        } else if (method && strcmp(method, "exit") == 0) {
            free(method);
            free(msg);
            int rc = st.shutdown ? 0 : 1;
            lsp_state_free(&st);
            return rc;
        } else if (method && strcmp(method, "textDocument/didOpen") == 0 && params) {
            const char *td = j_obj_get(params, "textDocument");
            char *uri = td ? j_obj_str(td, "uri", NULL) : NULL;
            size_t tlen = 0;
            char *text = td ? j_obj_str(td, "text", &tlen) : NULL;
            char path[4096];
            if (uri && text && uri_to_path(uri, path, sizeof path)) {
                lsp_doc_set(&st, uri, path, text, tlen);
                lsp_check_and_publish(&st, uri, path);
            }
            free(uri);
            free(text);
        } else if (method && strcmp(method, "textDocument/didChange") == 0 && params) {
            const char *td = j_obj_get(params, "textDocument");
            char *uri = td ? j_obj_str(td, "uri", NULL) : NULL;
            const char *changes = j_obj_get(params, "contentChanges");
            if (uri && changes && *changes == '[') {
                const char *first = j_skip_ws(changes + 1);
                size_t tlen = 0;
                char *text = (*first == '{') ? j_obj_str(first, "text", &tlen) : NULL;
                char path[4096];
                if (text && uri_to_path(uri, path, sizeof path)) {
                    lsp_doc_set(&st, uri, path, text, tlen);
                    lsp_check_and_publish(&st, uri, path);
                }
                free(text);
            }
            free(uri);
        } else if (method && strcmp(method, "textDocument/didSave") == 0 && params) {
            const char *td = j_obj_get(params, "textDocument");
            char *uri = td ? j_obj_str(td, "uri", NULL) : NULL;
            size_t tlen = 0;
            char *text = j_obj_str(params, "text", &tlen);
            char path[4096];
            if (uri && uri_to_path(uri, path, sizeof path)) {
                if (text)
                    lsp_doc_set(&st, uri, path, text, tlen);
                lsp_check_and_publish(&st, uri, path);
            }
            free(uri);
            free(text);
        } else if (method && strcmp(method, "textDocument/didClose") == 0 && params) {
            const char *td = j_obj_get(params, "textDocument");
            char *uri = td ? j_obj_str(td, "uri", NULL) : NULL;
            if (uri) {
                lsp_doc_remove(&st, uri);
                lsp_publish_empty(uri);
            }
            free(uri);
        } else if (method && strcmp(method, "textDocument/formatting") == 0 && has_id && params) {
            lsp_handle_formatting(&st, id_raw, params);
        } else if (method && strcmp(method, "textDocument/hover") == 0 && has_id && params) {
            lsp_handle_hover(&st, id_raw, params);
        } else if (method && strcmp(method, "textDocument/documentSymbol") == 0 && has_id && params) {
            lsp_handle_document_symbol(&st, id_raw, params);
        } else if (method && strcmp(method, "textDocument/definition") == 0 && has_id && params) {
            lsp_handle_definition(&st, id_raw, params);
        } else if (method && strcmp(method, "textDocument/completion") == 0 && has_id && params) {
            lsp_handle_completion(&st, id_raw, params);
        } else if (has_id) {
            lsp_send_error(id_raw, -32601, "method not found");
        }

        free(method);
        free(msg);
    }

    lsp_state_free(&st);
    return st.shutdown ? 0 : 1;
}
