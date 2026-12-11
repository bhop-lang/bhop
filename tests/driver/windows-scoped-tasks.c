#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>

uint32_t thread_id(void) { return GetCurrentThreadId(); }

bool meet_peer(void)
{
    static SRWLOCK lock = SRWLOCK_INIT;
    static CONDITION_VARIABLE ready = CONDITION_VARIABLE_INIT;
    static int arrived;
    AcquireSRWLockExclusive(&lock);
    if (++arrived == 2)
        WakeAllConditionVariable(&ready);
    while (arrived < 2) {
        if (!SleepConditionVariableSRW(&ready, &lock, 3000, 0))
            break;
    }
    bool both = arrived == 2;
    ReleaseSRWLockExclusive(&lock);
    return both;
}
