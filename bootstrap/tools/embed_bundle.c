/* Build-time generator. Run from bootstrap/ with [--binary] output,
 * its Make dependency file, the runtime archive and the license paths. */
#include "base.h"
#include "bundle.h"
#include "hash.h"
#include "platform.h"
#include <ctype.h>
#include "info_scan.h"

typedef Vec(char *) Paths;
typedef struct { const char *path; size_t len; } Blob;
static Arena arena;
static Paths dependencies;
static Vec(Blob) blobs;
static Hasher hash;
static LocalDocs docs;
static FILE *out;
static bool binary;
static Vec(uint32_t) index_words;

/* Native bundle: NUL-terminated strings and raw files, followed by two
 * offset tables and a fixed footer. See bundle_access.bhop for the reader. */
static uint32_t position(void)
{
    long pos = ftell(out);
    if (pos < 0 || (uint64_t)pos > UINT32_MAX) fatal("bundle offset overflow");
    return (uint32_t)pos;
}

static uint32_t put_string(const char *s)
{
    uint32_t pos = position();
    fputs(s, out);
    fputc(0, out);
    return pos;
}

static void word(uint32_t value)
{
    for (unsigned i = 0; i < 4; i++) fputc((value >> (8 * i)) & 255, out);
}

static uint32_t flush_index(void)
{
    uint32_t start = position();
    for (size_t i = 0; i < index_words.len; i++) word(index_words.items[i]);
    index_words.len = 0;
    return start;
}

static char *join(const char *dir, const char *name)
{
    size_t n = strlen(dir) + strlen(name) + 2;
    char *p = arena_alloc(&arena, n);
    snprintf(p, n, "%s/%s", dir, name);
    return p;
}

static char *contents(const char *path, size_t *len)
{
    uint64_t size;
    FILE *f = platform_open_regular(path, &size);
    if (!f || size >= SIZE_MAX)
        fatal("cannot read %s", path);
    char *s = malloc((size_t)size + 1);
    if (!s || fread(s, 1, (size_t)size, f) != size || fclose(f))
        fatal("cannot read %s", path);
    *len = (size_t)size;
    s[*len] = 0;
    return s;
}

static void bytes(const char *data, size_t n)
{
    fputs("{", out);
    if (!n) fputc('0', out);
    for (size_t i = 0; i < n; i++) {
        if (i % 32 == 0) fputc('\n', out);
        fprintf(out, "%u,", (unsigned char)data[i]);
    }
    fputs("};\n", out);
}

static void quoted(const char *s)
{
    fputc('"', out);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\' || c == '?') fprintf(out, "\\%c", c);
        else if (c < 32 || c >= 127) fprintf(out, "\\%03o", c);
        else fputc(c, out);
    }
    fputc('"', out);
}

static void add_blob(const char *name, const char *path)
{
    size_t len;
    char *data = contents(path, &len);
    hasher_str(&hash, name, strlen(name));
    hasher_u64(&hash, len);
    hasher_bytes(&hash, data, len);
    if (binary) {
        if (len > UINT32_MAX) fatal("bundle entry too large: %s", name);
        vec_push(&arena, &index_words, put_string(name));
        vec_push(&arena, &index_words, position());
        vec_push(&arena, &index_words, (uint32_t)len);
        if (fwrite(data, 1, len, out) != len) fatal("cannot write bundle entry %s", name);
    } else {
        fprintf(out, "static const uint8_t blob_%u[] = ", blobs.len);
        bytes(data, len);
    }
    free(data);
    vec_push(&arena, &blobs, ((Blob){name, len}));
}

