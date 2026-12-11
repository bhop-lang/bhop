typedef struct { double x, y; } Pair;
typedef struct { Pair lo, hi; } Quad;

Quad bias(Quad v, double shift)
{
    return (Quad){{v.lo.x + 10 + shift, v.lo.y + 20 + shift},
                  {v.hi.x + 30 + shift, v.hi.y + 40 + shift}};
}

extern double bhop_sum_quad(Quad, double);

double from_c(void)
{
    return bhop_sum_quad((Quad){{10, 20}, {30, 40}}, 10);
}

typedef struct { float lanes[3]; } Triple;
float spill(float a, float b, float c, float d, float e, float f, float g, Triple v, float tail)
{
    return a + b + c + d + e + f + g + v.lanes[0] + v.lanes[1] + v.lanes[2] + tail;
}
extern Triple bhop_spill(float, float, float, float, float, float, float, Triple, float);
float from_stack(void)
{
    Triple v = bhop_spill(1, 2, 3, 4, 5, 6, 7, (Triple){{8, 9, 10}}, 6);
    return v.lanes[1] + (v.lanes[0] - 14) + (v.lanes[2] - 27);
}
