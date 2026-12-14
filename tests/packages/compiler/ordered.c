#include <stdint.h>

extern uint64_t probe8(uintptr_t);
extern uint64_t probe16(uintptr_t);
extern uint64_t probe32(uintptr_t);
extern uint64_t probe64(uintptr_t);

int main(void) {
    uint64_t (*probe[])(uintptr_t) = {probe8, probe16, probe32, probe64};
    const uint64_t masks[] = {UINT8_MAX, UINT16_MAX, UINT32_MAX, UINT64_MAX};
    for (unsigned i = 0; i < 4; ++i) {
        uint64_t word = UINT64_C(0x5a5a5a5a5a5a5a5a);
        uint64_t expected = word | masks[i];
        if (probe[i]((uintptr_t)&word) != masks[i] || word != expected) return i + 1;
    }
    return 0;
}
