/* Walk through a live BunnyHopper frame, including its 64 KiB local array. */
#include <windows.h>
#include <stdint.h>

extern int main(void);

int verify_unwind(void *return_pc)
{
    DWORD64 base, frame;
    PRUNTIME_FUNCTION bhop = RtlLookupFunctionEntry((DWORD64)(uintptr_t)return_pc, &base, NULL);
    PRUNTIME_FUNCTION caller = RtlLookupFunctionEntry((DWORD64)(uintptr_t)main, &base, NULL);
    if (!bhop || !caller) return 0;
    CONTEXT c;
    RtlCaptureContext(&c);
    int seen = 0;
    for (unsigned i = 0; i < 10 && c.Pc; ++i) {
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(c.Pc, &base, NULL);
        if (!fn) return 0;
        if (fn == caller) return seen;
        if (fn == bhop) seen = 1;
        PVOID handler = NULL;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Pc, fn, &c, &handler, &frame, NULL);
    }
    return 0;
}
