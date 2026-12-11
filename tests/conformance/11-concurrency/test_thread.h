/* Compare OS thread identities across suspension and concurrent tasks. */
#include <stdint.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static uintptr_t fixture_thread_id(void) { return GetCurrentThreadId(); }
static int fixture_thread_equal(uintptr_t a, uintptr_t b) { return a == b; }
#else
#include <pthread.h>
static uintptr_t fixture_thread_id(void) { return (uintptr_t)pthread_self(); }
static int fixture_thread_equal(uintptr_t a, uintptr_t b) { return pthread_equal((pthread_t)a, (pthread_t)b); }
#endif
