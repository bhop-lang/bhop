#include "base.h"
#include "bundle.h"
#include "info_scan.h"
#include "platform.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int ascii_lower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

static bool ci_eq(const char *a, const char *b)
{
    while (*a && *b) {
        if (ascii_lower((unsigned char)*a) != ascii_lower((unsigned char)*b))
            return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool ci_starts_with(const char *s, const char *prefix)
{
    while (*prefix) {
        if (!*s || ascii_lower((unsigned char)*s) != ascii_lower((unsigned char)*prefix))
            return false;
        s++;
        prefix++;
    }
    return true;
}

static bool ci_contains(const char *hay, const char *needle)
{
    if (!*needle)
        return true;
    size_t nlen = strlen(needle);
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < nlen && hay[i] &&
               ascii_lower((unsigned char)hay[i]) == ascii_lower((unsigned char)needle[i]))
            i++;
        if (i == nlen)
            return true;
    }
    return false;
}

/* Short module name: "pkg/http" -> "http", "std/io" -> "io". */
static const char *short_mod(const char *mod)
{
    const char *slash = strrchr(mod, '/');
    return slash ? slash + 1 : mod;
}

/* Bounded Levenshtein edit distance (case-insensitive) for fuzzy suggestions. */
static int edit_distance(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    if (la > 64) la = 64;
    if (lb > 64) lb = 64;
    int prev[65], curr[65];
    for (size_t j = 0; j <= lb; j++)
        prev[j] = (int)j;
    for (size_t i = 1; i <= la; i++) {
        curr[0] = (int)i;
        int ca = ascii_lower((unsigned char)a[i - 1]);
        for (size_t j = 1; j <= lb; j++) {
            int cb = ascii_lower((unsigned char)b[j - 1]);
            int cost = (ca == cb) ? 0 : 1;
            int del = prev[j] + 1;
            int ins = curr[j - 1] + 1;
            int sub = prev[j - 1] + cost;
            int m = del < ins ? del : ins;
            curr[j] = sub < m ? sub : m;
        }
        memcpy(prev, curr, (lb + 1) * sizeof(int));
    }
    return prev[lb];
}

/* ---- Local module doc scanning (from bhop.manifest `info-root` or `--in`) ---- */


static bool skip_dir_name(const char *name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
           strcmp(name, ".git") == 0 || strcmp(name, ".worktrees") == 0 ||
           strcmp(name, "build") == 0 || strcmp(name, "testdata") == 0 ||
           strcmp(name, ".bhop-cache") == 0;
}

static void scan_dir_tree(LocalDocs *ld, const char *dir_path, const char *mod_prefix, int depth)
{
    if (depth > 6 || ld->files_scanned >= 512)
        return;
    PlatformDir *d = platform_dir_open(dir_path);
    if (!d)
        return;
    const char *entry;
    while ((entry = platform_dir_read(d)) != NULL && ld->files_scanned < 512) {
        if (skip_dir_name(entry))
            continue;
        char full[4096];
        int n = snprintf(full, sizeof full, "%s/%s", dir_path, entry);
        if (n <= 0 || (size_t)n >= sizeof full)
            continue;
        PlatformFileKind kind = platform_file_kind(full);
        if (kind == PLATFORM_DIRECTORY) {
            char next_mod[512];
            if (mod_prefix && *mod_prefix && strcmp(mod_prefix, ".") != 0)
                snprintf(next_mod, sizeof next_mod, "%s/%s", mod_prefix, entry);
            else
                snprintf(next_mod, sizeof next_mod, "%s", entry);
            scan_dir_tree(ld, full, next_mod, depth + 1);
        } else if (kind == PLATFORM_FILE) {
            size_t fnlen = strlen(entry);
            if (fnlen > 5 && strcmp(entry + fnlen - 5, ".bhop") == 0) {
                ld->files_scanned++;
                const char *mname = (mod_prefix && *mod_prefix) ? mod_prefix : "local";
                scan_kee_file(ld, mname, full);
            }
        }
    }
    platform_dir_close(d);
}

/* Walks up from CWD (up to 6 levels) looking for `bhop.manifest` and scans any
 * declared `info-root <relpath>` directories. */
