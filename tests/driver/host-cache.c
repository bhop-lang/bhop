/* Each invocation uses the caller's isolated working directory. */
#include "../../bootstrap/src/cache.h"
#include <assert.h>
#include "../../bootstrap/src/platform.h"

int main(int argc, char **argv)
{
    Cache cache;
    assert(cache_open(&cache, "cache \xc3\xa4/nested"));
    Hash key = hash_of("shared", 6);
    if (argc > 1 && strcmp(argv[1], "damaged") == 0) {
        size_t len;
        assert(cache_present(&cache, "data", key));
        assert(!cache_read(&cache, "data", key, &len) && !cache.error);
    } else if (argc > 1) {
        size_t n = strlen(argv[1]);
        for (int i = 0; i < 50; i++) {
            assert(cache_write(&cache, "data", key, argv[1], n));
            size_t len;
            uint8_t *p = cache_read(&cache, "data", key, &len);
            assert(p && len == 1 && (*p == 'a' || *p == 'b'));
            free(p);
        }
    } else {
        const unsigned char value[] = {13, 10, 0, 26, 255};
        char *text = NULL;
        size_t captured = 0;
        FILE *stream = platform_capture_open(&text, &captured);
        assert(stream && fwrite(value, 1, sizeof value, stream) == sizeof value);
        assert(platform_capture_finish(stream, &text, &captured));
        assert(captured == sizeof value && !memcmp(text, value, captured) && text[captured] == 0);
        free(text);
        size_t len;
        assert(!cache_read(&cache, "data", key, &len) && !cache.error);
        assert(cache_write(&cache, "data", key, value, sizeof value));
        assert(cache_present(&cache, "data", key));
        uint8_t *p = cache_read(&cache, "data", key, &len);
        assert(p && len == sizeof value && memcmp(p, value, len) == 0);
        free(p);
        assert(cache_write(&cache, "data", key, "", 0));
        assert(cache_has(&cache, "data", key));
        assert(platform_write_atomic("restored.bin", "old", 3, NULL, 0, PLATFORM_WRITE_EXECUTABLE));
        uint64_t size;
        FILE *old = platform_open_regular("restored.bin", &size);
        assert(old && size == 3);
        assert(platform_write_atomic("restored.bin", "new", 3, NULL, 0, PLATFORM_WRITE_EXECUTABLE));
        char contents[3];
        assert(fread(contents, 1, 3, old) == 3 && memcmp(contents, "old", 3) == 0);
        fclose(old);
        BuildLog log;
        assert(buildlog_open(&log, "build \xc3\xa4.jsonl"));
        buildlog_event(&log, "test", NULL, 0, NULL, 0, false);
        assert(buildlog_close(&log));
    }
    Cache invalid;
    assert(!cache_open(&invalid, "file/child") && invalid.error);
    free(invalid.dir);
    assert(!cache.error);
    free(cache.dir);
    return 0;
}
