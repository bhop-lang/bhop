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

extern int bhop_argc;
extern char **bhop_argv;

int32_t bhop_main(void)
{
    if (bhop_argc != 2) return 2;
    const char *op = bhop_argv[1];
    if (!strcmp(op, "boundaries"))
        return !(checked_add(INT64_MAX - 1, 1) == INT64_MAX &&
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
    else return 2;
    return 1;
}