static void load_manifest_local_docs(LocalDocs *ld)
{
    char cur[4096];
    if (!platform_real_path(".", cur, sizeof cur))
        return;
    for (int up = 0; up < 6; up++) {
        char mpath[4200];
        snprintf(mpath, sizeof mpath, "%s/bhop.manifest", cur);
        FILE *f = platform_open_read(mpath);
        if (f) {
            char line[1024];
            while (fgets(line, sizeof line, f)) {
                size_t len = strlen(line);
                while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
                    line[--len] = '\0';
                const char *s = info_skip_ws(line);
                if (*s == '\0' || *s == '#')
                    continue;
                if (strncmp(s, "info-root", 9) == 0 && (s[9] == ' ' || s[9] == '\t')) {
                    const char *arg = info_skip_ws(s + 9);
                    if (!*arg)
                        continue;
                    char target[4200];
                    if (platform_path_rooted(arg))
                        snprintf(target, sizeof target, "%s", arg);
                    else
                        snprintf(target, sizeof target, "%s/%s", cur, arg);
                    scan_dir_tree(ld, target, arg, 0);
                }
            }
            fclose(f);
            return;
        }
        char parent[4200];
        snprintf(parent, sizeof parent, "%s/..", cur);
        char resolved[sizeof cur];
        if (!platform_real_path(parent, resolved, sizeof resolved) || !strcmp(cur, resolved))
            break;
        strcpy(cur, resolved);
    }
}

/* ---- Unified view over built-in + local doc entries ---- */

static size_t total_docs(const LocalDocs *ld)
{
    return bhop_doc_entry_count + ld->len;
}

static const BhopDocEntry *doc_at(const LocalDocs *ld, size_t idx)
{
    if (idx < bhop_doc_entry_count)
        return &bhop_doc_entries[idx];
    return &ld->items[idx - bhop_doc_entry_count];
}

static void print_first_line(const char *doc)
{
    if (!doc || !*doc || *doc == '\n')
        return;
    const char *nl = strchr(doc, '\n');
    if (nl)
        printf("    %.*s\n", (int)(nl - doc), doc);
    else
        printf("    %s\n", doc);
}

static void print_entry_full(const BhopDocEntry *e)
{
    if (strcmp(e->kind, "guide") == 0 || strcmp(e->kind, "topic") == 0 ||
        strcmp(e->kind, "tutorial") == 0 || strcmp(e->kind, "spec") == 0) {
        printf("%s\n", e->doc);
        return;
    }
    printf("[%s] %s\n", e->module, e->signature);
    if (e->doc && *e->doc) {
        const char *p = e->doc;
        if (*p == '\n')
            p++;
        while (*p) {
            const char *nl = strchr(p, '\n');
            if (nl) {
                printf("  %.*s\n", (int)(nl - p), p);
                p = nl + 1;
            } else {
                printf("  %s\n", p);
                break;
            }
        }
    }
}

static void print_module_list(const char *prefix)
{
    size_t col = 0;
    for (size_t i = 0; i < bhop_doc_entry_count; i++) {
        const char *m = bhop_doc_entries[i].module;
        if (strncmp(m, prefix, strlen(prefix)) != 0)
            continue;
        bool seen = false;
        for (size_t j = 0; j < i; j++) {
            if (strcmp(bhop_doc_entries[j].module, m) == 0) {
                seen = true;
                break;
            }
        }
        if (seen)
            continue;
        if (col == 0)
            printf(" ");
        printf(" %-16s", m);
        col++;
        if (col == 4) {
            printf("\n");
            col = 0;
        }
    }
    if (col != 0)
        printf("\n");
}

static void print_overview(const LocalDocs *ld)
{
    printf("usage: bhopc info [--in <dir>] [--search] <topic>\n\n");
    printf("Start here:\n");
    printf("  bhopc info tutorial          Brief walkthrough of idiomatic BunnyHopper\n");
    printf("  bhopc info cheatsheet        Quick-reference syntax, idioms, and mistakes\n");
    printf("  bhopc info spec              Language specification overview and chapter index\n");
    printf("  bhopc info spec <chapter>    Read a spec chapter (e.g. 'spec 07-memory', 'spec grammar')\n\n");
    printf("API & search:\n");
    printf("  bhopc info <module>          Module summary (e.g. 'std/fs', 'pkg/http')\n");
    printf("  bhopc info <Type>            Type, fields/variants, and methods (e.g. 'str', 'fs.Options')\n");
    printf("  bhopc info --search <term>   Search names, signatures, and docs\n");
    printf("  bhopc info --in <dir> <q>    Include local modules (or set 'info-root' in bhop.manifest)\n\n");

    printf("Cheatsheet sections:\n ");
    for (size_t i = 0; i < bhop_doc_entry_count; i++) {
        if (strcmp(bhop_doc_entries[i].kind, "guide") == 0)
            printf(" \"%s\"", bhop_doc_entries[i].name);
    }
    printf("\n\nReference topics:\n");
    for (size_t i = 0; i < bhop_doc_entry_count; i++) {
        if (strcmp(bhop_doc_entries[i].kind, "topic") == 0) {
            printf("  %-14s %s\n", bhop_doc_entries[i].name, bhop_doc_entries[i].signature);
        }
    }
    printf("\nStandard library:\n");
    print_module_list("std/");
    printf("\nBundled packages:\n");
    print_module_list("pkg/");
    if (ld->len > 0) {
        printf("\nLocal modules:\n");
        const char *last_mod = NULL;
        for (size_t i = 0; i < ld->len; i++) {
            const char *m = ld->items[i].module;
            if (!last_mod || strcmp(last_mod, m) != 0) {
                printf("  %s\n", m);
                last_mod = m;
            }
        }
    }
}

