#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "geom.h"

int main(void)
{
    double area = geom_circle_area(2.0);
    double hyp = geom_hypotenuse(3.0, 4.0);
    int32_t clamped = geom_clamp_i32(42, 0, 10);
    double a[3] = { 1.0, 2.0, 3.0 };
    double b[3] = { 4.0, 5.0, 6.0 };
    double dot = geom_dot_f64(a, b, 3);

    if (fabs(area - 12.566370614359172) > 1e-9 || fabs(hyp - 5.0) > 1e-9 ||
        clamped != 10 || fabs(dot - 32.0) > 1e-9) {
        fprintf(stderr, "unexpected results: area=%f hyp=%f clamped=%d dot=%f\n",
                area, hyp, clamped, dot);
        return 1;
    }

    printf("area=%.6f hyp=%.1f clamped=%d dot=%.1f\n", area, hyp, clamped, dot);
    return 0;
}
