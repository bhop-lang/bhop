/* The child checks the argument boundaries it received from the host. */
#include "../../bootstrap/src/platform.h"
#include <assert.h>
#include <string.h>

static const char *const values[] = {"", "two words", "a&b", "quote\"here", "end\\", "a\\\"b"};

int main(int argc, char **argv)
{
    size_t count = sizeof values / sizeof *values;
    if (argc > 1) {
        assert((size_t)argc == count + 1);
        for (size_t i = 0; i < count; i++)
            assert(strcmp(argv[i + 1], values[i]) == 0);
        fputs("hello", stdout);
        return 17;
    }
    char *args[sizeof values / sizeof *values + 2] = {argv[0]};
    for (size_t i = 0; i < count; i++)
        args[i + 1] = (char *)values[i];
    char output[6];
    assert(platform_run_wait(args, output, sizeof output) == 17);
    assert(strcmp(output, "hello") == 0);
    assert(platform_run_wait(args, output, sizeof output - 1) == -1);
    return 0;
}
