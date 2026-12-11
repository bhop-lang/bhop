/* Exercise compiler-generated code against a scalar forward copy. Capture
 * the complete buffer at panic, including stores before the failing byte. */
#include "bhop_rt.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void byte_transfer(uint8_t *, size_t, const uint8_t *, size_t, size_t, size_t, size_t);

static jmp_buf panic_env;
static uint8_t memory[256], reference[256];
static const char *reason;

int bhop_export_enter(void) { return 0; }
void bhop_export_leave(int attached) { (void)attached; }

void bhop_panic(const char *kind, const char *msg, const char *path, uint32_t line, uint32_t col)
{
    (void)msg;
    (void)path;
    (void)line;
    (void)col;
    reason = kind;
    longjmp(panic_env, 1);
}

static void check(unsigned dst, unsigned src, unsigned cap, unsigned len, size_t offset,
                  unsigned first, unsigned count)
{
    for (unsigned j = 0; j < sizeof memory; j++)
        reference[j] = memory[j] = (uint8_t)(j * 31 + 17);
    const char *expected = NULL;
    for (size_t i = first; i < count; i++) {
        if (offset + i < offset) {
            expected = "integer-overflow";
            break;
        }
        if (offset + i >= len || i >= cap) {
            expected = "index-out-of-bounds";
            break;
        }
        reference[dst + i] = reference[src + offset + i];
    }
    reason = NULL;
    if (!setjmp(panic_env))
        byte_transfer(memory + dst, cap, memory + src, len, offset, first, count);
    if ((!reason != !expected) || (reason && strcmp(reason, expected)) ||
        memcmp(memory, reference, sizeof memory)) {
        fprintf(stderr, "copy failed: dst=%u src=%u cap=%u len=%u offset=%zu first=%u count=%u\n",
                dst, src, cap, len, offset, first, count);
        exit(1);
    }
}

int main(void)
{
    /* Cover both overlap directions, including dependencies within one
     * SIMD group and across groups, at every scalar tail length. */
    for (unsigned dst = 0; dst <= 64; dst++)
        for (unsigned src = 0; src <= 64; src += 4)
            for (unsigned first = 0; first <= 24; first += 8)
                for (unsigned count = 0; count <= 80; count++) {
                    check(dst, src, 80, 96, 0, first, count);
                    check(dst, src, 80, 57, 1, first, count);
                    check(dst, src, 38, 96, 2, first, count);
                    check(dst, src, 80, 96, SIZE_MAX, first, count);
                }
    return 0;
}
