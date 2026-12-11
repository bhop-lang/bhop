typedef struct KPt {
    signed char tag;
    int x;
    double w;
} KPt;

double bhop_weigh(KPt p);
void bhop_shift(KPt *p, int dx);
KPt bhop_make(int x);

double c_roundtrip(void) {
    KPt a = { 2, 3, 2.5 };
    double first = bhop_weigh(a);
    bhop_shift(&a, 4);
    KPt m = bhop_make(5);
    return first * 1000 + a.x * 100 + a.tag * 10 + m.x * m.w * m.tag;
}