static void print_spec_chapters(FILE *stream)
{
    for (size_t i = 0; i < bhop_doc_entry_count; i++) {
        const BhopDocEntry *e = &bhop_doc_entries[i];
        if (strcmp(e->kind, "spec") != 0 || ci_eq(e->name, "README"))
            continue;
        fprintf(stream, "  %-16s %s\n", e->name, e->signature);
    }
}

static int handle_spec_query(const char *chapter)
{
    if (!chapter || !*chapter) {
        for (size_t i = 0; i < bhop_doc_entry_count; i++) {
            const BhopDocEntry *e = &bhop_doc_entries[i];
            if (strcmp(e->kind, "spec") == 0 && ci_eq(e->name, "README")) {
                printf("%s\n\n", e->doc);
                break;
            }
        }
        printf("Chapters (run 'bhopc info spec <chapter>'):\n");
        print_spec_chapters(stdout);
        return 0;
    }

    /* Normalize single-digit chapter numbers like "7" -> "07". */
    char padded[16] = { 0 };
    if (chapter[0] >= '0' && chapter[0] <= '9' && chapter[1] == '\0')
        snprintf(padded, sizeof padded, "0%c", chapter[0]);

    /* 1. Exact slug, numeric/appendix prefix before '-', or short name after '-'. */
    for (size_t i = 0; i < bhop_doc_entry_count; i++) {
        const BhopDocEntry *e = &bhop_doc_entries[i];
        if (strcmp(e->kind, "spec") != 0 || ci_eq(e->name, "README"))
            continue;
        if (ci_eq(e->name, chapter)) {
            printf("%s\n", e->doc);
            return 0;
        }
        const char *dash = strchr(e->name, '-');
        if (dash) {
            char prefix[32];
            size_t plen = (size_t)(dash - e->name);
            if (plen >= sizeof prefix) plen = sizeof prefix - 1;
            memcpy(prefix, e->name, plen);
            prefix[plen] = '\0';
            if (ci_eq(prefix, chapter) || (padded[0] && ci_eq(prefix, padded)) ||
                ci_eq(dash + 1, chapter)) {
                printf("%s\n", e->doc);
                return 0;
            }
        }
    }

    /* 2. Substring match on chapter slug or title. */
    size_t matches[32];
    size_t mcount = 0;
    for (size_t i = 0; i < bhop_doc_entry_count && mcount < 32; i++) {
        const BhopDocEntry *e = &bhop_doc_entries[i];
        if (strcmp(e->kind, "spec") != 0 || ci_eq(e->name, "README"))
            continue;
        if (ci_contains(e->name, chapter) || ci_contains(e->signature, chapter))
            matches[mcount++] = i;
    }
    if (mcount == 1) {
        printf("%s\n", bhop_doc_entries[matches[0]].doc);
        return 0;
    }
    if (mcount > 1) {
        printf("Multiple spec chapters match '%s':\n", chapter);
        for (size_t k = 0; k < mcount; k++) {
            const BhopDocEntry *e = &bhop_doc_entries[matches[k]];
            printf("  %-16s %s\n", e->name, e->signature);
        }
        return 0;
    }

    fprintf(stderr, "no spec chapter matching '%s'; available chapters:\n", chapter);
    print_spec_chapters(stderr);
    return 1;
}