static int cmp_path(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static bool ends_with(const char *s, const char *suffix)
{
    size_t sl = strlen(s), su = strlen(suffix);
    return sl >= su && strcmp(s + sl - su, suffix) == 0;
}

static void add_md_doc(const char *path, const char *mod, const char *name, const char *kind)
{
    vec_push(&arena, &dependencies, arena_strndup(&arena, path, strlen(path)));
    size_t len;
    char *data = contents(path, &len);
    size_t used = 0;
    for (size_t j = 0; j < len; j++) {
        if (data[j] == '\r' && data[j + 1] == '\n') continue;
        data[used++] = data[j];
    }
    data[used] = '\0';
    while (used > 0 && isspace((unsigned char)data[used - 1]))
        data[--used] = '\0';
    const char *title = "";
    if (strncmp(data, "# ", 2) == 0) {
        const char *nl = strchr(data, '\n');
        size_t tlen = nl ? (size_t)(nl - (data + 2)) : strlen(data + 2);
        title = arena_strndup(&arena, data + 2, tlen);
    }
    local_push(&docs, mod, name, kind, title, data);
    free(data);
}

static void collect_md_dir(const char *dir, const char *mod, const char *kind)
{
    PlatformDir *d = platform_dir_open(dir);
    if (!d) return;
    vec_push(&arena, &dependencies, arena_strndup(&arena, dir, strlen(dir)));
    Paths names = {0};
    const char *entry;
    while ((entry = platform_dir_read(d))) {
        if (ends_with(entry, ".md"))
            vec_push(&arena, &names, arena_strndup(&arena, entry, strlen(entry)));
    }
    platform_dir_close(d);
    if (names.len) qsort(names.items, names.len, sizeof *names.items, cmp_path);
    for (size_t i = 0; i < names.len; i++) {
        const char *fname = names.items[i];
        char *path = join(dir, fname);
        char *slug = arena_strndup(&arena, fname, strlen(fname) - 3);
        add_md_doc(path, mod, slug, kind);
    }
}

static void add_prelude_builtins(void)
{
    local_push(&docs, "std/prelude", "str", "type", "builtin type str",
               "UTF-8 validated, reference-counted immutable string.\n"
               "Prefer UTF-8 safe methods (chars, char_indices, cut, split, lines, fields,\n"
               "trim, starts_with, contains, replace) over byte indexing or slicing.\n"
               "Build strings with StringBuilder or fmt.str(...); there is no '+' on str.");
    local_push(&docs, "std/prelude", "bytes", "type", "builtin slice []u8",
               "Read-only byte slice methods (find, rfind, starts_with, ends_with, split, ...).\n"
               "Convert validated UTF-8 bytes to str with str.from_utf8(b) or str.from_utf8_owned(move list).");
    local_push(&docs, "std/prelude", "Error", "type", "builtin type Error",
               "Type-erased error value carrying the original error, context layers, and return trace.\n"
               "Convert any E: Format + Send explicitly with Error.from[E](e).");
    local_push(&docs, "std/prelude", "cstr", "type", "builtin type cstr",
               "NUL-terminated C string handle for C interop (see 'bhopc info c-interop').");
    local_push(&docs, "std/prelude", "integers", "type",
               "builtin integer types i8 i16 i32 i64 i128 u8 u16 u32 u64 u128 isize usize",
               "Two's complement integers; isize and usize are pointer-sized, and indexes and lengths are usize.\n"
               "+ - * trap on overflow (+% -% *% wrap); / and % trap on zero.\n"
               "Constants: T.MIN and T.MAX, the least and greatest value of T (i64.MAX).\n"
               "Bit methods on every integer type T (spec 3.2; none traps):\n"
               "  x.count_ones() u32        the number of 1 bits (popcount)\n"
               "  x.leading_zeros() u32     0 bits above the highest 1 bit; the bit width for 0\n"
               "  x.trailing_zeros() u32    0 bits below the lowest 1 bit; the bit width for 0\n"
               "  x.rotate_left(n: u32) T   bits rotated toward the high end by n % width\n"
               "  x.rotate_right(n: u32) T  bits rotated toward the low end by n % width\n"
               "  x.swap_bytes() T          the bytes in reverse order\n"
               "Bytes: x.to_le_bytes() and T.from_le_bytes(b), also _be_ and _ne_ (see byte_order).\n"
               "Text: parse_int[T](s.as_bytes(), base) and the {} {:x} {:b} placeholders (see formatting).");
    local_push(&docs, "std/prelude", "byte_order", "fn",
               "T.to_le_bytes / to_be_bytes / to_ne_bytes / from_le_bytes / from_be_bytes / from_ne_bytes",
               "Endians conversions available on every integer (i8..i128, u8..u128, isize, usize)\n"
               "and float (f16, bf16, f32, f64) type, returning or taking [sizeof(T)]u8.");
}

static void collect(const char *dir, const char *prefix)
{
    vec_push(&arena, &dependencies, arena_strndup(&arena, dir, strlen(dir)));
    PlatformDir *d = platform_dir_open(dir);
    if (!d) fatal("cannot list %s", dir);
    Paths names = {0};
    const char *entry;
    while ((entry = platform_dir_read(d))) {
        if (strcmp(entry, ".") && strcmp(entry, ".."))
            vec_push(&arena, &names, arena_strndup(&arena, entry, strlen(entry)));
    }
    platform_dir_close(d);
    if (names.len) qsort(names.items, names.len, sizeof *names.items, cmp_path);
    for (size_t i = 0; i < names.len; i++) {
        const char *name = names.items[i], *ext = strrchr(name, '.');
        char *path = join(dir, name);
        PlatformFileKind kind = platform_entry_kind(path);
        if (kind == PLATFORM_DIRECTORY) {
            if (strcmp(prefix, "runtime") && strcmp(name, "testdata"))
                collect(path, join(prefix, name));
            continue;
        }
        if (kind != PLATFORM_FILE) continue;
        if (!ext || (strcmp(ext, ".c") && strcmp(ext, ".h") && strcmp(ext, ".bhop") &&
            strcmp(ext, ".m") && strcmp(ext, ".metal") && strcmp(ext, ".wgsl") &&
            strcmp(ext, ".glsl") && strcmp(name, "bhop.manifest") && strcmp(name, "native.manifest")))
            continue;
        vec_push(&arena, &dependencies, path);
        add_blob(join(prefix, name), path);
        const char *slash = strchr(prefix, '/');
        bool skip_doc = ends_with(name, "_test.bhop") ||
                        (strcmp(prefix, "std/prelude") == 0 && strcmp(name, "byte_order.bhop") == 0);
        if (!strcmp(ext, ".bhop") && slash && !strchr(slash + 1, '/') && !skip_doc &&
            !scan_kee_file(&docs, prefix, path))
            fatal("cannot scan %s", path);
    }
}

static void guides(char *s)
{
    bool fence = false;
    char *section = NULL, *title = NULL;
    for (char *p = s; ; ) {
        char *end = strchr(p, '\n');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        bool heading = !fence && (!strncmp(p, "## ", 3) || !strncmp(p, "### ", 4));
        if ((heading || !*p) && section) {
            char *tail = p;
            while (tail > section && isspace((unsigned char)tail[-1])) tail--;
            local_push(&docs, "cheatsheet", title, "guide", "",
                       arena_strndup(&arena, section, (size_t)(tail - section)));
        }
        if (!*p) break;
        if (heading) {
            section = p;
            char *t = strchr(p, ' ') + 1;
            title = arena_strndup(&arena, t, len - (size_t)(t - p));
        }
        if (!strncmp(p, "\x60\x60\x60", 3)) fence = !fence;
        p = end ? end + 1 : p + len;
    }
}

static void write_docs(void)
{
    for (size_t i = 0; i < docs.len; i++) {
        if (strlen(docs.items[i].doc) <= 200) continue;
        fprintf(out, "static const char doc_%zu[] = ", i);
        bytes(docs.items[i].doc, strlen(docs.items[i].doc) + 1);
    }
    fputs("const BhopDocEntry bhop_doc_entries[] = {\n", out);
    for (size_t i = 0; i < docs.len; i++) {
        BhopDocEntry *d = &docs.items[i];
        fputc('{', out);
        quoted(d->module); fputc(',', out);
        quoted(d->name); fputc(',', out);
        quoted(d->kind); fputc(',', out);
        quoted(d->signature); fputc(',', out);
        if (strlen(d->doc) > 200) fprintf(out, "doc_%zu", i);
        else quoted(d->doc);
        fputs("},\n", out);
    }
    fprintf(out, "};\nconst size_t bhop_doc_entry_count = %zu;\n", docs.len);
    local_free(&docs);
}

static void make_path(FILE *f, const char *s)
{
    for (; *s; s++) {
        if (*s == '$') fputc('$', f);
        if (*s == '#' || *s == ' ' || *s == '\t') fputc('\\', f);
        fputc(*s, f);
    }
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--binary")) { binary = true; argv++; argc--; }
    if (argc < 5) fatal("expected output, dependencies, archive and notices");
    out = platform_open_write(argv[1]);
    if (!out) fatal("cannot write %s", argv[1]);
    if (!binary) fputs("/* Generated by embed_bundle. */\n#include \"bundle.h\"\n", out);
    size_t n;
    char *sheet = contents("../CHEATSHEET.md", &n);
    size_t used = 0;
    for (size_t i = 0; i < n; i++) {
        if (sheet[i] == '\r' && sheet[i + 1] == '\n') continue;
        sheet[used++] = sheet[i];
    }
    sheet[used] = 0;
    if (binary) put_string(sheet); // Always at offset zero.
    else {
        fputs("const char bhop_cheatsheet_text[] = ", out);
        bytes(sheet, used + 1);
    }
    guides(sheet);
    free(sheet);
    add_md_doc("../docs/tutorial.md", "tutorial", "tutorial", "tutorial");
    collect_md_dir("../docs/info", "topic", "topic");
    collect_md_dir("../spec", "spec", "spec");
    add_prelude_builtins();

    hasher_init(&hash, 0);
    collect("../lib/std", "std");
    collect("../lib/runtime", "lib_runtime");
    collect("../runtime", "runtime");
    add_blob("runtime/libbhop_rt.a", argv[3]);
    collect("../pkg", "pkg");
    static const char *const nvim_files[] = {
        "ftdetect/bhop.vim",
        "ftplugin/bhop.vim",
        "syntax/bhop.vim",
    };
    for (size_t i = 0; i < sizeof nvim_files / sizeof nvim_files[0]; i++) {
        char *src = join("../tools/nvim", nvim_files[i]);
        vec_push(&arena, &dependencies, src);
        add_blob(join("editor/nvim", nvim_files[i]), src);
    }
    static const char *const vscode_files[] = {
        "package.json",
        "language-configuration.json",
        "extension.js",
        "syntaxes/bhop.tmLanguage.json",
    };
    for (size_t i = 0; i < sizeof vscode_files / sizeof vscode_files[0]; i++) {
        char *src = join("../tools/vscode", vscode_files[i]);
        vec_push(&arena, &dependencies, src);
        add_blob(join("editor/vscode", vscode_files[i]), src);
    }
    static const char *const debug_files[] = {
        "bhop_lldb.py",
        "bhop_gdb.py",
    };
    for (size_t i = 0; i < sizeof debug_files / sizeof debug_files[0]; i++) {
        char *src = join("../tools/debug", debug_files[i]);
        vec_push(&arena, &dependencies, src);
        add_blob(join("debug", debug_files[i]), src);
    }
    // Only the legacy C driver launches Python. The self-hosted binary
    // compiles pkg/compiler/derive directly into its command line.
    if (!binary) {
        char *dsrc = join("../tools/derive", "derive.py");
        vec_push(&arena, &dependencies, dsrc);
        add_blob("tools/derive.py", dsrc);
    }
    char id[33];
    hash_hex(hasher_done(&hash), id);
    char *notices = NULL;
    size_t count = 0;
    FILE *nf = platform_capture_open(&notices, &count);
    if (!nf) fatal("cannot assemble notices");
    fputs("License notices for the BunnyHopper runtime and bundled libraries.", nf);
    for (int i = 4; i < argc; i++) {
        char *data = contents(argv[i], &n);
        fprintf(nf, "\n\n--- %s ---\n\n", !strncmp(argv[i], "../", 3) ? argv[i]+3 : argv[i]);
        fwrite(data, 1, n, nf);
        free(data);
    }
    fputc('\n', nf);
    if (!platform_capture_finish(nf, &notices, &count)) fatal("cannot assemble notices");
    if (binary) {
        uint32_t entries = flush_index();
        for (size_t i = 0; i < docs.len; i++) {
            BhopDocEntry *d = &docs.items[i];
            vec_push(&arena, &index_words, put_string(d->module));
            vec_push(&arena, &index_words, put_string(d->name));
            vec_push(&arena, &index_words, put_string(d->kind));
            vec_push(&arena, &index_words, put_string(d->signature));
            vec_push(&arena, &index_words, put_string(d->doc));
        }
        uint32_t doc_table = flush_index();
        uint32_t id_pos = put_string(id);
        uint32_t notices_pos = put_string(notices);
        word(entries); word(blobs.len); word(doc_table); word(docs.len);
        word(id_pos); word(notices_pos);
        local_free(&docs);
    } else {
        fprintf(out, "const char bhop_bundle_id[] = \"%s\";\n", id);
        fputs("const BhopBundleEntry bhop_bundle_entries[] = {\n", out);
        for (size_t i = 0; i < blobs.len; i++) {
            fputc('{', out);
            quoted(blobs.items[i].path);
            fprintf(out, ",blob_%zu,%zu},\n", i, blobs.items[i].len);
        }
        fprintf(out, "};\nconst size_t bhop_bundle_entry_count = %u;\n", blobs.len);
        write_docs();

        fputs("const char bhop_runtime_notices_text[] = ", out);
        bytes(notices, count + 1);
        fputs("\nconst char *bhop_bundle_get_id(void) { return bhop_bundle_id; }\n"
              "size_t bhop_bundle_get_entry_count(void) { return bhop_bundle_entry_count; }\n"
              "const char *bhop_bundle_get_entry_path(size_t i) { return i < bhop_bundle_entry_count ? bhop_bundle_entries[i].path : \"\"; }\n"
              "const uint8_t *bhop_bundle_get_entry_data(size_t i) { return i < bhop_bundle_entry_count ? bhop_bundle_entries[i].data : NULL; }\n"
              "size_t bhop_bundle_get_entry_len(size_t i) { return i < bhop_bundle_entry_count ? bhop_bundle_entries[i].len : 0; }\n"
              "const char *bhop_bundle_get_cheatsheet(void) { return bhop_cheatsheet_text; }\n"
              "const char *bhop_bundle_get_runtime_notices(void) { return bhop_runtime_notices_text; }\n"
              "size_t bhop_bundle_get_doc_count(void) { return bhop_doc_entry_count; }\n"
              "const char *bhop_bundle_get_doc_module(size_t i) { return i < bhop_doc_entry_count ? bhop_doc_entries[i].module : \"\"; }\n"
              "const char *bhop_bundle_get_doc_name(size_t i) { return i < bhop_doc_entry_count ? bhop_doc_entries[i].name : \"\"; }\n"
              "const char *bhop_bundle_get_doc_kind(size_t i) { return i < bhop_doc_entry_count ? bhop_doc_entries[i].kind : \"\"; }\n"
              "const char *bhop_bundle_get_doc_signature(size_t i) { return i < bhop_doc_entry_count ? bhop_doc_entries[i].signature : \"\"; }\n"
              "const char *bhop_bundle_get_doc_text(size_t i) { return i < bhop_doc_entry_count ? bhop_doc_entries[i].doc : \"\"; }\n", out);
    }
    free(notices);
    if (ferror(out) || fclose(out)) fatal("cannot finish %s", argv[1]);

    /* Directory prerequisites detect additions and removals. Empty rules let
     * Make re-run discovery even when a previously listed input was removed. */
    char *rules = NULL;
    size_t rules_len = 0;
    FILE *dep = platform_capture_open(&rules, &rules_len);
    if (!dep) fatal("cannot write %s", argv[2]);
    for (size_t i = 0; i < dependencies.len; i++) {
        make_path(dep, argv[1]); fputs(": ", dep);
        make_path(dep, dependencies.items[i]); fputc('\n', dep);
        make_path(dep, dependencies.items[i]); fputs(":\n", dep);
    }
    if (!platform_capture_finish(dep, &rules, &rules_len) ||
        !platform_write_atomic(argv[2], rules, rules_len, NULL, 0, PLATFORM_WRITE_DATA))
        fatal("cannot finish %s", argv[2]);
    free(rules);
    arena_release(&arena);
    return 0;
}
