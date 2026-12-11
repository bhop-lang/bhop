/* LeakSanitizer must still find a lost allocation beside quarantine roots. */
#include "bhop_rt.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

int bhop_main(void) { return 0; }

static void *allocate(void *arg)
{
    void *retained = malloc(43);
    if (!retained) abort();
    memset(retained, 0x51, 43);
    /* A packed language value may keep its only child pointer unaligned. */
    void *child = malloc(29);
    if (!child) abort();
    memset(child, 0x53, 29);
    memcpy((char *)retained + 1, &child, sizeof child);
    bhop_ref_reap(retained);
    if (arg) {
        void *lost = malloc(73);
        if (!lost) abort();
        memset(lost, 0x62, 73);
        __asm__ __volatile__("" : : "r"(lost) : "memory");
    }
    return NULL;
}

int main(int argc, char **argv)
{
    (void)argv;
    pthread_t thread;
    if (pthread_create(&thread, NULL, allocate, argc > 1 ? (void *)1 : NULL)) abort();
    if (pthread_join(thread, NULL)) abort();
    return 0;
}