static bool try_print_module(const LocalDocs *ld, const char *query)
{
    size_t n = total_docs(ld);
    const char *matched_mod = NULL;
    for (size_t i = 0; i < n; i++) {
        const char *m = doc_at(ld, i)->module;
        if (strcmp(m, "cheatsheet") == 0 || strcmp(m, "topic") == 0 ||
            strcmp(m, "spec") == 0 || strcmp(m, "tutorial") == 0)
            continue;
        if (ci_eq(m, query) || ci_eq(short_mod(m), query)) {
            matched_mod = m;
            break;
        }
    }
    if (!matched_mod)
        return false;

    printf("module %s\n\n", matched_mod);
    for (size_t i = 0; i < n; i++) {
        const BhopDocEntry *e = doc_at(ld, i);
        if (strcmp(e->module, matched_mod) != 0)
            continue;
        printf("  %s\n", e->signature);
        print_first_line(e->doc);
    }
    return true;
}

static bool entry_matches_alias(const BhopDocEntry *e, const char *query)
{
    if (!e->doc || !*e->doc)
        return false;
    const char *p = e->doc;
    while (*p) {
        const char *nl = strchr(p, '\n');
        const char *lend = nl ? nl : p + strlen(p);
        if ((size_t)(lend - p) > 9 && strncmp(p, "Aliases: ", 9) == 0) {
            const char *cur = p + 9;
            const char *dot = strchr(e->name, '.');
            bool is_type = (strcmp(e->kind, "enum") == 0 || strcmp(e->kind, "struct") == 0);
            while (cur < lend) {
                while (cur < lend && (*cur == ' ' || *cur == '\t'))
                    cur++;
                if (cur >= lend)
                    break;
                const char *comma = memchr(cur, ',', (size_t)(lend - cur));
                const char *aend = comma ? comma : lend;
                while (aend > cur && (aend[-1] == ' ' || aend[-1] == '\t'))
                    aend--;
                size_t alen = (size_t)(aend - cur);
                if (alen > 0 && alen < 128) {
                    char alias[128];
                    memcpy(alias, cur, alen);
                    alias[alen] = '\0';
                    if (ci_eq(alias, query))
                        return true;
                    char qual[256];
                    if (dot) {
                        size_t olen = (size_t)(dot - e->name);
                        snprintf(qual, sizeof qual, "%.*s.%s", (int)olen, e->name, alias);
                        if (ci_eq(qual, query))
                            return true;
                        snprintf(qual, sizeof qual, "%s.%.*s.%s", short_mod(e->module), (int)olen, e->name, alias);
                        if (ci_eq(qual, query))
                            return true;
                        snprintf(qual, sizeof qual, "%s.%.*s.%s", e->module, (int)olen, e->name, alias);
                        if (ci_eq(qual, query))
                            return true;
                    } else if (is_type) {
                        snprintf(qual, sizeof qual, "%s.%s", e->name, alias);
                        if (ci_eq(qual, query))
                            return true;
                        snprintf(qual, sizeof qual, "%s.%s.%s", short_mod(e->module), e->name, alias);
                        if (ci_eq(qual, query))
                            return true;
                        snprintf(qual, sizeof qual, "%s.%s.%s", e->module, e->name, alias);
                        if (ci_eq(qual, query))
                            return true;
                    } else {
                        snprintf(qual, sizeof qual, "%s.%s", short_mod(e->module), alias);
                        if (ci_eq(qual, query))
                            return true;
                        snprintf(qual, sizeof qual, "%s.%s", e->module, alias);
                        if (ci_eq(qual, query))
                            return true;
                    }
                }
                cur = comma ? comma + 1 : lend;
            }
        }
        p = nl ? nl + 1 : lend;
    }
    return false;
}

static bool entry_matches_exact(const BhopDocEntry *e, const char *query)
{
    if (ci_eq(e->name, query))
        return true;
    char qual1[256], qual2[256];
    snprintf(qual1, sizeof qual1, "%s.%s", e->module, e->name);
    snprintf(qual2, sizeof qual2, "%s.%s", short_mod(e->module), e->name);
    if (ci_eq(qual1, query) || ci_eq(qual2, query))
        return true;
    return entry_matches_alias(e, query);
}

static void print_methods_of(const LocalDocs *ld, const BhopDocEntry *type_entry)
{
    char prefix[256];
    snprintf(prefix, sizeof prefix, "%s.", type_entry->name);
    bool header = false;
    size_t n = total_docs(ld);
    for (size_t i = 0; i < n; i++) {
        const BhopDocEntry *e = doc_at(ld, i);
        if (strcmp(e->module, type_entry->module) != 0)
            continue;
        if (ci_starts_with(e->name, prefix)) {
            if (!header) {
                printf("\nMethods:\n");
                header = true;
            }
            printf("  %s\n", e->signature);
            print_first_line(e->doc);
        }
    }
}

typedef struct ScoredIdx {
    size_t idx;
    int score;
} ScoredIdx;

