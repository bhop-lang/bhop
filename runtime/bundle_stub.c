/* Default empty bundle accessors linked only when a binary does not link
 * embedded_bundle.o / version.o (e.g. unit tests or unbundled compiler builds).
 * Placed in its own archive member in libbhop_rt.a so linking embedded_bundle.o
 * overrides these symbols cleanly on all platforms without weak-symbol quirks. */
#include <stddef.h>
#include <stdint.h>

const char *bhop_bundle_get_id(void) { return ""; }
size_t bhop_bundle_get_entry_count(void) { return 0; }
const char *bhop_bundle_get_entry_path(size_t i) { (void)i; return ""; }
const uint8_t *bhop_bundle_get_entry_data(size_t i) { (void)i; return NULL; }
size_t bhop_bundle_get_entry_len(size_t i) { (void)i; return 0; }
const char *bhop_bundle_get_cheatsheet(void) { return ""; }
const char *bhop_bundle_get_runtime_notices(void) { return ""; }
size_t bhop_bundle_get_doc_count(void) { return 0; }
const char *bhop_bundle_get_doc_module(size_t i) { (void)i; return ""; }
const char *bhop_bundle_get_doc_name(size_t i) { (void)i; return ""; }
const char *bhop_bundle_get_doc_kind(size_t i) { (void)i; return ""; }
const char *bhop_bundle_get_doc_signature(size_t i) { (void)i; return ""; }
const char *bhop_bundle_get_doc_text(size_t i) { (void)i; return ""; }
