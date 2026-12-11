/* Replace the system call for this one test. No network is consulted. */
#define _POSIX_C_SOURCE 200809L
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <netdb.h>
#include <time.h>
#endif
#include <stdatomic.h>
#include <string.h>

static atomic_int started, finished, released;

#ifdef _WIN32
static int WSAAPI held_lookup(const wchar_t *host, const wchar_t *service, const ADDRINFOW *hints, ADDRINFOW **out)
#else
int getaddrinfo(const char *host, const char *service, const struct addrinfo *hints, struct addrinfo **out)
#endif
{
    /* Exercise host encoding without relying on DNS or local IDN policy. */
#ifdef _WIN32
    if (wcscmp(host, L"held-\u03bb.test") != 0) return EAI_NONAME;
#else
    if (strcmp(host, "held-\xce\xbb.test") != 0) return EAI_NONAME;
#endif
    (void)service;
    (void)hints;
    *out = 0;
    atomic_fetch_add(&started, 1);
    for (int i = 0; i < 5000 && !atomic_load(&released); ++i) {
#ifdef _WIN32
        Sleep(1);
#else
        const struct timespec interval = { .tv_nsec = 1000000 };
        nanosleep(&interval, 0);
#endif
    }
    atomic_fetch_add(&finished, 1);
    return EAI_NONAME;
}

#ifdef _WIN32
/* The SDK declares GetAddrInfoW as a DLL import. Override its import slot
 * in this fixture executable, the counterpart of Unix symbol interposition. */
int (WSAAPI *__imp_GetAddrInfoW)(const wchar_t *, const wchar_t *, const ADDRINFOW *, ADDRINFOW **) = held_lookup;
#endif

int test_resolver_started(void) { return atomic_load(&started); }
int test_resolver_finished(void) { return atomic_load(&finished); }
void test_resolver_release(void) { atomic_store(&released, 1); }
