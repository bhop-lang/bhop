#include <stdarg.h>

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