static int cmp_scored(const void *a, const void *b)
{
    const ScoredIdx *x = (const ScoredIdx *)a;
    const ScoredIdx *y = (const ScoredIdx *)b;
    if (x->score != y->score)
        return x->score - y->score;
    return (x->idx > y->idx) - (x->idx < y->idx);
}

static bool run_text_search(const LocalDocs *ld, const char *query)
{
    size_t n = total_docs(ld);
    ScoredIdx *hits = malloc((n + 1) * sizeof *hits);
    if (!hits)
        return false;
    size_t count = 0;
    for (size_t i = 0; i < n; i++) {
        const BhopDocEntry *e = doc_at(ld, i);
        char qual[256];
        snprintf(qual, sizeof qual, "%s.%s", short_mod(e->module), e->name);
        bool is_spec = (strcmp(e->kind, "spec") == 0);
        int score = -1;
        if (!is_spec && (ci_eq(e->name, query) || ci_eq(qual, query) || entry_matches_alias(e, query)))
            score = 0;
        else if (!is_spec && (ci_contains(e->name, query) || ci_contains(qual, query)))
            score = (strcmp(e->kind, "guide") == 0 || strcmp(e->kind, "topic") == 0 ||
                     strcmp(e->kind, "tutorial") == 0) ? 1 : 2;
        else if (!is_spec && e->signature && ci_contains(e->signature, query))
            score = 3;
        else if (e->doc && ci_contains(e->doc, query))
            score = is_spec ? 6
                  : (strcmp(e->kind, "guide") == 0 || strcmp(e->kind, "topic") == 0 ||
                     strcmp(e->kind, "tutorial") == 0) ? 4 : 5;
        else if (is_spec && (ci_contains(e->name, query) || ci_contains(e->signature, query)))
            score = 6;
        if (score >= 0) {
            hits[count].idx = i;
            hits[count].score = score;
            count++;
        }
    }
    if (count == 0) {
        free(hits);
        return false;
    }
    qsort(hits, count, sizeof *hits, cmp_scored);
    printf("Matches for '%s' (%zu):\n", query, count);
    size_t lim = count < 25 ? count : 25;
    for (size_t k = 0; k < lim; k++) {
        const BhopDocEntry *e = doc_at(ld, hits[k].idx);
        if (strcmp(e->kind, "guide") == 0) {
            printf("  [cheatsheet] %s\n", e->name);
        } else if (strcmp(e->kind, "topic") == 0) {
            printf("  [topic] %s — %s\n", e->name, e->signature);
        } else if (strcmp(e->kind, "tutorial") == 0) {
            printf("  [tutorial] %s\n", e->signature);
        } else if (strcmp(e->kind, "spec") == 0) {
            if (!ci_eq(e->name, "README"))
                printf("  [spec %s] %s\n", e->name, e->signature);
            else
                printf("  [spec] %s\n", e->signature);
        } else {
            printf("  [%s] %s\n", e->module, e->signature);
            print_first_line(e->doc);
        }
    }
    if (count > lim)
        printf("  ... and %zu more; narrow your query\n", count - lim);
    free(hits);
    return true;
}

