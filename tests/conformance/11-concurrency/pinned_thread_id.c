#include "test_thread.h"
uintptr_t test_thread_id(void) { return fixture_thread_id(); }
int test_thread_equal(uintptr_t a, uintptr_t b) { return fixture_thread_equal(a, b); }
