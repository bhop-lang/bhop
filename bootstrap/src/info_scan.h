#ifndef BHOPC_INFO_SCAN_H
#define BHOPC_INFO_SCAN_H
#include "bundle.h"
#include <stdbool.h>

/* Shared scanner for installed and build-time documentation. */
typedef struct LocalDocs {
    BhopDocEntry *items;
    size_t len, cap;
    size_t files_scanned;
} LocalDocs;

void local_push(LocalDocs *ld, const char *mod, const char *name,
                const char *kind, const char *sig, const char *doc);
void local_free(LocalDocs *ld);
const char *info_skip_ws(const char *s);
bool scan_kee_file(LocalDocs *ld, const char *mod_name, const char *path);
#endif