int bhopc_info(int argc, char **argv)
{
    LocalDocs ld = { 0 };
    const char *explicit_in = NULL;
    bool search_mode = false;
    bool help_mode = false;
    char query[512];
    query[0] = '\0';

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            help_mode = true;
            continue;
        }
        if (strcmp(argv[i], "--search") == 0 || strcmp(argv[i], "-s") == 0) {
            search_mode = true;
            continue;
        }
        if (strcmp(argv[i], "--in") == 0 && i + 1 < argc) {
            explicit_in = argv[++i];
            continue;
        }
        if (strncmp(argv[i], "--in=", 5) == 0 && argv[i][5]) {
            explicit_in = argv[i] + 5;
            continue;
        }
        if (query[0] && strlen(query) + 1 < sizeof query)
            strcat(query, " ");
        strncat(query, argv[i], sizeof query - strlen(query) - 1);
    }

    if (explicit_in)
        scan_dir_tree(&ld, explicit_in, explicit_in, 0);
    else
        load_manifest_local_docs(&ld);

    if (help_mode || !query[0]) {
        print_overview(&ld);
        local_free(&ld);
        return 0;
    }

    if (search_mode) {
        bool found = run_text_search(&ld, query);
        if (!found)
            fprintf(stderr, "no matches for '%s'\n", query);
        local_free(&ld);
        return found ? 0 : 1;
    }

    if (ci_eq(query, "cheatsheet") || ci_eq(query, "cheat")) {
        fputs(bhop_cheatsheet_text, stdout);
        local_free(&ld);
        return 0;
    }

    if (ci_eq(query, "spec")) {
        int rc = handle_spec_query(NULL);
        local_free(&ld);
        return rc;
    }
    if (ci_starts_with(query, "spec ") || ci_starts_with(query, "spec/")) {
        const char *chap = info_skip_ws(query + 5);
        int rc = handle_spec_query(chap);
        local_free(&ld);
        return rc;
    }

    /* The integer types share one entry: `bhopc info u64` shows it. */
    static const char *const integer_types[] = {
        "i8", "i16", "i32", "i64", "i128", "u8", "u16", "u32", "u64", "u128", "isize", "usize",
    };
    for (size_t i = 0; i < sizeof integer_types / sizeof *integer_types; i++) {
        if (ci_eq(query, integer_types[i])) {
            strcpy(query, "integers");
            break;
        }
    }

    /* 1. Exact module match (e.g. `pkg/http`, `std/io`, `http`, `io`, or local module). */
    if (try_print_module(&ld, query)) {
        local_free(&ld);
        return 0;
    }

    size_t n = total_docs(&ld);

    /* 2. Exact symbol, topic, tutorial, or cheatsheet section match (spec is namespaced under 'spec <chapter>'). */
    size_t exact_count = 0;
    for (size_t i = 0; i < n; i++) {
        const BhopDocEntry *e = doc_at(&ld, i);
        if (strcmp(e->kind, "spec") == 0)
            continue;
        if (entry_matches_exact(e, query)) {
            if (exact_count > 0)
                printf("\n");
            print_entry_full(e);
            if (strcmp(e->kind, "struct") == 0 ||
                strcmp(e->kind, "enum") == 0 ||
                strcmp(e->kind, "interface") == 0 ||
                strcmp(e->kind, "type") == 0) {
                print_methods_of(&ld, e);
            }
            exact_count++;
        }
    }
    if (exact_count > 0) {
        local_free(&ld);
        return 0;
    }

    /* 3. Substring match on name or qualified name (excluding spec chapters). */
    size_t sub_matches[32];
    size_t sub_count = 0;
    for (size_t i = 0; i < n && sub_count < 32; i++) {
        const BhopDocEntry *e = doc_at(&ld, i);
        if (strcmp(e->kind, "spec") == 0)
            continue;
        char qual[256];
        snprintf(qual, sizeof qual, "%s.%s", short_mod(e->module), e->name);
        if (ci_contains(e->name, query) || ci_contains(qual, query))
            sub_matches[sub_count++] = i;
    }
    if (sub_count > 0 && sub_count <= 6) {
        for (size_t k = 0; k < sub_count; k++) {
            if (k > 0)
                printf("\n");
            print_entry_full(doc_at(&ld, sub_matches[k]));
        }
        local_free(&ld);
        return 0;
    }
    if (sub_count > 6) {
        printf("Multiple matches for '%s':\n", query);
        size_t lim = sub_count < 15 ? sub_count : 15;
        for (size_t k = 0; k < lim; k++) {
            const BhopDocEntry *e = doc_at(&ld, sub_matches[k]);
            printf("  [%s] %s (%s)\n", e->module, e->name, e->kind);
        }
        if (sub_count > lim)
            printf("  ... and more; narrow your query (e.g. 'pkg/http.Router')\n");
        local_free(&ld);
        return 0;
    }

    /* 4. Signature / doc-text search fallback. */
    if (run_text_search(&ld, query)) {
        local_free(&ld);
        return 0;
    }

    /* 5. Fuzzy fallback: rank nearby topics by edit distance. */
    ScoredIdx *scored = malloc((n + 1) * sizeof *scored);
    if (!scored) {
        local_free(&ld);
        return 1;
    }
    for (size_t i = 0; i < n; i++) {
        const BhopDocEntry *e = doc_at(&ld, i);
        int d1 = edit_distance(query, e->name);
        char qual[256];
        snprintf(qual, sizeof qual, "%s.%s", short_mod(e->module), e->name);
        int d2 = edit_distance(query, qual);
        int d3 = edit_distance(query, e->module);
        int best = d1 < d2 ? d1 : d2;
        if (d3 < best) best = d3;
        if (ci_contains(e->doc, query) && best > 2)
            best -= 2;
        scored[i].idx = i;
        scored[i].score = best;
    }
    qsort(scored, n, sizeof *scored, cmp_scored);

    fprintf(stderr, "no match for '%s'; nearby topics:\n", query);
    size_t show = n < 10 ? n : 10;
    for (size_t k = 0; k < show; k++) {
        const BhopDocEntry *e = doc_at(&ld, scored[k].idx);
        if (strcmp(e->kind, "guide") == 0)
            fprintf(stderr, "  [cheatsheet] %s\n", e->name);
        else if (strcmp(e->kind, "topic") == 0)
            fprintf(stderr, "  [topic] %s\n", e->name);
        else if (strcmp(e->kind, "tutorial") == 0)
            fprintf(stderr, "  [tutorial] tutorial\n");
        else if (strcmp(e->kind, "spec") == 0)
            fprintf(stderr, "  [spec] spec %s\n", e->name);
        else
            fprintf(stderr, "  [%s] %s (%s)\n", e->module, e->name, e->kind);
    }
    free(scored);
    local_free(&ld);
    return 1;
}

