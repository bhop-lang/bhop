#include "../../../test_thread.h"
#include "../../../test_pipe.h"

int bhop_callback_calls_c(void);

uint64_t c_thread_id(void) { return fixture_thread_id(); }
int c_same_thread(uint64_t a, uint64_t b) { return fixture_thread_equal((uintptr_t)a, (uintptr_t)b); }

int c_call_back_same_thread(void) {
    uintptr_t before = fixture_thread_id();
    int result = bhop_callback_calls_c();
    return result | (fixture_thread_equal(before, fixture_thread_id()) ? 16 : 0);
}
