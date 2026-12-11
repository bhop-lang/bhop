#include "../../../test_thread.h"

int bhop_blocking_callback(void);

uint64_t c_thread_id(void) { return fixture_thread_id(); }
int c_same_thread(uint64_t a, uint64_t b) { return fixture_thread_equal((uintptr_t)a, (uintptr_t)b); }

int c_call_back_same_thread(void) {
    uintptr_t before = fixture_thread_id();
    int result = bhop_blocking_callback();
    return result | (fixture_thread_equal(before, fixture_thread_id()) ? 4 : 0);
}
