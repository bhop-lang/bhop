#include <stdarg.h>
#include <stdint.h>

struct Pair { int64_t x, y; };

int check_pair(struct Pair p, int tag, ...)
{
    va_list ap;
    va_start(ap, tag);
    int n = va_arg(ap, int);
    double value = va_arg(ap, double);
    va_end(ap);
    return p.x == 11 && p.y == 12 && tag == 13 && n == 14 && value == 15.5;
}

int check_args(double first, int tag, ...)
{
    int ok = first == 0.5 && tag == 23;
    va_list ap;
    va_start(ap, tag);
    for (int i = 1; i <= 5; i++) {
        int n = va_arg(ap, int);
        double value = va_arg(ap, double);
        ok = ok && n == i && value == i + 0.5;
    }
    va_end(ap);
    return ok;
}