static bool has_documented_type(const char *type_query)
{
    for (size_t i = 0; i < bhop_doc_entry_count; i++) {
        const BhopDocEntry *e = &bhop_doc_entries[i];
        if (strcmp(e->kind, "struct") != 0 && strcmp(e->kind, "enum") != 0 &&
            strcmp(e->kind, "interface") != 0 && strcmp(e->kind, "type") != 0)
            continue;
        if (entry_matches_exact(e, type_query))
            return true;
    }
    return false;
}

/* The module whose import binds `name` (its last path component): a std
 * module, or else a bundled package; NULL when none does. The prelude is
 * never imported. */
static const char *module_binding(const char *name, size_t len)
{
    const char *package = NULL;
    for (size_t i = 0; i < bhop_doc_entry_count; i++) {
        const char *m = bhop_doc_entries[i].module;
        bool is_std = strncmp(m, "std/", 4) == 0;
        if ((!is_std && strncmp(m, "pkg/", 4) != 0) || strcmp(m, "std/prelude") == 0)
            continue;
        const char *last = strrchr(m, '/') + 1;
        if (strlen(last) != len || strncmp(last, name, len) != 0)
            continue;
        if (is_std)
            return m;
        if (!package)
            package = m;
    }
    return package;
}

const char *bhop_import_hint(const char *slug, const char *message, char *buf, size_t cap)
{
    /* The message of an undeclared name: "`name` is not declared". */
    if (!slug || strcmp(slug, "undefined-name") != 0 || !message || message[0] != '`')
        return NULL;
    const char *end = strchr(message + 1, '`');
    if (!end || end == message + 1 || strcmp(end, "` is not declared") != 0)
        return NULL;
    const char *module = module_binding(message + 1, (size_t)(end - (message + 1)));
    if (!module)
        return NULL;
    snprintf(buf, cap, "import \"%s\";", module);
    return buf;
}

