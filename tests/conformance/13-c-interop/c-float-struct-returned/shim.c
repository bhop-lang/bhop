typedef struct { double x, y; } Pair;
typedef struct { float a, b, c; } Triple;

/* Overwrite registers that a callee may use freely, so that a caller that
   keeps something in them across the call goes wrong. */
static void scratch(void)
{
#if defined(__aarch64__)
    __asm__ volatile("mov x8, #8\n mov x9, #8\n mov x10, #8\n mov x11, #8\n mov x12, #8\n"
                     "mov x13, #8\n mov x14, #8\n mov x15, #8\n"
                     ::: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15");
#elif defined(__x86_64__)
    __asm__ volatile("movl $8, %%ecx\n movl $8, %%esi\n movl $8, %%edi\n movl $8, %%r8d\n"
                     "movl $8, %%r9d\n movl $8, %%r10d\n movl $8, %%r11d\n"
                     ::: "rcx", "rsi", "rdi", "r8", "r9", "r10", "r11");
#endif
}

Pair make_pair(double x)
{
    scratch();
    return (Pair){x, x + 0.5};
}

Triple make_triple(float a)
{
    scratch();
    return (Triple){a, a + 1, a + 2};
}
