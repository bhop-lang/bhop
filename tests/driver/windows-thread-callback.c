#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>
#include <stdint.h>

extern int worker(const unsigned char *context, int id);
extern int bump(int n);

static HANDLE ready;
static LONG arrived;

int nested_bump(int n) { return bump(n); }

int rendezvous(void)
{
    if (InterlockedIncrement(&arrived) == 2)
        SetEvent(ready);
    return WaitForSingleObject(ready, 5000) == WAIT_OBJECT_0 ? 0 : 1;
}

struct WorkerArgs {
    const unsigned char *context;
    int id;
};

static unsigned __stdcall run(void *arg)
{
    const struct WorkerArgs *args = arg;
    int status = worker(args->context, args->id);
    return status ? (unsigned)status : (unsigned)worker(args->context, args->id + 10);
}

int run_workers(const unsigned char *context)
{
    struct WorkerArgs args[] = {{context, 41}, {context, 73}};
    HANDLE threads[2];
    ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ready)
        return 6;
    unsigned started = 0;
    for (; started < 2; started++) {
        threads[started] = (HANDLE)_beginthreadex(NULL, 0, run, &args[started], 0, NULL);
        if (!threads[started])
            break;
    }
    int result = started == 2 ? 0 : 7;
    for (unsigned i = 0; i < started; i++) {
        DWORD code;
        WaitForSingleObject(threads[i], INFINITE);
        if (!GetExitCodeThread(threads[i], &code) || code)
            result = 8;
        CloseHandle(threads[i]);
    }
    CloseHandle(ready);
    return result;
}
