#include <pthread.h>
#include <stdint.h>
#include <unistd.h>

#define DECLARE(i) \
    extern uint64_t swap_word_##i(uintptr_t, uint64_t); \
    extern uint64_t add_word_##i(uintptr_t, uint64_t); \
    extern uint64_t cas_word_##i(uintptr_t, uint64_t, uint64_t)
DECLARE(0);
DECLARE(1);
DECLARE(2);
DECLARE(3);

extern void publish_word(uintptr_t, uint64_t);
extern uint64_t observe_word(uintptr_t);
static uint64_t ready, payload;
static void *send(void *arg) {
    (void)arg;
    for (uint64_t i = 1; i <= 10000; ++i) {
        while (observe_word((uintptr_t)&ready) != 0) {}
        payload = i;
        publish_word((uintptr_t)&ready, 1);
    }
    return NULL;
}

static uint64_t counter;
enum { workers = 4, iterations = 10000 };
static void *increment(void *arg) {
    uintptr_t p = (uintptr_t)&counter;
    uint64_t sum = 0;
    for (unsigned i = 0; i < iterations; ++i) {
        sum += add_word_3(p, 1);
        uint64_t old = add_word_3(p, 0);
        for (;;) {
            uint64_t seen = cas_word_3(p, old + 1, old);
            if (seen == old) break;
            old = seen;
        }
        sum += old;
    }
    *(uint64_t *)arg = sum;
    return NULL;
}

int main(void) {
    alarm(20);
    uint64_t (*swap[])(uintptr_t, uint64_t) = {swap_word_0, swap_word_1, swap_word_2, swap_word_3};
    uint64_t (*add[])(uintptr_t, uint64_t) = {add_word_0, add_word_1, add_word_2, add_word_3};
    uint64_t (*cas[])(uintptr_t, uint64_t, uint64_t) = {cas_word_0, cas_word_1, cas_word_2, cas_word_3};
    const uint64_t masks[] = {UINT8_MAX, UINT16_MAX, UINT32_MAX, UINT64_MAX};
    for (unsigned i = 0; i < 4; ++i) {
        uint64_t high = UINT64_C(0xa5a5a5a5a5a5a5a5) & ~masks[i];
        uint64_t word = high | 7;
        uintptr_t p = (uintptr_t)&word;
        if (swap[i](p, UINT64_MAX) != 7 || word != (high | masks[i])) return 1;
        if (add[i](p, 1) != masks[i] || word != high) return 2;
        if (cas[i](p, 42, 1) != 0 || word != high) return 3;
        if (cas[i](p, 42, 0) != 0 || word != (high | 42)) return 4;
    }
    pthread_t sender;
    if (pthread_create(&sender, NULL, send, NULL)) return 7;
    for (uint64_t i = 1; i <= 10000; ++i) {
        while (observe_word((uintptr_t)&ready) != 1) {}
        if (payload != i) return 8;
        publish_word((uintptr_t)&ready, 0);
    }
    if (pthread_join(sender, NULL)) return 9;
    pthread_t threads[workers];
    uint64_t sums[workers], total = 0;
    for (unsigned i = 0; i < workers; ++i)
        if (pthread_create(&threads[i], NULL, increment, &sums[i])) return 5;
    for (unsigned i = 0; i < workers; ++i) {
        if (pthread_join(threads[i], NULL)) return 6;
        total += sums[i];
    }
    const uint64_t n = 2 * workers * iterations;
    return counter != n || total != n * (n - 1) / 2;
}
