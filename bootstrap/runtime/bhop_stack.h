/* Shared by the driver and runtime so the native main-stack request and
 * the runtime's cap agree. Keep the values as single hexadecimal tokens
 * so the Darwin linker can also consume their spelling. */
#ifndef BHOP_STACK_H
#define BHOP_STACK_H
#include <stdint.h>

#if UINTPTR_MAX > 0xFFFFFFFFu
#define BHOP_STACK_MAIN 0x08000000 /* 128 MiB */
#else
#define BHOP_STACK_MAIN 0x04000000 /* 64 MiB */
#endif

#endif