const char *bhop_info_hint(const char *slug, const char *message, char *buf, size_t cap)
{
    if (!slug)
        return NULL;

    /* Type-aware hint for unknown-member: "`Type[...]` has no ..." */
    if (strcmp(slug, "unknown-member") == 0 && message && message[0] == '`') {
        const char *end = strchr(message + 1, '`');
        if (end && end > message + 1) {
            char ty[128];
            size_t len = 0;
            int depth = 0;
            for (const char *p = message + 1; p < end && len + 1 < sizeof ty; p++) {
                if (*p == '[') {
                    depth++;
                    continue;
                }
                if (*p == ']') {
                    if (depth > 0) depth--;
                    continue;
                }
                if (depth == 0)
                    ty[len++] = *p;
            }
            ty[len] = '\0';
            if (strcmp(message + 1, "[]u8`") == 0 ||
                (end - (message + 1) == 4 && strncmp(message + 1, "[]u8", 4) == 0)) {
                snprintf(buf, cap, "bhopc info bytes");
                return buf;
            }
            if (len > 0 && has_documented_type(ty)) {
                snprintf(buf, cap, "bhopc info %s", ty);
                return buf;
            }
        }
        return NULL;
    }

    static const struct { const char *slug; const char *cmd; } table[] = {
        /* Syntax */
        { "syntax-error",                     "bhopc info cheatsheet" },
        { "postfix-question",                 "bhopc info \"Optionals and errors\"" },
        { "invalid-expression-statement",     "bhopc info cheatsheet" },

        /* Ownership, modes, moves, overlap */
        { "overlapping-arguments",            "bhopc info \"Functions, modes, and moves\"" },
        { "missing-move-marker",              "bhopc info \"Functions, modes, and moves\"" },
        { "move-out-of-place",                "bhopc info \"Functions, modes, and moves\"" },
        { "use-after-move",                   "bhopc info \"Functions, modes, and moves\"" },
        { "missing-mut-marker",               "bhopc info \"Functions, modes, and moves\"" },
        { "move-not-a-place",                 "bhopc info \"Functions, modes, and moves\"" },
        { "mut-of-immutable",                 "bhopc info \"Functions, modes, and moves\"" },

        /* Parameter-only & scoped references */
        { "parameter-only-type",              "bhopc info \"Types and kinds\"" },
        { "lexical-borrow-conflict",          "bhopc info scoped" },
        { "lexical-reference-signature",      "bhopc info scoped" },
        { "lexical-reference-use",            "bhopc info scoped" },

        /* Control flow, match, blocks */
        { "non-exhaustive-match",             "bhopc info \"Control flow and match\"" },
        { "binding-in-alternative",           "bhopc info \"Control flow and match\"" },
        { "empty-range-pattern",              "bhopc info \"Control flow and match\"" },
        { "block-parameter-mode",             "bhopc info \"Blocks and iteration\"" },
        { "not-iterable",                     "bhopc info \"Blocks and iteration\"" },

        /* Optionals & errors */
        { "catch-not-error-union",            "bhopc info \"Optionals and errors\"" },
        { "chain-on-error-union",             "bhopc info \"Optionals and errors\"" },
        { "chain-on-non-optional",            "bhopc info \"Optionals and errors\"" },
        { "chain-not-assignable",             "bhopc info \"Optionals and errors\"" },
        { "coalesce-not-optional",            "bhopc info \"Optionals and errors\"" },
        { "errdefer-outside-error-union",     "bhopc info \"Optionals and errors\"" },
        { "error-type-mismatch",              "bhopc info \"Optionals and errors\"" },
        { "fail-outside-error-union",         "bhopc info \"Optionals and errors\"" },
        { "propagate-outside-error-union",    "bhopc info \"Optionals and errors\"" },

        /* Formatting */
        { "invalid-format-spec",              "bhopc info formatting" },
        { "kprint-argument-count",            "bhopc info formatting" },
        { "kprint-argument-not-format",       "bhopc info formatting" },

        /* Concurrency & sharing */
        { "spawn-outside-scope",              "bhopc info concurrency" },
        { "spawn-not-a-call",                 "bhopc info concurrency" },
        { "task-input-not-read-only",         "bhopc info concurrency" },
        { "task-input-not-sendable",          "bhopc info concurrency" },
        { "task-result-not-sendable",         "bhopc info concurrency" },
        { "task-lend-escapes",                "bhopc info concurrency" },
        { "task-lend-inside-scope",           "bhopc info concurrency" },
        { "shared-value-not-sendable",        "bhopc info concurrency" },
        { "capture-not-sendable",             "bhopc info concurrency" },
        { "select-needs-cancel",              "bhopc info concurrency" },
        { "invalid-select-arm",               "bhopc info concurrency" },
        { "op-outside-select",                "bhopc info concurrency" },
        { "parallel-mut-capture",             "bhopc info concurrency" },
        { "parallel-capture-not-sendable",    "bhopc info concurrency" },
        { "parallel-bad-chunk-source",        "bhopc info concurrency" },
        { "parallel-control-flow",            "bhopc info concurrency" },
        { "fail-fast-error-not-convertible",  "bhopc info concurrency" },

        /* Kernels */
        { "non-kernel-call",                  "bhopc info kernels" },
        { "non-kernel-operation",             "bhopc info kernels" },
        { "non-kernel-type",                  "bhopc info kernels" },
        { "kernel-only-operation",            "bhopc info kernels" },
        { "kernel-error-union",               "bhopc info kernels" },
        { "kernel-recursion",                 "bhopc info kernels" },
        { "kernel-closure-mutable-capture",   "bhopc info kernels" },

        /* C interop / unsafe */
        { "unsafe-required",                  "bhopc info c-interop" },
        { "not-c-compatible",                 "bhopc info c-interop" },

        /* Generics & interfaces */
        { "constraint-not-satisfied",         "bhopc info \"Generics, interfaces, and closures\"" },
        { "not-implemented",                  "bhopc info \"Generics, interfaces, and closures\"" },
        { "cannot-infer-type",                "bhopc info \"Generics, interfaces, and closures\"" },
        { "missing-expected-type",            "bhopc info \"Generics, interfaces, and closures\"" },
    };

    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++) {
        if (strcmp(slug, table[i].slug) == 0)
            return table[i].cmd;
    }
    return NULL;
}
