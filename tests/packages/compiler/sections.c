#include <stdint.h>

extern const unsigned char *pointer_slot;
extern unsigned char workspace[65536];

int main(void) {
    if (*pointer_slot != 42 || (uintptr_t)workspace % 64) return 1;
    for (int i = 0; i < 65536; i++) {
        if (workspace[i]) return 2;
    }
    workspace[65535] = 42;
    return workspace[65535] != 42;
}
