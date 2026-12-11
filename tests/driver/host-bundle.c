#include "../../bootstrap/src/bundle.h"
#include "../../bootstrap/src/compiler.h"

const char bhop_bundle_id[] = "fixture";
static const uint8_t sample[] = {0, 10, 13, 26, 255};
const BhopBundleEntry bhop_bundle_entries[] = {
    {"std/nested/data", sample, sizeof sample},
    {"runtime/libbhop_rt.a", sample, sizeof sample},
};
const size_t bhop_bundle_entry_count = sizeof bhop_bundle_entries / sizeof *bhop_bundle_entries;

int main(void)
{
    Compiler c = {0};
    const char *archive = bundle_rt_archive(&c);
    const char *cache = bundle_default_cache_dir(&c);
    if (archive && cache)
        printf("%s\n%s\n", archive, cache);
    int status = archive && cache ? 0 : 1;
    arena_release(&c.arena);
    return status;
}
