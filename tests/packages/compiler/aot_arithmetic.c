#include <stdint.h>
#include <string.h>

extern int64_t checked_add(int64_t, int64_t);
extern int64_t checked_sub(int64_t, int64_t);
extern int64_t checked_mul(int64_t, int64_t);
extern int64_t checked_neg(int64_t);
extern int64_t checked_inc(int64_t);
extern int64_t checked_dec(int64_t);

extern int64_t wrapping_add(int64_t, int64_t);
extern int64_t wrapping_sub(int64_t, int64_t);
extern int64_t wrapping_mul(int64_t, int64_t);

extern int8_t signed_div(int8_t, int8_t);
extern int16_t signed_rem(int16_t, int16_t);
extern uint64_t unsigned_div(uint64_t, uint64_t);
extern uint64_t unsigned_rem(uint64_t, uint64_t);

extern uint8_t wrapping_twice(uint8_t);
extern uint8_t checked_twice(uint8_t);
extern int16_t wrapping_signed(int16_t);
extern uint64_t checked_unsigned(uint64_t, uint64_t);

extern int bhop_std_os_argc(void);
extern const char *bhop_std_os_arg(int i);

int32_t bhop_main(void)
{
    if (bhop_std_os_argc() != 2) return 2;
    const char *op = bhop_std_os_arg(1);
    if (!strcmp(op, "boundaries"))
        return !(wrapping_twice(UINT8_MAX) == 1 && checked_twice(253) == UINT8_MAX &&
                 wrapping_signed(16384) == INT16_MIN && checked_unsigned(UINT64_MAX, 1) == UINT64_MAX &&
                 signed_div(-7, 2) == -3 && signed_div(-128, 1) == -128 &&
                 signed_rem(-7, 2) == -1 && signed_rem(7, -2) == 1 &&
                 unsigned_div(UINT64_MAX, 2) == INT64_MAX &&
                 unsigned_rem(UINT64_MAX, 2) == 1 &&
                 checked_add(INT64_MAX - 1, 1) == INT64_MAX &&
                 checked_sub(INT64_MIN + 1, 1) == INT64_MIN &&
                 checked_mul(INT64_MIN / 2, 2) == INT64_MIN &&
                 checked_neg(INT64_MIN + 1) == INT64_MAX &&
                 checked_inc(INT64_MAX - 1) == INT64_MAX &&
                 checked_dec(INT64_MIN + 1) == INT64_MIN &&
                 wrapping_add(INT64_MAX, 1) == INT64_MIN &&
                 wrapping_sub(INT64_MIN, 1) == INT64_MAX &&
                 wrapping_mul(INT64_MIN, -1) == INT64_MIN);
    if (!strcmp(op, "add")) checked_add(INT64_MAX, 1);
    else if (!strcmp(op, "sub")) checked_sub(INT64_MIN, 1);
    else if (!strcmp(op, "mul")) checked_mul(INT64_MIN, -1);
    else if (!strcmp(op, "neg")) checked_neg(INT64_MIN);
    else if (!strcmp(op, "inc")) checked_inc(INT64_MAX);
    else if (!strcmp(op, "dec")) checked_dec(INT64_MIN);
    else if (!strcmp(op, "div")) signed_div(INT8_MIN, -1);
    else if (!strcmp(op, "rem")) signed_rem(INT16_MIN, -1);
    else if (!strcmp(op, "u8-context")) checked_twice(254);
    else if (!strcmp(op, "u64-mul")) checked_unsigned(UINT64_MAX, UINT64_MAX);
    else return 2;
    return 1;
}
